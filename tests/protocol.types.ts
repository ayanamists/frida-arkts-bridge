import type { Request } from '../lib/protocol.js';

function acceptsRequest(_request: Request) {}

acceptsRequest({ operation: 'heap.read', snapshot: 1, offset: 0 });
// @ts-expect-error A snapshot read requires an offset.
acceptsRequest({ operation: 'heap.read', snapshot: 1 });
// @ts-expect-error A method invocation requires a receiver.
acceptsRequest({ operation: 'heap.object.invoke', method: 'add', arguments: [] });
// @ts-expect-error Encoded references carry a numeric ID.
acceptsRequest({ operation: 'callback.resolve', id: 1, value: { $arkts: 'reference', id: '1' } });
