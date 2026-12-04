const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { test } = require('node:test');
const vm = require('node:vm');

function createHarness(respond, options = {}) {
  const calls = [];
  const replies = [];
  const releasedObjects = [];
  const closedSessions = [];
  const weakCallbacks = new Map();
  let nextWeak = 1;
  let sessions = 0;
  let pendingCallbacks = options.pendingCallbacks ?? 0;
  let ready = options.ready ?? 1;
  const abi = {
    ready: () => ready,
    pending_callbacks: () => pendingCallbacks,
    release_object(session, id) {
      releasedObjects.push({ session, id });
      return 1;
    },
    open: () => ++sessions,
    submit(session, input) {
      const request = JSON.parse(input);
      calls.push({ session, request });
      replies.push(JSON.stringify(respond(request, calls.length)));
      return calls.length;
    },
    read(_session, ticket, buffer) {
      const reply = replies[ticket - 1];
      if (buffer !== null) buffer.value = reply;
      return reply.length + 1;
    },
    release() {},
    close(session) { closedSessions.push(session); }
  };
  const mod = {
    getExportByName: name => name.replace('frida_arkts_bridge_', ''),
    findExportByName: name => {
      const key = name.replace('frida_arkts_bridge_', '');
      return Object.prototype.hasOwnProperty.call(abi, key) ? key : null;
    }
  };
  const context = {
    Process: {
      codeSigningPolicy: options.policy ?? 'required',
      getModuleByName: () => {
        if (options.missingModule) throw new Error('missing');
        return mod;
      },
      findModuleByName: () => (options.missingModule ? null : mod)
    },
    NativeFunction: function (name) { return abi[name]; },
    Memory: {
      allocUtf8String: value => value,
      alloc: () => ({ readUtf8String() { return this.value; } })
    },
    Script: {
      bindWeak(_target, cb) {
        const id = nextWeak++;
        weakCallbacks.set(id, cb);
        return id;
      },
      unbindWeak(id) {
        const cb = weakCallbacks.get(id);
        weakCallbacks.delete(id);
        // Frida's Script.unbindWeak invokes the callback immediately.
        if (cb) cb();
      }
    },
    NULL: null,
    setTimeout,
    clearTimeout,
    setInterval,
    clearInterval
  };
  vm.runInNewContext(readFileSync(require.resolve('..'), 'utf8'), context);
  return {
    ArkTS: context.ArkTS,
    calls,
    releasedObjects,
    closedSessions,
    weakCallbacks,
    setPendingCallbacks(n) { pendingCallbacks = n; },
    setReady(n) { ready = n; },
    get sessions() { return sessions; }
  };
}

test('ArkTS.available reports readiness without opening a session', () => {
  const readyHarness = createHarness(() => ({ ok: true, result: null }), { ready: 1 });
  for (const name of ['connect', 'configure', 'close'])
    assert.equal(name in readyHarness.ArkTS, false);
  assert.equal(readyHarness.ArkTS.available, true);
  assert.equal(readyHarness.sessions, 0);
  readyHarness.setReady(0);
  assert.equal(readyHarness.ArkTS.available, false);
  assert.equal(readyHarness.sessions, 0);

  const missing = createHarness(() => ({ ok: true, result: null }), { missingModule: true });
  assert.equal(missing.ArkTS.available, false);

  const wrongPolicy = createHarness(() => ({ ok: true, result: null }), { policy: 'optional' });
  assert.equal(wrongPolicy.ArkTS.available, false);
});

test('public operations share one native session until script unload', async () => {
  const h = createHarness(() => ({ ok: true, result: [] }));
  await h.ArkTS.enumerateMethods();
  await h.ArkTS.perform(ark => ark.enumerateRoots());
  assert.deepEqual(h.calls.map(call => call.session), [1, 1]);
  assert.deepEqual(h.closedSessions, []);
  for (const cleanup of h.weakCallbacks.values()) cleanup();
  assert.deepEqual(h.closedSessions, [1]);
});

test('ArkTS.perform auto-releases scoped handles and preserves retained ones', async () => {
  let nextId = 100;
  const h = createHarness(request => {
    if (request.operation === 'heap.type.use')
      return { ok: true, result: { $arkts: 'reference', id: ++nextId, kind: 'function', className: 'Task' } };
    if (request.operation === 'heap.object.construct')
      return { ok: true, result: { $arkts: 'reference', id: ++nextId, kind: 'object', className: 'Task' } };
    if (request.operation === 'heap.object.get')
      return { ok: true, result: { $arkts: 'reference', id: ++nextId, kind: 'array', className: 'Array' } };
    if (request.operation === 'heap.object.releaseMany')
      return { ok: true, result: request.objects.length };
    return { ok: true, result: true };
  });

  let retained;
  const result = await h.ArkTS.perform(async ark => {
    const Task = await ark.use('Task');          // id 101
    const task = await Task.$new('t1');          // id 102
    const tags = await task.$get('tags');        // id 103 (derived from scoped handle!)
    assert.equal(Task.$className, 'Task');
    assert.equal(tags.$kind, 'array');
    retained = ark.retain(task);                 // retained! must NOT be released
    return 'done';
  });

  assert.equal(result, 'done');
  assert.equal(retained.$id, 102);
  const releaseMany = h.calls.find(c => c.request.operation === 'heap.object.releaseMany');
  assert.ok(releaseMany, 'Expected batched releaseMany on perform exit');
  assert.deepEqual(releaseMany.request.objects.sort((a, b) => a - b), [101, 103]);

  // Weak finalizer fires release_object for retained handle when GC runs (skip weak #1 which is the Connection itself).
  assert.equal(h.releasedObjects.length, 0);
  for (const [weakId, cb] of Array.from(h.weakCallbacks.entries())) {
    if (weakId !== 1) cb();
  }
  assert.deepEqual(h.releasedObjects, [{ session: 1, id: 102 }]);
});

test('ArkTS.enumerateClasses supports glob, RegExp, object filters, and streaming callbacks', async () => {
  const types = [
    { name: 'Task', module: 'entry', file: 'ets/model/TaskStore.ets' },
    { name: 'TaskStore', module: 'entry', file: 'ets/model/TaskStore.ets' },
    { name: 'HeapOnlyEntity', module: 'entry', file: 'ets/fixtures/HeapFixtures.ets' },
    { name: 'SameName', module: 'feature', file: 'ets/CatalogA.ets' }
  ];
  const h = createHarness(() => ({ ok: true, result: types }));

  assert.deepEqual(Array.from(await h.ArkTS.enumerateClasses('Task*'), t => t.name), ['Task', 'TaskStore']);
  assert.deepEqual(Array.from(await h.ArkTS.enumerateClasses(/Entity$/), t => t.name), ['HeapOnlyEntity']);
  assert.deepEqual(Array.from(await h.ArkTS.enumerateClasses({ module: 'feature' }), t => t.name), ['SameName']);

  const seen = [];
  let done = false;
  await h.ArkTS.enumerateClasses({
    module: 'entry',
    onMatch(t) {
      seen.push(t.name);
      if (t.name === 'TaskStore') return 'stop';
    },
    onComplete() { done = true; }
  });
  assert.deepEqual(seen, ['Task', 'TaskStore']);
  assert.equal(done, true);
});

test('special numbers, BigInt, binary views, Date, RegExp, and $super encode/decode cleanly', async () => {
  const h = createHarness(request => {
    if (request.operation === 'heap.type.use')
      return { ok: true, result: { $arkts: 'reference', id: 5, kind: 'object', className: 'Sub' } };
    if (request.operation === 'heap.object.invoke' && request.method === 'echo')
      return { ok: true, result: request.arguments[0] };
    if (request.operation === 'heap.object.invokeSuper')
      return { ok: true, result: 'base:' + request.method };
    if (request.operation === 'heap.object.bytes') {
      const slice = Buffer.from([1, 2, 3, 4]).subarray(request.offset, request.offset + (request.length ?? 4));
      return {
        ok: true,
        result: { view: 'Uint8Array', byteLength: 4, offset: request.offset, length: slice.length, base64: slice.toString('base64') }
      };
    }
    if (request.operation === 'heap.object.writeBytes')
      return { ok: true, result: Buffer.from(request.base64, 'base64').length };
    if (request.operation === 'heap.object.get' && request.property === 'buf')
      return { ok: true, result: { $arkts: 'reference', id: 6, kind: 'bytes', className: 'Uint8Array', byteLength: 4 } };
    return { ok: true, result: true };
  });

  const sub = await h.ArkTS.use('Sub');
  assert.ok(Number.isNaN(await sub.echo(NaN)));
  assert.equal(await sub.echo(Infinity), Infinity);
  assert.equal(await sub.echo(-Infinity), -Infinity);
  assert.ok(Object.is(await sub.echo(-0), -0));
  assert.equal(await sub.echo(9007199254740993123456789n), 9007199254740993123456789n);
  assert.equal(await sub.$super.label(42), 'base:label');

  // Verify encoding of Uint8Array, Date, RegExp on the wire.
  await sub.accept(new Uint8Array([0, 255, 16]), new Date(1700000000000), /abc/gi);
  const acceptReq = h.calls.find(c => c.request.method === 'accept').request;
  assert.deepEqual(acceptReq.arguments, [
    { $arkts: 'bytes', view: 'Uint8Array', base64: 'AP8Q' },
    { $arkts: 'date', ms: 1700000000000 },
    { $arkts: 'regexp', source: 'abc', flags: 'gi' }
  ]);

  // Verify LiveBytes $bytes() and $writeBytes().
  const buf = await sub.$get('buf');
  assert.equal(buf.$kind, 'bytes');
  assert.equal(buf.$byteLength, 4);
  assert.equal(String(buf), '[ArkTS Uint8Array(4)#6]');
  assert.deepEqual(Array.from(await buf.$bytes()), [1, 2, 3, 4]);
  assert.equal(await buf.$writeBytes(new Uint8Array([9, 8]), 1), 2);
});

test('structured ArkTS BusinessError fields propagate onto BridgeError', async () => {
  const h = createHarness(() => ({
    ok: false,
    error: {
      code: 'ARKTS_EXCEPTION',
      message: 'BusinessError: parameter error',
      arktsName: 'BusinessError',
      arktsCode: '401',
      arktsStack: 'at foo (App.ets:12:5)'
    }
  }));

  await assert.rejects(h.ArkTS.global(), err => {
    assert.equal(err.code, 'ARKTS_EXCEPTION');
    assert.equal(err.arktsName, 'BusinessError');
    assert.equal(err.arktsCode, '401');
    assert.equal(err.arktsStack, 'at foo (App.ets:12:5)');
    return true;
  });
});

test('callback polling stays idle when pending_callbacks is zero and drains when positive', async () => {
  let delivered = false;
  const h = createHarness(request => {
    if (request.operation === 'callback.take') {
      if (!delivered) {
        delivered = true;
        h.setPendingCallbacks(0);
        return { ok: true, result: { id: 1, callback: 1, arguments: [21] } };
      }
      return { ok: true, result: null };
    }
    return { ok: true, result: true };
  }, { pendingCallbacks: 0 });

  const cb = await h.ArkTS.callback(x => x * 2);
  await new Promise(resolve => setTimeout(resolve, 25));
  assert.equal(h.calls.filter(c => c.request.operation === 'callback.take').length, 0,
    'Idle callback poller must not submit callback.take when pending_callbacks === 0');

  h.setPendingCallbacks(1);
  await new Promise(resolve => setTimeout(resolve, 35));
  const takes = h.calls.filter(c => c.request.operation === 'callback.take');
  const resolves = h.calls.filter(c => c.request.operation === 'callback.resolve');
  assert.equal(takes.length, 1);
  assert.equal(resolves.length, 1);
  assert.equal(resolves[0].request.value, 42);

  await cb.release();
});
