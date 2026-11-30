rpc.exports.liveChoose = async function (expectBackend) {
  function assert(value, message) { if (!value) throw new Error(message); }
  async function reject(operation, code) {
    let failure;
    try { await operation(); } catch (error) { failure = error; }
    assert(failure?.code === code, 'Expected ' + code + ', got ' + failure);
  }

  assert(Process.codeSigningPolicy === 'required', 'Expected required code signing');
  const tracer = /^TracerPid:\s*(\d+)/m.exec(File.readAllText('/proc/self/status'));
  assert(tracer && Number(tracer[1]) === 0, 'Expected a process without a tracer');
  const bridge = ArkTS.connect({ timeout: 20000 });
  const name = 'HeapOnlyEntity';
  const selector = { name, module: 'entry', file: 'ets/fixtures/HeapFixtures.ets' };
  try {
    const initial = await bridge.capabilities();
    assert(initial.liveHeapChoose === expectBackend, 'Unexpected live heap capability');
    assert(initial.registeredHeapTypes >= 1 && initial.liveObjectHandles === 0, 'Unexpected initial heap state');
    await reject(() => ArkTS.choose({ name, module: 1 }), 'ARGUMENT_MISMATCH');
    const threadCheck = () => {
      const t = bridge.lastExecution;
      assert(t.executionThread === t.registrationThread && t.executionThread !== t.originThread, 'Wrong VM thread');
    };
    if (!expectBackend) {
      await reject(() => ArkTS.choose(name), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      await reject(() => ArkTS.choose({ name }), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      await reject(() => bridge.choose(selector), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
      threadCheck();
      const final = await bridge.capabilities();
      assert(final.liveObjectHandles === 0, 'Unsupported query leaked handles');
      return { backend: false, selectors: 3, code: 'LIVE_HEAP_CHOOSE_UNSUPPORTED', threads: bridge.lastExecution };
    }

    await reject(() => bridge.choose({ name, module: 'missing' }), 'HEAP_TYPE_NOT_FOUND');
    let values;
    for (const find of [() => ArkTS.choose(name), () => ArkTS.choose({ name }), () => bridge.choose(selector)]) {
      const handles = await find();
      try {
        values = (await Promise.all(handles.map(object => object.reveal()))).sort((a, b) => a - b);
        assert(JSON.stringify(values) === '[30,31,32]', 'Unexpected live fixture instances: ' + JSON.stringify(values));
      } finally {
        await Promise.all(handles.map(object => object.release()));
      }
      await reject(() => handles[0].inspect(), 'OBJECT_HANDLE_INVALID');
      await reject(() => handles[0].reveal(), 'OBJECT_HANDLE_INVALID');
    }
    threadCheck();
    const orphaned = await bridge.choose(selector);
    const object = orphaned[0];
    assert(await Promise.resolve(object) === object, 'Live object must survive Promise adoption');
    const inspection = await object.inspect();
    const member = (name, depth) =>
      inspection.members.find(item => item.name === name && item.declaringDepth === depth);
    const value = member('value', 0);
    const marker = member('marker', 0);
    const labels = member('labels', 0);
    const note = member('note', 0);
    const preview = member('preview', 1);
    assert(!inspection.truncated, 'Unexpected truncation of fixture inspection');
    assert(value?.kind === 'data' && value.valueType === 'number' && values.includes(value.value),
      'Missing current private value');
    assert(marker?.value === 'arkts-heap-only-' + (value.value - 30), 'Wrong object identity');
    assert(labels?.valueType === 'array' && !('value' in labels), 'Expected shallow array metadata');
    assert(note?.valueType === 'string' && note.valueOmitted && !('value' in note), 'Expected a bounded string value');
    assert(preview?.kind === 'accessor' && preview.getter && !preview.setter, 'Getter metadata missing');
    assert(member('reveal', 1)?.kind === 'method', 'Private method missing');
    assert(member('fixtureKind', 2)?.kind === 'method', 'Inherited method missing');
    assert(await object.fixtureKind() === 'heap-fixture', 'Inherited method returned an incorrect value');
    await reject(() => object.missingFixtureMethod(), 'METHOD_NOT_FOUND');
    assert(await object.advance(5) === value.value + 5, 'Direct call did not update its receiver');
    try {
      const updated = await object.inspect();
      assert(updated.members.find(item => item.name === 'value')?.value === value.value + 5,
        'Inspection did not read the current receiver');
    } finally {
      await object.invoke('advance', [-5]);
    }
    threadCheck();
    const foreign = ArkTS.connect();
    try {
      await reject(() => foreign._request({ operation: 'heap.object.inspect', object: object._id }),
        'OBJECT_HANDLE_INVALID');
      await reject(() => foreign._request({ operation: 'heap.object.release', object: object._id }),
        'OBJECT_HANDLE_INVALID');
      assert((await foreign.capabilities()).liveObjectHandles === 3, 'Expected three retained objects');
    } finally {
      bridge.close();
      const final = await foreign.capabilities();
      assert(final.liveObjectHandles === 0, 'Closing a session did not reap its objects');
      foreign.close();
    }
    return { backend: true, values, inspected: true, directCalls: ['reveal', 'fixtureKind', 'advance'], released: true };
  } finally {
    bridge.close();
  }
};

rpc.exports.stockLiveChooseLifetime = async function () {
  const runtime = Process.getModuleByName('libark_jsruntime.so');
  if (runtime.path !== '/system/lib64/platformsdk/libark_jsruntime.so')
    throw new Error('Expected the system Ark VM');

  const bridge = ArkTS.connect({ timeout: 20000 });
  try {
    const objects = await bridge.choose('HeapOnlyEntity');
    const readValues = async () =>
      (await Promise.all(objects.map(object => object.reveal()))).sort((a, b) => a - b);
    const before = await readValues();
    const control = await bridge.discoverMethods('fixture.heapControl');
    const clear = control.methods.find(method => method.name === 'clear');
    if (await bridge.invokeDiscovered(clear.id) !== 0) throw new Error('Fixture still owns instances');
    const collect = async () => {
      const snapshot = await bridge.captureHeapSnapshot();
      await bridge.releaseHeapSnapshot(snapshot.id);
    };
    await collect();
    const after = await readValues();
    if (JSON.stringify(before) !== '[30,31,32]' || JSON.stringify(after) !== '[30,31,32]')
      throw new Error('Unexpected instance values across collection');

    await Promise.all(objects.map(object => object.release()));
    await collect();
    const remaining = await bridge.choose('HeapOnlyEntity');
    if (remaining.length !== 0) throw new Error('Released instances still match after collection');
    return { runtime: runtime.path, before, after, remaining: remaining.length };
  } finally {
    bridge.close();
  }
};

rpc.exports.objectValues = async function () {
  const bridge = ArkTS.connect();
  const foreign = ArkTS.connect();
  try {
    const types = await bridge.enumerateTypes();
    const type = types.find(item => item.name === 'HeapOnlyEntity' && item.module === 'entry');
    if (type === undefined) throw new Error('Fixture type was not discoverable');
    const constructor = await bridge.use(type);
    const object = await constructor.create(17);
    const other = await constructor.create(18);
    if (await object.reveal() !== 47 || await other.reveal() !== 48)
      throw new Error('Constructor or receiver identity mismatch');
    const alias = await object.echoObject(other);
    if (!(await alias.sameObject(other)) || await alias.sameObject(object))
      throw new Error('Reference argument/return lost its identity');
    const payload = { label: 'copied', codes: [4, null, undefined], member: alias };
    Object.defineProperty(payload, '__proto__', { value: 'data-key', enumerable: true });
    await object.set('payload', payload);
    const copied = await object.get('payload');
    const array = await copied.get('codes');
    const items = await array.items();
    if (await copied.get('label') !== 'copied' || await copied.get('__proto__') !== 'data-key' ||
        await array.get('length') !== 3 || items[0] !== 4 || items[1] !== null || items[2] !== undefined)
      throw new Error('Value conversion mismatch');
    const nested = await copied.get('member');
    if (!(await nested.sameObject(other))) throw new Error('Nested reference lost its identity');
    const multiplier = await object.multiplier(3);
    if (await multiplier.call(7) !== 21) throw new Error('Returned ArkTS function did not retain its capture');
    await multiplier.release();
    const snapshot = await bridge.captureHeapSnapshot();
    await bridge.releaseHeapSnapshot(snapshot.id);
    if (await object.reveal() !== 47 || await alias.reveal() !== 48)
      throw new Error('Constructed or returned references did not survive collection');
    const promise = await object.invoke('later', [20], { await: false });
    const [direct, waited] = await Promise.all([other.later(10), promise.wait()]);
    if (!(await direct.sameObject(other)) || !(await waited.sameObject(object)))
      throw new Error('Promise completion lost its returned object');
    await promise.release();
    let rejection;
    try { await object.rejectLater('m3a rejected'); } catch (error) { rejection = error; }
    if (rejection?.code !== 'ARKTS_REJECTION' || !rejection.message.includes('m3a rejected'))
      throw new Error('ArkTS Promise rejection was lost');

    const foreignType = await foreign.use(type);
    const foreignObject = await foreignType.create(19);
    let failure;
    try { await object.echoObject(foreignObject); } catch (error) { failure = error.code; }
    if (failure !== 'OBJECT_HANDLE_INVALID') throw new Error('Foreign object was accepted');
    await other.release();
    if (await alias.reveal() !== 48) throw new Error('Releasing one handle invalidated its alias');
    failure = undefined;
    try { await object.echoObject(other); } catch (error) { failure = error.code; }
    if (failure !== 'OBJECT_HANDLE_INVALID') throw new Error('Released argument was accepted');
    const callback = await bridge.callback(async item => {
      try {
        return await item.advance(5);
      } finally {
        await item.release();
      }
    });
    const reentered = await Promise.all([object.withCallback(callback), alias.withCallback(callback)]);
    if (JSON.stringify(reentered) !== '[52,53]') throw new Error('Concurrent callbacks did not reenter the correct objects');
    await callback.release();
    failure = undefined;
    try { await object.withCallback(callback); } catch (error) { failure = error.code; }
    if (failure !== 'CALLBACK_CLOSED') throw new Error('Released callback was accepted');
    const rejecting = await bridge.callback(async item => {
      await item.release();
      throw new Error('m3a callback rejected');
    });
    try {
      let error;
      try { await object.withCallback(rejecting); } catch (caught) { error = caught; }
      if (error?.code !== 'ARKTS_REJECTION' || !error.message.includes('m3a callback rejected'))
        throw new Error('Callback rejection did not propagate through ArkTS');
    } finally {
      await rejecting.release();
    }
    let entered, resume;
    const active = new Promise(resolve => { entered = resolve; });
    const suspended = new Promise(resolve => { resume = resolve; });
    const cancelled = await bridge.callback(async item => {
      await item.release();
      entered();
      await suspended;
      return 1;
    });
    try {
      const completion = object.withCallback(cancelled).then(() => null, error => error);
      await Promise.race([active, completion.then(() => { throw new Error('Callback did not start before completion'); })]);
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
    return { constructed: true, identity: true, array: [4, 'null', 'undefined'],
      foreignRejected: true, asyncResults: true, rejection: rejection.code, reentered, callbacksReleased: true };
  } finally {
    foreign.close();
    bridge.close();
  }
};

rpc.exports.m3aCleanup = async function () {
  const bridge = ArkTS.connect();
  try {
    const caps = await bridge.capabilities();
    for (const key of ['liveObjectHandles', 'discoveredMethodHandles', 'activeSnapshots', 'registeredCallbacks', 'pendingCallbacks'])
      if (caps[key] !== 0) throw new Error('Previous script retained ' + key + ': ' + caps[key]);
    return { references: 0, callbacks: 0, snapshots: 0 };
  } finally {
    bridge.close();
  }
};

rpc.exports.catalogDispatch = async function () {
  const bridge = ArkTS.connect();
  try {
    const types = await bridge.enumerateTypes();
    const entries = types.filter(type => type.name === 'SameName');
    if (entries.length !== 2 || !types.some(type => type.name === 'Task' && type.file === 'ets/model/TaskStore.ets'))
      throw new Error('Generated catalog missed module declarations');
    let failure;
    try { await bridge.use('SameName'); } catch (error) { failure = error.code; }
    if (failure !== 'AMBIGUOUS_HEAP_TYPE') throw new Error('Short name collision did not require file identity');
    const find = suffix => bridge.use(entries.find(type => type.file.endsWith(suffix)));
    const left = await find('CatalogA.ets');
    const right = await find('CatalogB.ets');
    if (await left.origin() !== 'catalog-a') throw new Error('Private static method was not resolved');
    const a = await left.create('first');
    const b = await right.create('second');
    if (await a.label() !== 'A:first' || await a.dispatch(b) !== 'B:second')
      throw new Error('Method or interface dispatch reached the wrong implementation');
    const generic = await a.keep(b);
    if (!(await generic.sameObject(b))) throw new Error('Generic call lost the returned reference');
    if (await a.format(23) !== 'number:23' || await a.format('text') !== 'string:text')
      throw new Error('The emitted overload implementation did not see the input type');
    const { methods } = await a.discoverMethods();
    const labels = methods.filter(method => method.name === 'label').sort((x, y) => x.declaringDepth - y.declaringDepth);
    if (labels.length !== 2 || labels[0].id === labels[1].id ||
        await bridge.invokeDiscovered(labels[0].id) !== 'A:first' ||
        await bridge.invokeDiscovered(labels[1].id) !== 'base')
      throw new Error('Declaring method identities did not preserve the override and base implementation');
    await Promise.all(methods.map(method => bridge.releaseDiscovered(method.id)));
    return { files: entries.map(type => type.file).sort(), collision: failure,
      interfaceDispatch: true, genericIdentity: true, overloadValues: true, methodIdentities: true };
  } finally {
    bridge.close();
  }
};
