import { Connection } from '../lib/connection.js';
import type { BridgeError } from '../lib/errors.js';
import type { DiscoveredMethod, Discovery } from '../lib/protocol.js';

rpc.exports.discovery = async (generation) => {
  const bridge = new Connection({ timeout: 20000 });
  const records: Record<string, unknown>[] = [];
  function assert(value: unknown, message: string): asserts value {
    if (!value) throw new Error(message);
  }
  function equal(actual: unknown, expected: unknown, label: string) {
    assert(JSON.stringify(actual) === JSON.stringify(expected), `${label}: ${JSON.stringify(actual)}`);
    records.push({ label, result: actual });
  }
  async function error(operation: () => Promise<unknown>, code: string) {
    let caught: BridgeError | undefined;
    try {
      await operation();
    } catch (value) {
      caught = value as BridgeError;
    }
    assert(caught && caught.code === code, `Expected ${code}, got ${caught}`);
    records.push({ label: 'expected error', code: caught.code });
  }
  const initial = await bridge.capabilities();
  equal(initial.discoveredMethodHandles, 0, 'previous script method handles released');
  equal(initial.activeSnapshots, 0, 'previous script snapshots released');
  const roots = await bridge.enumerateRoots();
  assert(
    roots.some((r) => r.name === '$global' && r.source === 'napi-global'),
    'NAPI global root missing',
  );
  assert(
    !roots.some((r) => r.name.includes('HeapOnlyEntity')),
    'Heap fixture instances must not be registered',
  );
  const globalMethods = await bridge.discoverMethods('$global');
  equal(globalMethods.coverage, 'napi-global-own-properties', 'global discovery scope');
  assert(globalMethods.methods.length > 0, 'NAPI global functions missing');
  const typed = await bridge.enumerateMethods();
  assert(
    !typed.some((m) => ['hiddenMultiply', 'hiddenScale', 'inheritedSecret'].includes(m.name)),
    'Discovery target was manually registered',
  );
  const math = await bridge.discoverMethods('fixture.math');
  const instance = await bridge.discoverMethods('fixture.counterA');
  assert(!math.truncated && !instance.truncated, 'Fixture discovery was truncated');
  assert(instance.skippedAccessors >= 1, 'Getter was not recognized');
  function method(discovery: Discovery, name: string, base = false) {
    const matches = discovery.methods
      .filter((m) => m.name === name)
      .sort((a, b) => a.declaringDepth - b.declaringDepth);
    assert(matches.length !== 0, `Missing runtime method ${name}`);
    const result = matches[base ? matches.length - 1 : 0];
    assert(
      result.parameters === null && result.returnType === null,
      'Runtime discovery must not invent signatures',
    );
    assert(result.source === 'runtime-property-descriptor', 'Incorrect discovery source');
    return result;
  }
  async function call(target: DiscoveredMethod, args: unknown[], expected: unknown) {
    equal(
      await bridge.invokeDiscovered(target.id, args),
      expected,
      `${target.name}@${target.declaringDepth}`,
    );
    const thread = bridge.lastExecution;
    assert(thread, 'Missing execution details');
    assert(
      thread.registrationThread === thread.executionThread && thread.executionThread !== thread.originThread,
      'Incorrect ArkTS call thread',
    );
    records[records.length - 1].threads = thread;
  }
  // M2A's suite leaves counterA at 7; these methods were not in its descriptor table.
  const privateStatic = method(math, 'hiddenMultiply');
  const privateInstance = method(instance, 'hiddenScale');
  await call(privateStatic, [3, 4], 13);
  await call(privateInstance, [5], 35);
  await call(method(instance, 'inheritedSecret'), ['hello'], 'inherited:hello');
  await call(method(instance, 'echo'), ['hello'], 'A:hello');
  await call(method(instance, 'echo', true), ['hello'], 'base:hello');
  await call(method(math, 'getterCount'), [], 0);
  const foreign = new Connection();
  await error(() => foreign.invokeDiscovered(privateInstance.id, [1]), 'METHOD_HANDLE_INVALID');
  foreign.close();
  await call(privateInstance, [2], 14);
  await bridge.releaseDiscovered(privateStatic.id);
  await error(() => bridge.invokeDiscovered(privateStatic.id, [1, 2]), 'METHOD_HANDLE_INVALID');
  await error(() => bridge.discoverMethods('unknown.root'), 'ROOT_NOT_FOUND');
  // @ts-expect-error Exercise runtime validation on malformed input.
  await error(() => ArkTS.choose({ module: 1, name: 'HeapOnlyEntity' }), 'ARGUMENT_MISMATCH');
  if (!initial.liveHeapChoose) {
    await error(() => ArkTS.choose('HeapOnlyEntity'), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
    await error(() => ArkTS.choose({ name: 'HeapOnlyEntity' }), 'LIVE_HEAP_CHOOSE_UNSUPPORTED');
    await error(
      () => bridge.choose({ module: 'entry', file: 'ets/fixtures/HeapFixtures.ets', name: 'HeapOnlyEntity' }),
      'LIVE_HEAP_CHOOSE_UNSUPPORTED',
    );
  }
  const control = await bridge.discoverMethods('fixture.heapControl');
  let heap: Record<string, unknown> | undefined;
  if (generation === 0) {
    await call(method(control, 'allocate'), [3], 3);
    const started = Date.now();
    const metadata = await bridge.captureHeapSnapshot();
    const foreignHeap = new Connection();
    await error(() => foreignHeap.readHeapChunk(metadata.id, 0), 'SNAPSHOT_INVALID');
    foreignHeap.close();
    const snapshot = await bridge.loadHeapSnapshot(metadata);
    const objects = snapshot.findObjects({ className: 'HeapOnlyEntity', ownProperty: 'marker' });
    equal(objects.length, 3, 'real unregistered heap instances');
    assert(
      objects.every((o) => o.liveObjectHandle === false),
      'Snapshot IDs must not become live object handles',
    );
    const markers = objects
      .map((object) => snapshot.properties(object).find((p) => p.name === 'marker')?.target.name)
      .sort();
    equal(
      markers,
      ['arkts-heap-only-0', 'arkts-heap-only-1', 'arkts-heap-only-2'],
      'heap-only object properties',
    );
    const functions = snapshot.findFunctions({ nameIncludes: 'HeapFixtures.ts#reveal(' });
    assert(functions.length >= 1, 'Unregistered private method metadata missing from real heap');
    await error(() => bridge.readHeapChunk(metadata.id, 0), 'SNAPSHOT_INVALID');
    await error(() => bridge.invokeDiscovered(String(objects[0].id), []), 'METHOD_HANDLE_INVALID');
    await call(method(control, 'clear'), [], 0);
    const after = await bridge.takeHeapSnapshot();
    equal(
      after.findObjects({ className: 'HeapOnlyEntity', ownProperty: 'marker' }).length,
      0,
      'released ArkTS instances absent after runtime heap GC',
    );
    equal(
      snapshot.findObjects({ className: 'HeapOnlyEntity', ownProperty: 'marker' }).length,
      3,
      'old snapshot remains historical metadata',
    );
    equal((await bridge.capabilities()).activeSnapshots, 0, 'snapshot files and descriptors released');
    const orphaned = new Connection({ timeout: 20000 });
    const orphanedSnapshot = await orphaned.captureHeapSnapshot();
    equal((await bridge.capabilities()).activeSnapshots, 1, 'unread snapshot retained by its owner');
    orphaned.close();
    equal((await bridge.capabilities()).activeSnapshots, 0, 'close reaped an unread snapshot descriptor');
    await error(() => bridge.readHeapChunk(orphanedSnapshot.id, 0), 'SNAPSHOT_INVALID');
    await call(method(math, 'getterCount'), [], 0);
    heap = {
      before: { metadata, nodeCount: snapshot.nodeCount, edgeCount: snapshot.edgeCount, objects, functions },
      after: {
        metadata: after.metadata,
        nodeCount: after.nodeCount,
        edgeCount: after.edgeCount,
        matchingInstances: 0,
      },
      elapsedMs: Date.now() - started,
      markers,
    };
  } else {
    await call(method(control, 'count'), [], 0);
    heap = {
      skipped: 'Heap capture and GC were checked in this process first script generation',
      fixtureCount: 0,
    };
  }
  globalThis.discoveryBridge = bridge;
  equal(Process.codeSigningPolicy, 'required', 'policy remains required after discovery and heap capture');
  const tracer = /^TracerPid:\s*(\d+)/m.exec(File.readAllText('/proc/self/status'));
  assert(tracer !== null && Number(tracer[1]) === 0, 'A tracer appeared during discovery or heap capture');
  return { passed: true, capabilities: await bridge.capabilities(), roots, math, instance, heap, records };
};
