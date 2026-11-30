const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { test } = require('node:test');
const vm = require('node:vm');

function createHarness(respond) {
  const calls = [];
  const replies = [];
  const weakCallbacks = new Map();
  let nextWeak = 1;
  let sessions = 0;
  const abi = {
    ready: () => 1,
    pending_callbacks: () => 0,
    release_object: () => 1,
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
    close() {}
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
      codeSigningPolicy: 'required',
      getModuleByName: () => mod,
      findModuleByName: () => mod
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
        if (cb) cb();
      }
    },
    NULL: null,
    setTimeout,
    clearTimeout,
    setInterval,
    clearInterval
  };
  vm.runInNewContext(readFileSync(require.resolve('../index.js'), 'utf8'), context);
  return {
    ArkTS: context.ArkTS,
    calls,
    get sessions() { return sessions; }
  };
}

test('ArkTS.classes proxy resolves classes and scopes inside perform()', async () => {
  let nextId = 10;
  const h = createHarness(request => {
    if (request.operation === 'heap.type.use')
      return { ok: true, result: { $arkts: 'reference', id: ++nextId, kind: 'function', className: request.selector.name } };
    if (request.operation === 'heap.object.releaseMany')
      return { ok: true, result: request.objects.length };
    return { ok: true, result: true };
  });

  // Promise adoption of ArkTS.classes itself must not trigger heap.type.use("then").
  assert.equal(await Promise.resolve(h.ArkTS.classes), h.ArkTS.classes);
  assert.equal(h.sessions, 0);

  const direct = await h.ArkTS.classes.EntryAbility;
  assert.equal(direct.$className, 'EntryAbility');
  assert.deepEqual(h.calls[0].request, {
    operation: 'heap.type.use',
    selector: { name: 'EntryAbility' }
  });
  await direct.$release();

  await h.ArkTS.perform(async ark => {
    const Index = await ark.classes.Index;
    assert.equal(Index.$className, 'Index');
  });
  const releaseCall = h.calls.find(c => c.request.operation === 'heap.object.releaseMany');
  assert.deepEqual(releaseCall.request.objects, [12]);
  h.ArkTS.close();
});

test('enumerateClasses supports source/recordName filters and entries pass directly to use/choose', async () => {
  const runtimeEntries = [
    { name: 'EntryAbility', module: 'entry', file: 'ets/entryability/EntryAbility', recordName: '&entry/src/main/ets/entryability/EntryAbility&', source: 'vm-runtime' },
    { name: 'ViewPU', source: 'vm-runtime' },
    { name: 'Task', module: 'entry', file: 'ets/model/TaskStore.ets', recordName: '&entry/src/main/ets/model/TaskStore&', source: 'app-registration' }
  ];
  const h = createHarness(request => {
    if (request.operation === 'heap.types') {
      if (request.source === 'registered')
        return { ok: true, result: runtimeEntries.filter(e => e.source === 'app-registration') };
      if (request.source === 'runtime')
        return { ok: true, result: runtimeEntries.map(e => ({ ...e, source: 'vm-runtime' })) };
      return { ok: true, result: runtimeEntries };
    }
    if (request.operation === 'heap.type.use')
      return { ok: true, result: { $arkts: 'reference', id: 42, kind: 'function', className: request.selector.name } };
    if (request.operation === 'heap.choose')
      return { ok: true, result: [] };
    return { ok: true, result: true };
  });

  await assert.rejects(h.ArkTS.enumerateClasses({ source: 'invalid' }), { code: 'ARGUMENT_MISMATCH' });
  assert.equal(h.sessions, 0);

  const runtimeOnly = await h.ArkTS.enumerateClasses({ source: 'runtime', recordName: '*EntryAbility*' });
  assert.equal(runtimeOnly.length, 1);
  assert.equal(runtimeOnly[0].name, 'EntryAbility');
  assert.deepEqual(h.calls[0].request, { operation: 'heap.types', source: 'runtime' });

  // Classes without module/file must not match a module filter, and must still pass cleanly to use().
  const withMod = await h.ArkTS.enumerateClasses({ module: '*' });
  assert.deepEqual(Array.from(withMod, x => x.name), ['EntryAbility', 'Task']);

  // Passing entries returned by enumerateClasses (with source + recordName) directly into use() / choose().
  const ctor1 = await h.ArkTS.use(runtimeOnly[0]);
  assert.equal(ctor1.$className, 'EntryAbility');
  assert.deepEqual(h.calls[2].request, {
    operation: 'heap.type.use',
    selector: {
      name: 'EntryAbility',
      module: 'entry',
      file: 'ets/entryability/EntryAbility',
      recordName: '&entry/src/main/ets/entryability/EntryAbility&'
    }
  });

  const viewPu = (await h.ArkTS.enumerateClasses('ViewPU'))[0];
  await h.ArkTS.choose(viewPu);
  assert.deepEqual(h.calls[4].request, {
    operation: 'heap.choose',
    selector: { name: 'ViewPU' }
  });
  h.ArkTS.close();
});

test('enumerateModules and module() validate arguments, filter, stream, and scope handles', async () => {
  const modules = [
    { recordName: '&entry/src/main/ets/entryability/EntryAbility&', module: 'entry', file: 'ets/entryability/EntryAbility' },
    { recordName: '&entry/src/main/ets/model/TaskStore&', module: 'entry', file: 'ets/model/TaskStore' },
    { recordName: '&entry/src/main/ets/pages/Index&', module: 'entry', file: 'ets/pages/Index' }
  ];
  let nextId = 50;
  const h = createHarness(request => {
    if (request.operation === 'vm.modules') return { ok: true, result: modules };
    if (request.operation === 'vm.module.exports')
      return { ok: true, result: { $arkts: 'reference', id: ++nextId, kind: 'object', className: 'Object' } };
    if (request.operation === 'heap.object.releaseMany')
      return { ok: true, result: request.objects.length };
    return { ok: true, result: true };
  });

  for (const invalid of [undefined, null, '', '   ', [], {}, { unknown: 'x' }, { file: '' }]) {
    await assert.rejects(h.ArkTS.module(invalid), { code: 'ARGUMENT_MISMATCH' });
  }
  await assert.rejects(h.ArkTS.enumerateModules({ badKey: 1 }), { code: 'ARGUMENT_MISMATCH' });
  await assert.rejects(h.ArkTS.enumerateModules({ onComplete() {} }), { code: 'ARGUMENT_MISMATCH' });
  assert.equal(h.sessions, 0);

  const taskMods = await h.ArkTS.enumerateModules('*TaskStore*');
  assert.equal(taskMods.length, 1);
  assert.equal(taskMods[0].file, 'ets/model/TaskStore');

  const streamed = [];
  let completed = false;
  await h.ArkTS.enumerateModules({
    module: 'entry',
    onMatch(m) {
      streamed.push(m.file);
      if (streamed.length === 2) return 'stop';
    },
    onComplete() { completed = true; }
  });
  assert.deepEqual(streamed, ['ets/entryability/EntryAbility', 'ets/model/TaskStore']);
  assert.equal(completed, true);

  await h.ArkTS.perform(async ark => {
    const mod1 = await ark.module('TaskStore');
    const mod2 = await ark.module(taskMods[0]);
    assert.equal(mod1.$id, 51);
    assert.equal(mod2.$id, 52);
  });

  assert.deepEqual(h.calls[2].request, {
    operation: 'vm.module.exports',
    selector: { query: 'TaskStore' }
  });
  assert.deepEqual(h.calls[3].request, {
    operation: 'vm.module.exports',
    selector: {
      recordName: '&entry/src/main/ets/model/TaskStore&',
      module: 'entry',
      file: 'ets/model/TaskStore'
    }
  });
  const releaseCall = h.calls.find(c => c.request.operation === 'heap.object.releaseMany');
  assert.deepEqual(releaseCall.request.objects, [51, 52]);
  h.ArkTS.close();
});
