import assert from 'node:assert/strict';
import { test } from 'vitest';
import { createHarness } from './harness.js';

test('choose sends the same selector for a name and a name-only object', async () => {
  const errorCode = 'LIVE_HEAP_CHOOSE_UNSUPPORTED';
  const context = createHarness(() => ({
    ok: false,
    error: { code: errorCode, message: 'No live heap provider' },
  }));
  const { ArkTS, calls } = context;

  for (const invalid of [
    undefined,
    null,
    '',
    [],
    {},
    { name: 'Foo', module: 1 },
    { name: 'Foo', file: '' },
    { name: 'Foo', moduel: 'entry' },
  ]) {
    // @ts-expect-error Verify runtime rejection for untyped callers.
    await assert.rejects(ArkTS.choose(invalid), { code: 'ARGUMENT_MISMATCH' });
  }
  // @ts-expect-error Verify runtime rejection for untyped callers.
  await assert.rejects(ArkTS.choose('Foo', { subclasses: 'yes' }), { code: 'ARGUMENT_MISMATCH' });
  await assert.rejects(ArkTS.choose('Foo', { limit: 0 }), { code: 'ARGUMENT_MISMATCH' });
  await assert.rejects(ArkTS.choose('Foo', { onComplete() {} }), { code: 'ARGUMENT_MISMATCH' });
  assert.equal(context.sessions, 0);
  assert.deepEqual(calls, []);

  await assert.rejects(ArkTS.choose('Foo'), { code: errorCode });
  await assert.rejects(ArkTS.choose({ name: 'Foo' }), { code: errorCode });
  assert.deepEqual(calls, [
    { session: 1, request: { operation: 'heap.choose', selector: { name: 'Foo' } } },
    { session: 1, request: { operation: 'heap.choose', selector: { name: 'Foo' } } },
  ]);

  const selector = { name: 'Foo', module: 'entry', file: 'ets/model/Foo.ets' };
  await assert.rejects(ArkTS.choose(selector, { subclasses: false, limit: 10 }), { code: errorCode });
  assert.deepEqual(calls[2], {
    session: 1,
    request: { operation: 'heap.choose', selector, subclasses: false, limit: 10 },
  });
});

test('chosen objects separate $-prefixed bridge methods from ArkTS methods', async () => {
  const { ArkTS, calls } = createHarness((request) => ({
    ok: true,
    result:
      request.operation === 'heap.choose'
        ? [
            { $arkts: 'reference', id: 17, kind: 'object', className: 'DemoMap' },
            { $arkts: 'reference', id: 23, kind: 'object', className: 'DemoMap' },
          ]
        : 'object' in request
          ? request.object
          : undefined,
  }));
  const [first, second] = await ArkTS.choose('DemoMap');
  assert.equal(await Promise.resolve(first), first);
  assert.equal(typeof first.toJSON, 'undefined');
  assert.equal(typeof Reflect.get(first, Symbol.iterator), 'undefined');
  assert.equal(first.$id, 17);
  assert.equal(first.$kind, 'object');
  assert.equal(first.$className, 'DemoMap');
  assert.equal(String(first), '[ArkTS DemoMap#17]');
  assert.equal(calls.length, 1);

  // Unprefixed names like get/set/release/inspect/invoke/create/call/wait call ArkTS methods directly!
  const { update, get } = first;
  assert.equal(await update(9, 'next'), 17);
  assert.equal(await get('k'), 17);
  assert.equal(await first.release('arg'), 17);
  assert.equal(await second.update(2), 23);

  // Bridge operations use $ prefix.
  assert.equal(await first.$inspect(), 17);
  assert.equal(await first.$invoke('then'), 17);
  assert.equal(await first.$get('prop'), 17);
  assert.equal(await first.$release(), 17);

  assert.deepEqual(
    calls.slice(1).map((call) => call.request),
    [
      { operation: 'heap.object.invoke', method: 'update', arguments: [9, 'next'], object: 17 },
      { operation: 'heap.object.invoke', method: 'get', arguments: ['k'], object: 17 },
      { operation: 'heap.object.invoke', method: 'release', arguments: ['arg'], object: 17 },
      { operation: 'heap.object.invoke', method: 'update', arguments: [2], object: 23 },
      { operation: 'heap.object.inspect', object: 17 },
      { operation: 'heap.object.invoke', method: 'then', arguments: [], object: 17 },
      { operation: 'heap.object.get', object: 17, property: 'prop' },
      { operation: 'heap.object.release', object: 17 },
    ],
  );
});

test('choose supports streaming onMatch/onComplete with early stop and releases unvisited handles', async () => {
  const { ArkTS, calls } = createHarness((request) => ({
    ok: true,
    result: request.operation === 'heap.choose' ? [10, 11, 12, 13] : 2,
  }));
  const visited: number[] = [];
  let completed = false;
  await ArkTS.choose('Item', {
    onMatch(item) {
      visited.push(item.$id);
      if (item.$id === 11) return 'stop';
    },
    onComplete() {
      completed = true;
    },
  });
  assert.deepEqual(visited, [10, 11]);
  assert.equal(completed, true);
  assert.deepEqual(
    calls.map((c) => c.request),
    [
      { operation: 'heap.choose', selector: { name: 'Item' } },
      { operation: 'heap.object.releaseMany', objects: [12, 13] },
    ],
  );
});
