const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { test } = require('node:test');
const vm = require('node:vm');

function mockBridge(respond) {
  const calls = [];
  const replies = [];
  let sessions = 0;
  const abi = {
    open: () => ++sessions,
    submit(session, input) {
      const request = JSON.parse(input);
      calls.push({ session, request });
      replies.push(JSON.stringify(respond(request)));
      return calls.length;
    },
    read(_session, ticket, buffer) {
      const reply = replies[ticket - 1];
      if (buffer !== null) buffer.value = reply;
      return reply.length + 1;
    },
    release() {},
    close() {}
  };
  const context = {
    Process: {
      codeSigningPolicy: 'required',
      getModuleByName: () => ({ getExportByName: name => name.replace('frida_arkts_bridge_', '') })
    },
    NativeFunction: function (name) { return abi[name]; },
    Memory: {
      allocUtf8String: value => value,
      alloc: () => ({ readUtf8String() { return this.value; } })
    },
    Script: { bindWeak: () => 1, unbindWeak() {} },
    NULL: null,
    setInterval,
    clearInterval
  };
  vm.runInNewContext(readFileSync(require.resolve('../index.js'), 'utf8'), context);
  return { ArkTS: context.ArkTS, calls, get sessions() { return sessions; } };
}

test('choose sends the same selector for a name and a name-only object', async () => {
  const errorCode = 'LIVE_HEAP_CHOOSE_UNSUPPORTED';
  const context = mockBridge(() => ({ ok: false, error: { code: errorCode, message: 'No live heap provider' } }));
  const { ArkTS, calls } = context;

  for (const invalid of [undefined, null, '', [], {}, { name: 'Foo', module: 1 },
    { name: 'Foo', file: '' }, { name: 'Foo', moduel: 'entry' }]) {
    await assert.rejects(ArkTS.choose(invalid), { code: 'ARGUMENT_MISMATCH' });
  }
  assert.equal(context.sessions, 0);
  assert.deepEqual(calls, []);

  await assert.rejects(ArkTS.choose('Foo'), { code: errorCode });
  await assert.rejects(ArkTS.choose({ name: 'Foo' }), { code: errorCode });
  assert.deepEqual(calls, [
    { session: 1, request: { operation: 'heap.choose', selector: { name: 'Foo' } } },
    { session: 1, request: { operation: 'heap.choose', selector: { name: 'Foo' } } }
  ]);

  const bridge = ArkTS.connect();
  const selector = { name: 'Foo', module: 'entry', file: 'ets/model/Foo.ets' };
  try {
    await assert.rejects(bridge.choose(selector), { code: errorCode });
    assert.deepEqual(calls[2], { session: 2, request: { operation: 'heap.choose', selector } });
  } finally {
    bridge.close();
  }
});

test('chosen objects call methods directly on their own handle', async () => {
  const { ArkTS, calls } = mockBridge(request => ({
    ok: true,
    result: request.operation === 'heap.choose' ? [17, 23] : request.object
  }));
  const bridge = ArkTS.connect();
  try {
    const [first, second] = await bridge.choose('Foo');
    assert.equal(await Promise.resolve(first), first);
    assert.equal(typeof first.toJSON, 'undefined');
    assert.equal(typeof first[Symbol.iterator], 'undefined');
    assert.equal(calls.length, 1);

    const { update } = first;
    assert.equal(await update(9, 'next'), 17);
    assert.equal(await second.update(2), 23);
    assert.equal(await first.inspect(), 17);
    assert.equal(await first.invoke('then'), 17);
    assert.equal(await first.release(), 17);
    assert.deepEqual(calls.slice(1).map(call => call.request), [
      { operation: 'heap.object.invoke', method: 'update', arguments: [9, 'next'], object: 17 },
      { operation: 'heap.object.invoke', method: 'update', arguments: [2], object: 23 },
      { operation: 'heap.object.inspect', object: 17 },
      { operation: 'heap.object.invoke', method: 'then', arguments: [], object: 17 },
      { operation: 'heap.object.release', object: 17 }
    ]);
  } finally {
    bridge.close();
  }
});
