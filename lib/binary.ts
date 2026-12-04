import { BridgeError } from './errors.js';

export const BINARY_CHUNK_BYTES = 1024 * 1024;
const BASE64_ALPHABET = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
const BASE64_DECODE = new Int16Array(128).fill(-1);
for (let i = 0; i < BASE64_ALPHABET.length; i++) BASE64_DECODE[BASE64_ALPHABET.charCodeAt(i)] = i;

export function encodeBase64(bytes: Uint8Array) {
  let out = '';
  const len = bytes.length;
  for (let i = 0; i < len; i += 3) {
    const a = bytes[i];
    const b = i + 1 < len ? bytes[i + 1] : 0;
    const c = i + 2 < len ? bytes[i + 2] : 0;
    const triple = (a << 16) | (b << 8) | c;
    out += BASE64_ALPHABET[(triple >> 18) & 63];
    out += BASE64_ALPHABET[(triple >> 12) & 63];
    out += i + 1 < len ? BASE64_ALPHABET[(triple >> 6) & 63] : '=';
    out += i + 2 < len ? BASE64_ALPHABET[triple & 63] : '=';
  }
  return out;
}

export function decodeBase64(input: string) {
  if (typeof input !== 'string' || input.length % 4 !== 0)
    throw new BridgeError('PROTOCOL_ERROR', 'Invalid Base64 length');
  if (input.length === 0) return new Uint8Array(0);
  let pad = 0;
  if (input.endsWith('==')) pad = 2;
  else if (input.endsWith('=')) pad = 1;
  const out = new Uint8Array((input.length / 4) * 3 - pad);
  let pos = 0;
  for (let i = 0; i < input.length; i += 4) {
    const ca = input.charCodeAt(i);
    const cb = input.charCodeAt(i + 1);
    const cc = input.charCodeAt(i + 2);
    const cd = input.charCodeAt(i + 3);
    const pad2 = cc === 61;
    const pad3 = cd === 61;
    const a = ca < 128 ? BASE64_DECODE[ca] : -1;
    const b = cb < 128 ? BASE64_DECODE[cb] : -1;
    const c = pad2 ? 0 : cc < 128 ? BASE64_DECODE[cc] : -1;
    const d = pad3 ? 0 : cd < 128 ? BASE64_DECODE[cd] : -1;
    if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 !== input.length))
      throw new BridgeError('PROTOCOL_ERROR', 'Invalid Base64 payload');
    const triple = (a << 18) | (b << 12) | (c << 6) | d;
    out[pos++] = (triple >> 16) & 0xff;
    if (!pad2) out[pos++] = (triple >> 8) & 0xff;
    if (!pad3) out[pos++] = triple & 0xff;
  }
  return out;
}

export function objectTag(value: unknown) {
  return Object.prototype.toString.call(value);
}

export function binaryDescriptor(value: unknown) {
  const tag = objectTag(value);
  if (tag === '[object ArrayBuffer]')
    return { view: 'ArrayBuffer', bytes: new Uint8Array(value as ArrayBuffer) };
  if (ArrayBuffer.isView(value)) {
    const view = tag === '[object DataView]' ? 'DataView' : tag.slice(8, -1);
    if (view) return { view, bytes: new Uint8Array(value.buffer, value.byteOffset, value.byteLength) };
  }
  return null;
}
