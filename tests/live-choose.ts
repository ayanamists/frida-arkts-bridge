import type { LiveHandle } from '../lib/live-object.js';

function handle(value: unknown): LiveHandle {
  if (typeof value !== 'object' || value === null || !('$id' in value))
    throw new Error('Expected a live fixture object');
  return value as LiveHandle;
}
function number(value: unknown): number {
  if (typeof value !== 'number') throw new Error('Expected a number from the fixture');
  return value;
}

import { Connection } from '../lib/connection.js';
import type { BridgeError } from '../lib/errors.js';

rpc.exports.liveChoose = async (expectBackend) => {
  function assert(value: unknown, message: string): asserts value {
    if (!value) throw new Error(message);
  }
  async function reject(operation: () => Promise<unknown>, code: string) {
    let failure: BridgeError | undefined;
    try {
      await operation();
    } catch (error) {
      failure = error as BridgeError;
    }
    assert(failure?.code === code, `Expected ${code}, got ${failure}`);
  }

  assert(Process.codeSigningPolicy === 'required', 'Expected required code signing');
  const tracer = /^TracerPid:\s*(\d+)/m.exec(File.readAllText('/proc/self/status'));
  assert(tracer && Number(tracer[1]) === 0, 'Expected a process without a tracer');
  assert(ArkTS.available === true, 'Expected ArkTS.available to be true');
  const bridge = new Connection({ timeout: 20000 });
  const name = 'HeapOnlyEntity';
  const selector = { name, module: 'entry', file: 'ets/fixtures/HeapFixtures.ets' };
  try {
    const initial = await bridge.capabilities();
    assert(initial.liveHeapChoose === expectBackend, 'Unexpected live heap capability');
    assert(
      initial.registeredHeapTypes >= 1 && initial.liveObjectHandles === 0,
      'Unexpected initial heap state',
    );
    // @ts-expect-error Exercise runtime validation on malformed input.
    await reject(() => ArkTS.choose({ name, module: 1 }), 'ARGUMENT_MISMATCH');
    const threadCheck = () => {
      const t = bridge.lastExecution;
      assert(t, 'Missing execution details');
      assert(
        t.executionThread === t.registrationThread && t.executionThread !== t.originThread,
        'Wrong VM thread',
      );
    };
    if (!expectBackend) {
      await reject(() => ArkTS.choose(name), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      await reject(() => ArkTS.choose({ name }), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      await reject(() => bridge.choose(selector), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      threadCheck();
      const final = await bridge.capabilities();
      assert(final.liveObjectHandles === 0, 'Unsupported query leaked handles');
      return {
        backend: false,
        selectors: 3,
        code: 'LIVE_HEAP_CHOOSE_UNSUPPORTED',
        threads: bridge.lastExecution,
      };
    }

    await reject(() => bridge.choose({ name, module: 'missing' }), 'HEAP_TYPE_NOT_FOUND');
    let values: number[] = [];
    for (const find of [
      () => ArkTS.choose(name),
      () => ArkTS.choose({ name }),
      () => bridge.choose(selector),
    ]) {
      const handles = await find();
      try {
        values = (await Promise.all(handles.map((object) => object.reveal().then(number)))).sort(
          (a, b) => a - b,
        );
        assert(
          JSON.stringify(values) === '[30,31,32]',
          `Unexpected live fixture instances: ${JSON.stringify(values)}`,
        );
      } finally {
        await Promise.all(handles.map((object) => object.$release()));
      }
      await reject(() => handles[0].$inspect(), 'OBJECT_HANDLE_INVALID');
      await reject(() => handles[0].reveal(), 'OBJECT_HANDLE_INVALID');
    }
    threadCheck();
    const orphaned = await bridge.choose(selector);
    const object = orphaned[0];
    assert((await Promise.resolve(object)) === object, 'Live object must survive Promise adoption');
    assert(
      object.$className === 'HeapOnlyEntity',
      `Expected synchronous $className, got ${object.$className}`,
    );
    const inspection = await object.$inspect();
    const member = (name: string, depth: number) =>
      inspection.members.find((item) => item.name === name && item.declaringDepth === depth);
    const value = member('value', 0);
    const marker = member('marker', 0);
    const labels = member('labels', 0);
    const note = member('note', 0);
    const preview = member('preview', 1);
    assert(!inspection.truncated, 'Unexpected truncation of fixture inspection');
    assert(inspection.className === 'HeapOnlyEntity', 'Inspection className mismatch');
    assert(
      value?.kind === 'data' &&
        typeof value.value === 'number' &&
        value.valueType === 'number' &&
        values.includes(value.value),
      'Missing current private value',
    );
    assert(marker?.value === `arkts-heap-only-${value.value - 30}`, 'Wrong object identity');
    assert(labels?.valueType === 'array' && !('value' in labels), 'Expected shallow array metadata');
    assert(
      note?.valueType === 'string' && note.valueOmitted && !('value' in note),
      'Expected a bounded string value',
    );
    assert(preview?.kind === 'accessor' && preview.getter && !preview.setter, 'Getter metadata missing');
    assert(member('reveal', 1)?.kind === 'method', 'Private method missing');
    assert(member('fixtureKind', 2)?.kind === 'method', 'Inherited method missing');
    assert((await object.fixtureKind()) === 'heap-fixture', 'Inherited method returned an incorrect value');
    await reject(() => object.missingFixtureMethod(), 'METHOD_NOT_FOUND');
    assert((await object.advance(5)) === value.value + 5, 'Direct call did not update its receiver');
    try {
      const updated = await object.$inspect();
      assert(
        updated.members.find((item) => item.name === 'value')?.value === value.value + 5,
        'Inspection did not read the current receiver',
      );
    } finally {
      await object.$invoke('advance', [-5]);
    }
    threadCheck();
    const foreign = new Connection();
    try {
      await reject(
        () => foreign._request({ operation: 'heap.object.inspect', object: object.$id }),
        'OBJECT_HANDLE_INVALID',
      );
      await reject(
        () => foreign._request({ operation: 'heap.object.release', object: object.$id }),
        'OBJECT_HANDLE_INVALID',
      );
      assert((await foreign.capabilities()).liveObjectHandles === 3, 'Expected three retained objects');
    } finally {
      bridge.close();
      const final = await foreign.capabilities();
      assert(final.liveObjectHandles === 0, 'Closing a session did not reap its objects');
      foreign.close();
    }
    return {
      backend: true,
      values,
      inspected: true,
      directCalls: ['reveal', 'fixtureKind', 'advance'],
      released: true,
    };
  } finally {
    bridge.close();
  }
};

rpc.exports.stockLiveChooseLifetime = async () => {
  const runtime = Process.getModuleByName('libark_jsruntime.so');
  if (runtime.path !== '/system/lib64/platformsdk/libark_jsruntime.so')
    throw new Error('Expected the system Ark VM');

  const bridge = new Connection({ timeout: 20000 });
  try {
    const objects = await bridge.choose('HeapOnlyEntity');
    const readValues = async () =>
      (await Promise.all(objects.map((object) => object.reveal().then(number)))).sort((a, b) => a - b);
    const before = await readValues();
    const control = await bridge.discoverMethods('fixture.heapControl');
    const clear = control.methods.find((method) => method.name === 'clear');
    if (!clear) throw new Error('Missing clear method');
    if ((await bridge.invokeDiscovered(clear.id)) !== 0) throw new Error('Fixture still owns instances');
    const collect = async () => {
      const snapshot = await bridge.captureHeapSnapshot();
      await bridge.releaseHeapSnapshot(snapshot.id);
    };
    await collect();
    const after = await readValues();
    if (JSON.stringify(before) !== '[30,31,32]' || JSON.stringify(after) !== '[30,31,32]')
      throw new Error('Unexpected instance values across collection');

    await Promise.all(objects.map((object) => object.$release()));
    await collect();
    const remaining = await bridge.choose('HeapOnlyEntity');
    if (remaining.length !== 0) throw new Error('Released instances still match after collection');
    return { runtime: runtime.path, before, after, remaining: remaining.length };
  } finally {
    bridge.close();
  }
};

rpc.exports.objectValues = async () => {
  const bridge = new Connection();
  const foreign = new Connection();
  try {
    const types = await bridge.enumerateTypes();
    const type = types.find((item) => item.name === 'HeapOnlyEntity' && item.module === 'entry');
    if (type === undefined) throw new Error('Fixture type was not discoverable');
    const fixtureClass = await bridge.use(type);
    const object = handle(await fixtureClass.$new(17));
    const other = handle(await fixtureClass.$new(18));
    if ((await object.reveal()) !== 47 || (await other.reveal()) !== 48)
      throw new Error('Constructor or receiver identity mismatch');
    const alias = handle(await object.echoObject(other));
    if (!(await alias.$sameObject(other)) || (await alias.$sameObject(object)))
      throw new Error('Reference argument/return lost its identity');
    const payload = { label: 'copied', codes: [4, null, undefined], member: alias };
    Object.defineProperty(payload, '__proto__', { value: 'data-key', enumerable: true });
    await object.$set('payload', payload);
    const copied = handle(await object.$get('payload'));
    const array = handle(await copied.$get('codes'));
    const items = await array.$items();
    if (!Array.isArray(items)) throw new Error('Expected an item array');
    if (
      (await copied.$get('label')) !== 'copied' ||
      (await copied.$get('__proto__')) !== 'data-key' ||
      (await array.$get('length')) !== 3 ||
      items[0] !== 4 ||
      items[1] !== null ||
      items[2] !== undefined
    )
      throw new Error('Value conversion mismatch');
    const nested = handle(await copied.$get('member'));
    if (!(await nested.$sameObject(other))) throw new Error('Nested reference lost its identity');
    const multiplier = handle(await object.multiplier(3));
    if ((await multiplier.$call(7)) !== 21)
      throw new Error('Returned ArkTS function did not retain its capture');
    await multiplier.$release();
    const snapshot = await bridge.captureHeapSnapshot();
    await bridge.releaseHeapSnapshot(snapshot.id);
    if ((await object.reveal()) !== 47 || (await alias.reveal()) !== 48)
      throw new Error('Constructed or returned references did not survive collection');
    const promise = handle(await object.$invoke('later', [20], { await: false }));
    const [direct, waited] = await Promise.all([other.later(10).then(handle), promise.$wait().then(handle)]);
    if (!(await direct.$sameObject(other)) || !(await waited.$sameObject(object)))
      throw new Error('Promise completion lost its returned object');
    await promise.$release();
    let rejection: BridgeError | undefined;
    try {
      await object.rejectLater('m3a rejected');
    } catch (error) {
      rejection = error as BridgeError;
    }
    if (rejection?.code !== 'ARKTS_REJECTION' || !rejection.message.includes('m3a rejected'))
      throw new Error('ArkTS Promise rejection was lost');

    const foreignType = await foreign.use(type);
    const foreignObject = handle(await foreignType.$new(19));
    let failure: string | undefined;
    try {
      await object.echoObject(foreignObject);
    } catch (error) {
      failure = (error as BridgeError).code;
    }
    if (failure !== 'OBJECT_HANDLE_INVALID') throw new Error('Foreign object was accepted');
    await other.$release();
    if ((await alias.reveal()) !== 48) throw new Error('Releasing one handle invalidated its alias');
    failure = undefined;
    try {
      await object.echoObject(other);
    } catch (error) {
      failure = (error as BridgeError).code;
    }
    if (failure !== 'OBJECT_HANDLE_INVALID') throw new Error('Released argument was accepted');
    const callback = await bridge.callback(async (argument) => {
      const item = handle(argument);
      try {
        return await item.advance(5);
      } finally {
        await item.$release();
      }
    });
    const reentered = await Promise.all([object.withCallback(callback), alias.withCallback(callback)]);
    if (JSON.stringify(reentered) !== '[52,53]')
      throw new Error('Concurrent callbacks did not reenter the correct objects');
    await callback.release();
    failure = undefined;
    try {
      await object.withCallback(callback);
    } catch (error) {
      failure = (error as BridgeError).code;
    }
    if (failure !== 'CALLBACK_CLOSED') throw new Error('Released callback was accepted');
    const rejecting = await bridge.callback(async (argument) => {
      const item = handle(argument);
      await item.$release();
      throw new Error('m3a callback rejected');
    });
    try {
      let error: BridgeError | undefined;
      try {
        await object.withCallback(rejecting);
      } catch (caught) {
        error = caught as BridgeError;
      }
      if (error?.code !== 'ARKTS_REJECTION' || !error.message.includes('m3a callback rejected'))
        throw new Error('Callback rejection did not propagate through ArkTS');
    } finally {
      await rejecting.release();
    }
    let entered!: () => void;
    let resume!: () => void;
    const active = new Promise<void>((resolve) => {
      entered = resolve;
    });
    const suspended = new Promise<void>((resolve) => {
      resume = resolve;
    });
    const cancelled = await bridge.callback(async (argument) => {
      const item = handle(argument);
      await item.$release();
      entered();
      await suspended;
      return 1;
    });
    try {
      const completion = object.withCallback(cancelled).then(
        () => null,
        (error) => error,
      );
      await Promise.race([
        active,
        completion.then(() => {
          throw new Error('Callback did not start before completion');
        }),
      ]);
      await cancelled.release();
      const error = await completion;
      if (error?.code !== 'ARKTS_REJECTION' || !error.message.includes('Gadget callback is unavailable'))
        throw new Error('Releasing an active callback left its ArkTS Promise pending');
    } finally {
      resume();
    }
    const caps = await bridge.capabilities();
    if (caps.pendingCallbacks !== 0 || caps.registeredCallbacks !== 0)
      throw new Error('Callbacks were retained after release');
    return {
      constructed: true,
      identity: true,
      array: [4, 'null', 'undefined'],
      foreignRejected: true,
      asyncResults: true,
      rejection: rejection.code,
      reentered,
      callbacksReleased: true,
    };
  } finally {
    foreign.close();
    bridge.close();
  }
};

rpc.exports.m3aCleanup = async () => {
  const bridge = new Connection();
  try {
    const caps = await bridge.capabilities();
    for (const key of [
      'liveObjectHandles',
      'discoveredMethodHandles',
      'activeSnapshots',
      'registeredCallbacks',
      'pendingCallbacks',
    ] as const)
      if (caps[key] !== 0) throw new Error(`Previous script retained ${key}: ${caps[key]}`);
    return { references: 0, callbacks: 0, snapshots: 0 };
  } finally {
    bridge.close();
  }
};

rpc.exports.catalogDispatch = async () => {
  const bridge = new Connection();
  try {
    const types = await bridge.enumerateTypes();
    const entries = types.filter((type) => type.name === 'SameName');
    if (
      entries.length !== 2 ||
      !types.some((type) => type.name === 'Task' && type.file === 'ets/model/TaskStore.ets')
    )
      throw new Error('Generated catalog missed module declarations');
    let failure: string | undefined;
    try {
      await bridge.use('SameName');
    } catch (error) {
      failure = (error as BridgeError).code;
    }
    if (failure !== 'AMBIGUOUS_HEAP_TYPE')
      throw new Error('Short name collision did not require file identity');
    const find = (suffix: string) => {
      const entry = entries.find((type) => type.file?.endsWith(suffix));
      if (!entry) throw new Error(`Missing ${suffix}`);
      return bridge.use(entry);
    };
    const left = await find('CatalogA.ets');
    const right = await find('CatalogB.ets');
    if ((await left.origin()) !== 'catalog-a') throw new Error('Private static method was not resolved');
    const a = handle(await left.$new('first'));
    const b = handle(await right.$new('second'));
    if ((await a.label()) !== 'A:first' || (await a.dispatch(b)) !== 'B:second')
      throw new Error('Method or interface dispatch reached the wrong implementation');
    if ((await (a.$super as LiveHandle).label()) !== 'base')
      throw new Error('$super.label() did not reach CatalogBase');
    const generic = handle(await a.keep(b));
    if (!(await generic.$sameObject(b))) throw new Error('Generic call lost the returned reference');
    if ((await a.format(23)) !== 'number:23' || (await a.format('text')) !== 'string:text')
      throw new Error('The emitted overload implementation did not see the input type');
    const { methods } = await a.$discoverMethods();
    const labels = methods
      .filter((method) => method.name === 'label')
      .sort((x, y) => x.declaringDepth - y.declaringDepth);
    if (
      labels.length !== 2 ||
      labels[0].id === labels[1].id ||
      (await bridge.invokeDiscovered(labels[0].id)) !== 'A:first' ||
      (await bridge.invokeDiscovered(labels[1].id)) !== 'base'
    )
      throw new Error('Declaring method identities did not preserve the override and base implementation');
    await Promise.all(methods.map((method) => bridge.releaseDiscovered(method.id)));
    return {
      files: entries.map((type) => type.file).sort(),
      collision: failure,
      interfaceDispatch: true,
      genericIdentity: true,
      overloadValues: true,
      methodIdentities: true,
      superShortcut: true,
    };
  } finally {
    bridge.close();
  }
};

rpc.exports.ergonomics = async () => {
  function assert(condition: unknown, message: string): asserts condition {
    if (!condition) throw new Error(message);
  }

  assert(ArkTS.available === true, 'ArkTS.available must be true');
  // 1. Top-level ArkTS.perform auto-releases scoped handles while keeping retained ones.
  let retainedSub!: import('../lib/live-object.js').LiveHandle;
  const performSummary = await ArkTS.perform(async (ark) => {
    const globalObj = await ark.global();
    assert(await globalObj.$has('Object'), 'globalThis must have Object');
    assert(typeof (await globalObj.$toString()) === 'string', '$toString failed on globalThis');

    // 2. Method-name collision freedom: ArkTS get/set/release/inspect/invoke/create/wait & Map.get/set.
    const Service = await ark.use('CollidingService');
    const svc = handle(await Service.$new());
    assert(svc.$className === 'CollidingService', 'Expected CollidingService $className');
    assert((await svc.get('init')) === 'ready', 'ArkTS .get() collided with bridge');
    assert((await svc.set('k', 'v')) === 'k=v', 'ArkTS .set() collided with bridge');
    assert((await svc.get('k')) === 'v', 'ArkTS .set() did not persist');
    assert((await svc.release('done')) === 'arkts-release:done', 'ArkTS .release() collided with bridge');
    assert((await svc.inspect()) === 'arkts-inspect:2', 'ArkTS .inspect() collided with bridge');
    assert((await svc.invoke('ping')) === 'arkts-invoke:ping', 'ArkTS .invoke() collided with bridge');
    assert((await svc.create('item')) === 'arkts-create:item', 'ArkTS .create() collided with bridge');
    assert((await svc.wait(5)) === 'arkts-wait:5', 'ArkTS .wait() collided with bridge');
    const map = handle(await svc.makeMap());
    assert((await map.get('k')) === 'v', 'Real ArkTS Map.get() collided with bridge');
    await map.set('m2', 'ok');
    assert((await map.get('m2')) === 'ok', 'Real ArkTS Map.set() collided with bridge');

    // 3. Reflection helpers: $instanceOf, $has, $delete, $keys, $dump, $super.
    const Sub = await ark.use('HeapSubEntity');
    const sub = handle(await Sub.$new(7, 'hero'));
    assert((await sub.$instanceOf('HeapSubEntity')) === true, '$instanceOf own class failed');
    assert((await sub.$instanceOf('HeapOnlyEntity')) === true, '$instanceOf parent class failed');
    assert((await sub.$instanceOf('HeapFixtureBase')) === true, '$instanceOf grandparent class failed');
    assert((await sub.$instanceOf(Sub)) === true, '$instanceOf constructor handle failed');
    assert(
      (await sub.$instanceOf('CollidingService')) === false,
      '$instanceOf unrelated class should be false',
    );
    assert((await sub.describe()) === 'sub:hero', 'Sub describe mismatch');
    assert(
      (await (sub.$super as LiveHandle).describe()) === 'entity:37',
      '$super.describe() did not call HeapOnlyEntity.describe',
    );
    assert(
      (await sub.$invokeSuper('describe', [], { depth: 3 })) === 'base',
      'Explicit depth=3 super call failed',
    );
    await sub.$set('tempFlag', 123);
    assert((await sub.$has('tempFlag', { ownOnly: true })) === true, '$has ownOnly failed');
    const keys = await sub.$keys();
    assert(keys.includes('tempFlag') && keys.includes('tag'), '$keys missed own properties');
    assert((await sub.$delete('tempFlag')) === true, '$delete failed');
    assert((await sub.$has('tempFlag', { ownOnly: true })) === false, '$delete did not remove property');
    const dumped = await sub.$dump({ depth: 2 });
    assert(
      typeof dumped === 'object' &&
        dumped !== null &&
        'tag' in dumped &&
        'marker' in dumped &&
        dumped.tag === 'hero' &&
        dumped.marker === 'arkts-heap-only-7',
      '$dump did not snapshot fields',
    );
    const ownInspect = await sub.$inspect({ ownOnly: true, maxStringBytes: 512 });
    assert(
      ownInspect.members.every((m) => m.declaringDepth === 0),
      'ownOnly inspect included prototype members',
    );
    assert(
      String(ownInspect.members.find((m) => m.name === 'note')?.value).length === 300,
      'maxStringBytes override did not work',
    );

    retainedSub = ark.retain(sub);

    // 4. Rich marshaling: special numbers, BigInt, Uint8Array/ArrayBuffer, Date, RegExp, >64KiB strings & bytes, void->undefined.
    const Rich = await ark.use('RichValueFixture');
    assert(Number.isNaN(await Rich.echoNumber(NaN)), 'NaN round-trip failed');
    assert((await Rich.echoNumber(Infinity)) === Infinity, 'Infinity round-trip failed');
    assert((await Rich.echoNumber(-Infinity)) === -Infinity, '-Infinity round-trip failed');
    assert(Object.is(await Rich.echoNumber(-0), -0), '-0 round-trip failed');
    assert(
      (await Rich.nextBigInt(900719925474099312345n)) === 900719925474099312346n,
      'BigInt round-trip failed',
    );
    assert((await Rich.sumBytes(new Uint8Array([10, 20, 30, 40]))) === 100, 'Uint8Array argument failed');
    assert(
      (await Rich.arrayBufferLength(new Uint8Array([1, 2, 3]).buffer)) === 3,
      'ArrayBuffer argument failed',
    );
    assert((await Rich.dateEpoch(new Date(1700000000000))) === 1700000000000, 'Date argument failed');
    assert((await Rich.testRegExp(/arkts-\d+/i, 'ARKTS-42')) === true, 'RegExp argument failed');
    assert((await Rich.returnVoid()) === undefined, 'void return should preserve undefined');

    const largeText = await Rich.bigString(131072);
    assert(
      typeof largeText === 'string' && largeText.length === 131072 && largeText[0] === 'Z',
      '128 KiB string transport failed',
    );

    const liveBuf = handle(await Rich.makeBytes(98304)); // 96 KiB (> 64 KiB!)
    assert(
      liveBuf.$kind === 'bytes' && Reflect.get(liveBuf as object, '$byteLength') === 98304,
      'LiveBytes metadata mismatch',
    );
    const raw = await liveBuf.$bytes();
    assert(
      raw instanceof Uint8Array &&
        raw.length === 98304 &&
        raw[0] === 0 &&
        raw[255] === 255 &&
        raw[98303] === (98303 & 0xff),
      'LiveBytes $bytes() read mismatch',
    );
    await liveBuf.$writeBytes(new Uint8Array([0xde, 0xad, 0xbe, 0xef]), 100);
    assert(
      (await Rich.readByteAt(liveBuf, 100)) === 0xde && (await Rich.readByteAt(liveBuf, 103)) === 0xef,
      'LiveBytes $writeBytes() did not mutate ArkTS buffer in-place',
    );

    // 5. Structured BusinessError fidelity (sync throw + async rejection).
    let syncErr: BridgeError | undefined;
    try {
      await Rich.throwBusinessError(15500001, 'bad param');
    } catch (e) {
      syncErr = e as BridgeError;
    }
    assert(
      syncErr?.code === 'ARKTS_EXCEPTION' &&
        syncErr.arktsName === 'BusinessError' &&
        syncErr.arktsCode === '15500001' &&
        typeof syncErr.arktsStack === 'string' &&
        syncErr.arktsStack.length > 0,
      `Sync BusinessError metadata missing: ${JSON.stringify(syncErr)}`,
    );

    let asyncErr: BridgeError | undefined;
    try {
      await Rich.rejectBusinessError(15500002, 'async fail');
    } catch (e) {
      asyncErr = e as BridgeError;
    }
    assert(
      asyncErr?.code === 'ARKTS_REJECTION' &&
        asyncErr.arktsName === 'BusinessError' &&
        asyncErr.arktsCode === '15500002' &&
        typeof asyncErr.arktsStack === 'string' &&
        asyncErr.arktsStack.length > 0,
      `Async BusinessError metadata missing: ${JSON.stringify(asyncErr)}`,
    );

    // 6. enumerateClasses filters & streaming stop.
    const heapClasses = await ark.enumerateClasses('Heap*');
    assert(
      heapClasses.some((t) => t.name === 'HeapSubEntity') &&
        heapClasses.some((t) => t.name === 'HeapFixtureBase'),
      'Glob enumerateClasses missed Heap* classes',
    );
    const streamed = [];
    let streamDone = false;
    await ark.enumerateClasses({
      name: /^Heap/,
      onMatch(t) {
        streamed.push(t.name);
        return 'stop';
      },
      onComplete() {
        streamDone = true;
      },
    });
    assert(streamed.length === 1 && streamDone, 'Streaming enumerateClasses stop failed');

    // 7. Subclass choose + exact choose + limit + streaming choose early stop.
    const Control = await ark.use('HeapFixtureControl');
    await Control.allocate(3);
    await Control.allocateSub(2);
    try {
      const exactBase = await ark.choose('HeapFixtureBase', { subclasses: false });
      assert(exactBase.length === 0, 'Exact choose(HeapFixtureBase) should find 0 direct instances');

      const polyBase = await ark.choose('HeapFixtureBase', { subclasses: true });
      assert(
        polyBase.length >= 5,
        `Subclass choose(HeapFixtureBase) expected >= 5 instances, got ${polyBase.length}`,
      );
      assert(
        polyBase.some((o) => o.$className === 'HeapOnlyEntity') &&
          polyBase.some((o) => o.$className === 'HeapSubEntity'),
        'Subclass choose did not report runtime subclass names',
      );

      const exactEntity = await ark.choose('HeapOnlyEntity', { subclasses: false });
      assert(
        exactEntity.length >= 3 && exactEntity.every((o) => o.$className === 'HeapOnlyEntity'),
        'Exact choose(HeapOnlyEntity) must return only HeapOnlyEntity instances, got ' +
          JSON.stringify(exactEntity.map((o) => o.$className)),
      );

      const exactSub = await ark.choose('HeapSubEntity', { subclasses: false });
      assert(
        exactSub.length >= 2 && exactSub.every((o) => o.$className === 'HeapSubEntity'),
        'Exact choose(HeapSubEntity) expected >= 2 HeapSubEntity instances',
      );

      const polyEntity = await ark.choose('HeapOnlyEntity', { subclasses: true });
      assert(
        polyEntity.length === exactEntity.length + exactSub.length,
        `Subclass choose(HeapOnlyEntity) expected ${exactEntity.length + exactSub.length}, got ${polyEntity.length}`,
      );

      const limited = await ark.choose('HeapFixtureBase', { subclasses: true, limit: 2 });
      assert(limited.length === 2, `Limited choose expected 2, got ${limited.length}`);

      const visited = [];
      let chooseDone = false;
      await ark.choose('HeapOnlyEntity', {
        subclasses: false,
        onMatch(obj) {
          visited.push(obj.$id);
          if (visited.length === 2) return 'stop';
        },
        onComplete() {
          chooseDone = true;
        },
      });
      assert(visited.length === 2 && chooseDone, 'Streaming choose with stop failed');
    } finally {
      await Control.clearSub();
    }

    return {
      collisionFree: true,
      superVerified: true,
      richTypes: true,
      bytes96KiB: true,
      string128KiB: true,
      businessError: true,
      subclassChoose: true,
    };
  });

  // After ArkTS.perform exits, ONLY retainedSub should remain live!
  assert((await retainedSub.describe()) === 'sub:hero', 'Retained handle did not survive perform()');
  const afterPerformCaps = await ArkTS.capabilities();
  assert(
    afterPerformCaps.liveObjectHandles === 1,
    `Expected exactly 1 retained liveObjectHandle after perform(), got ${afterPerformCaps.liveObjectHandles}`,
  );
  await retainedSub.$release();
  const cleanCaps = await ArkTS.capabilities();
  assert(
    cleanCaps.liveObjectHandles === 0,
    `Expected 0 liveObjectHandles after releasing retained handle, got ${cleanCaps.liveObjectHandles}`,
  );

  // 8. Verify Script.bindWeak auto-GC cleanup when an unscoped handle is dropped.
  let weakAutoReleased = false;
  if (typeof gc === 'function') {
    await (async () => {
      const g = await ArkTS.global();
      assert(g.$id > 0, 'Expected valid global handle');
    })();
    gc();
    const deadline = Date.now() + 2000;
    while (Date.now() < deadline) {
      if ((await ArkTS.capabilities()).liveObjectHandles === 0) {
        weakAutoReleased = true;
        break;
      }
      await new Promise((resolve) => setTimeout(resolve, 20));
    }
    assert(weakAutoReleased, 'Dropped handle was not auto-reaped by Script.bindWeak after gc()');
  }

  return { ...performSummary, performScopedCleanup: true, retainedSurvived: true, weakAutoReleased };
};

rpc.exports.runtimeDiscovery = async () => {
  function assert(condition: unknown, message: string): asserts condition {
    if (!condition) throw new Error(message);
  }
  async function expectCode(fn: () => Promise<unknown>, code: string) {
    let err: BridgeError | undefined;
    try {
      await fn();
    } catch (e) {
      err = e as BridgeError;
    }
    assert(err?.code === code, `Expected error ${code}, got ${err}`);
  }

  const caps = await ArkTS.capabilities();
  assert(caps.runtimeClassDiscovery === true, 'Expected runtimeClassDiscovery=true');
  assert(caps.runtimeModuleDiscovery === true, 'Expected runtimeModuleDiscovery=true');
  assert(caps.runtimeModuleExports === true, 'Expected runtimeModuleExports=true');

  // 1. Confirm EntryAbility and Index are NOT explicitly registered.
  const registered = await ArkTS.enumerateClasses({ source: 'registered' });
  assert(!registered.some((c) => c.name === 'EntryAbility'), 'EntryAbility must not be pre-registered');
  assert(!registered.some((c) => c.name === 'Index'), 'Index must not be pre-registered');

  // 2. Full runtime scan discovers unregistered App classes, @Entry struct, and framework classes.
  const runtime = await ArkTS.enumerateClasses({ source: 'runtime' });
  assert(runtime.length > registered.length, 'Expected runtime scan to discover unloaded-catalog classes');
  const abilityMeta = runtime.find((c) => c.name === 'EntryAbility' && c.module === 'entry');
  const indexMeta = runtime.find((c) => c.name === 'Index' && c.module === 'entry');
  const viewPuMeta = runtime.find((c) => c.name === 'ViewPU');
  assert(
    abilityMeta?.source === 'vm-runtime' && abilityMeta.file === 'ets/entryability/EntryAbility',
    `Missing unregistered EntryAbility in runtime scan: ${JSON.stringify(abilityMeta)}`,
  );
  assert(
    indexMeta?.source === 'vm-runtime' && indexMeta.file === 'ets/pages/Index',
    `Missing unregistered Index in runtime scan: ${JSON.stringify(indexMeta)}`,
  );
  assert(viewPuMeta?.source === 'vm-runtime', 'Missing ArkUI framework class ViewPU in runtime scan');

  // 3. Merged enumerateClasses deduplicates registered + runtime classes cleanly.
  const merged = await ArkTS.enumerateClasses();
  const taskEntries = merged.filter((c) => c.name === 'Task' && c.module === 'entry');
  assert(
    taskEntries.length === 1 && taskEntries[0].recordName?.endsWith('/entry/ets/model/TaskStore'),
    `Registered Task was not deduplicated/enriched with runtime recordName: ${JSON.stringify(taskEntries)}`,
  );

  // 4. Use & choose unregistered classes directly via ArkTS.classes / use() / choose() / ViewPU subclasses.
  const summary = await ArkTS.perform(async (ark) => {
    const EntryAbility = await ark.classes.EntryAbility;
    assert(EntryAbility.$className === 'EntryAbility', 'ArkTS.classes.EntryAbility mismatch');
    const abilities = await ark.choose('EntryAbility');
    assert(abilities.length === 1, `Expected 1 live EntryAbility, got ${abilities.length}`);
    assert((await abilities[0].$get('gadgetEnabled')) === true, 'EntryAbility.gadgetEnabled mismatch');
    assert((await abilities[0].$instanceOf('EntryAbility')) === true, 'EntryAbility $instanceOf failed');

    const IndexCtor = await ark.classes.Index;
    assert(IndexCtor.$className === 'Index', 'ArkTS.classes.Index mismatch');
    const pages = await ark.choose('Index');
    assert(pages.length === 1, `Expected 1 live Index page without registration, got ${pages.length}`);
    assert((await pages[0].$instanceOf('ViewPU')) === true, 'Index should be instanceOf ViewPU');

    const views = await ark.choose('ViewPU');
    assert(
      views.some((v) => v.$className === 'Index'),
      'Subclass choose(ViewPU) did not include live Index',
    );

    // 5. Enumerate loaded ES modules and inspect live exports (named, default, and @ohos kit).
    const modules = await ark.enumerateModules();
    assert(
      modules.some((m) => m.file === 'ets/entryability/EntryAbility'),
      'Missing EntryAbility module',
    );
    assert(
      modules.some((m) => m.file === 'ets/model/TaskStore'),
      'Missing TaskStore module',
    );
    assert(
      modules.some((m) => m.file === 'ets/pages/Index'),
      'Missing Index module',
    );
    assert(
      modules.some((m) => m.recordName === '@ohos:app.ability.UIAbility'),
      'Missing @ohos UIAbility module',
    );

    const abilityMod = await ark.module('EntryAbility');
    const abilityDefault = handle(await abilityMod.$get('default'));
    assert(
      (await abilityDefault.$sameObject(EntryAbility)) === true,
      'EntryAbility default export identity mismatch',
    );

    const taskMod = await ark.module('TaskStore');
    const taskModKeys = await taskMod.$keys();
    assert(
      taskModKeys.includes('Task') && taskModKeys.includes('TaskStore'),
      `Unexpected TaskStore module keys: ${JSON.stringify(taskModKeys)}`,
    );
    const TaskStoreExport = handle(await taskMod.$get('TaskStore'));
    const loadedTasks = handle(await TaskStoreExport.load());
    assert(number(await loadedTasks.$get('length')) >= 0, 'TaskStore.load() via module export failed');

    await expectCode(() => ark.module('NonExistentModuleXYZ'), 'MODULE_NOT_FOUND');

    return {
      runtimeClassCount: runtime.length,
      registeredClassCount: registered.length,
      moduleCount: modules.length,
      unregisteredEntryAbility: true,
      unregisteredIndex: true,
      viewPuSubclassCount: views.length,
      moduleExportsVerified: true,
    };
  });

  const finalCaps = await ArkTS.capabilities();
  assert(
    finalCaps.liveObjectHandles === 0,
    `runtimeDiscovery leaked live handles: ${finalCaps.liveObjectHandles}`,
  );
  return summary;
};
