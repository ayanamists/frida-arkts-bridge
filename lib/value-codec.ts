import { binaryDescriptor, encodeBase64, objectTag } from './binary.js';
import { ScriptCallback } from './callback.js';
import type { Connection } from './connection.js';
import { BridgeError } from './errors.js';
import { LiveObject, liveObject } from './live-object.js';
import type { Scalar, WireValue } from './protocol.js';
import type { HandleScope } from './scope.js';

export function encodeValue(
  bridge: Connection,
  value: unknown,
  visiting = new Set<object>(),
  depth = 0,
): WireValue {
  if (value === undefined) return { $arkts: 'undefined' };
  if (value === null || typeof value === 'string' || typeof value === 'boolean') return value;
  if (typeof value === 'number') {
    if (Number.isNaN(value)) return { $arkts: 'number', value: 'NaN' };
    if (!Number.isFinite(value)) return { $arkts: 'number', value: value < 0 ? '-Infinity' : 'Infinity' };
    if (Object.is(value, -0)) return { $arkts: 'number', value: '-0' };
    return value;
  }
  if (typeof value === 'bigint') return { $arkts: 'bigint', value: value.toString() };
  if (value instanceof LiveObject) return { $arkts: 'reference', id: bridge._objectId(value) };
  if (value instanceof ScriptCallback) {
    if (value._bridge !== bridge || !bridge._callbacks.has(value._id))
      throw new BridgeError('CALLBACK_CLOSED', 'Expected an active callback from this session');
    return { $arkts: 'callback', id: value._id };
  }
  const binary = binaryDescriptor(value);
  if (binary !== null) {
    if (binary.bytes.length > 2 * 1024 * 1024)
      throw new BridgeError('SIZE_LIMIT', 'Binary argument exceeds 2 MiB; write via $writeBytes instead');
    return { $arkts: 'bytes', view: binary.view, base64: encodeBase64(binary.bytes) };
  }
  if (value instanceof Date || objectTag(value) === '[object Date]') {
    const ms = (value as Date).getTime();
    return { $arkts: 'date', ms: Number.isFinite(ms) ? ms : 'NaN' };
  }
  if (value instanceof RegExp || objectTag(value) === '[object RegExp]') {
    return { $arkts: 'regexp', source: (value as RegExp).source, flags: (value as RegExp).flags };
  }
  if (typeof value !== 'object' || depth === 32)
    throw new BridgeError(
      'ARGUMENT_MISMATCH',
      'Expected a scalar, BigInt, binary view, Date, RegExp, live reference, array, or plain record',
    );
  if (visiting.has(value)) throw new BridgeError('ARGUMENT_MISMATCH', 'Cyclic bridge argument');
  visiting.add(value);
  const copy = (key: PropertyKey) => {
    const desc = Object.getOwnPropertyDescriptor(value, key);
    if (desc !== undefined && !('value' in desc))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Bridge arguments cannot contain accessors');
    return encodeValue(bridge, desc?.value, visiting, depth + 1);
  };
  try {
    if (Array.isArray(value)) {
      if (value.length > 8192) throw new BridgeError('SIZE_LIMIT', 'Argument array exceeds 8192 elements');
      return { $arkts: 'array', items: Array.from({ length: value.length }, (_, index) => copy(index)) };
    }
    const prototype = Object.getPrototypeOf(value);
    if (prototype !== null && Object.getPrototypeOf(prototype) !== null)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a plain record');
    const keys = Object.keys(value);
    if (keys.length > 8192) throw new BridgeError('SIZE_LIMIT', 'Argument record exceeds 8192 keys');
    return { $arkts: 'record', items: keys.map((key) => [key, copy(key)]) };
  } finally {
    visiting.delete(value);
  }
}

export function decodeValue(bridge: Connection, input: unknown, scope: HandleScope | null = null) {
  if (input === null || typeof input !== 'object') return input as Scalar | undefined;
  const value = input as Record<string, unknown>;
  if (value.$arkts === 'undefined') return undefined;
  if (value.$arkts === 'number') {
    if (value.value === 'NaN') return NaN;
    if (value.value === 'Infinity') return Infinity;
    if (value.value === '-Infinity') return -Infinity;
    if (value.value === '-0') return -0;
    throw new BridgeError('PROTOCOL_ERROR', 'Invalid special number encoding');
  }
  if (value.$arkts === 'bigint') {
    if (typeof value.value !== 'string') throw new BridgeError('PROTOCOL_ERROR', 'Invalid BigInt encoding');
    return BigInt(value.value);
  }
  if (
    value.$arkts !== 'reference' ||
    typeof value.id !== 'number' ||
    !Number.isInteger(value.id) ||
    value.id < 1 ||
    value.id > 0xffffffff ||
    typeof value.kind !== 'string' ||
    !['object', 'array', 'function', 'promise', 'bytes'].includes(value.kind)
  )
    throw new BridgeError('PROTOCOL_ERROR', 'Expected a marshalled ArkTS value');
  return liveObject(
    bridge,
    value.id,
    value.kind,
    typeof value.className === 'string' ? value.className : undefined,
    typeof value.byteLength === 'number' ? value.byteLength : undefined,
    scope,
  );
}
