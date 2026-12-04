import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { test } from 'vitest';

const { HeapSnapshot }: typeof import('../lib/api.js').default = createRequire(import.meta.url)('..');

test('heap snapshot schema, queries and validation', () => {
  // Structural tests only. Actual VM dumps are exercised on the ARM64 device;
  // this tiny graph checks malformed-input rejection without shipping heap data.
  function graph() {
    return {
      snapshot: {
        node_count: 3,
        edge_count: 2,
        meta: {
          node_fields: [
            'type',
            'name',
            'id',
            'self_size',
            'edge_count',
            'trace_node_id',
            'detachedness',
            'native_size',
          ],
          node_types: [['object', 'string', 'closure']],
          edge_fields: ['type', 'name_or_index', 'to_node'],
          edge_types: [['property']],
        },
      },
      nodes: [0, 0, 1, 24, 2, 0, 0, 0, 1, 1, 3, 8, 0, 0, 0, 0, 2, 2, 5, 16, 0, 0, 0, 0],
      edges: [0, 3, 8, 0, 4, 16],
      strings: ['module#Example(line:1)[entry]', 'hello', 'module#secret(line:2)[entry]', 'marker', 'secret'],
    };
  }
  const view = new HeapSnapshot({ id: 7, byteSize: 1 }, graph());
  const objects = view.findObjects({ className: 'Example', ownProperty: 'marker' });
  assert.equal(objects.length, 1);
  assert.equal(objects[0].liveObjectHandle, false);
  assert.equal(view.properties(objects[0])[0].target.name, 'hello');
  assert.equal(view.findFunctions({ nameIncludes: '#secret(' }).length, 1);
  assert.throws(
    () => view.properties({ ...objects[0], snapshot: 8 }),
    (e) => (e as { code?: string }).code === 'SNAPSHOT_NODE_INVALID',
  );
  assert.throws(
    () => view.findObjects({ limit: 0 }),
    (e) => (e as { code?: string }).code === 'ARGUMENT_MISMATCH',
  );
  const malformed: ((input: ReturnType<typeof graph>) => void)[] = [
    (j) => {
      j.snapshot.node_count++;
    },
    (j) => {
      j.nodes[4] = 3;
    },
    (j) => {
      j.edges[2] = 7;
    },
    (j) => {
      j.edges[2] = 240;
    },
    (j) => {
      j.edges[1] = 100;
    },
    (j) => {
      j.nodes[0] = 100;
    },
    (j) => {
      j.nodes[3] = -1;
    },
    (j) => {
      // @ts-expect-error The parser must reject malformed JSON string tables.
      j.strings[0] = {};
    },
    (j) => {
      j.snapshot.meta.node_fields[1] = 'type';
    },
    (j) => {
      j.edges.pop();
    },
  ];
  for (const corrupt of malformed) {
    const input = graph();
    corrupt(input);
    assert.throws(
      () => new HeapSnapshot({ id: 7, byteSize: 1 }, input),
      (e) => (e as { code?: string }).code === 'SNAPSHOT_FORMAT',
    );
  }
});
