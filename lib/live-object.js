import { BridgeError } from './errors.js';
import { BINARY_CHUNK_BYTES, encodeBase64, decodeBase64, binaryDescriptor } from './binary.js';
import { normalizeTypeSelector } from './selectors.js';

function propertyName(name) {
  if (typeof name === 'string') return name;
  if (Number.isInteger(name) && name >= 0 && name < 0xffffffff) return String(name);
  throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a property name or array index');
}

const superProxyHandler = {
  get(handle, name, receiver) {
    if (typeof name !== 'string' || name === 'then' || name === 'toJSON')
      return Reflect.get(handle, name, receiver);
    return (...args) => handle.$invokeSuper(name, args);
  }
};

export class LiveObject {
  constructor(bridge, id, kind = 'object', className = 'Object', scope = null) {
    this._bridge = bridge;
    this._id = id;
    this._kind = kind;
    this._className = className;
    this._scope = null;
    this._weak = null;
    this._handleState = null;
    this._released = false;
    this._superProxy = null;
    if (scope !== null && !scope._disposed) scope.trackHandle(this);
  }
  get $id() { return this._id; }
  get $kind() { return this._kind; }
  get $className() { return this._className; }
  get $super() {
    if (this._superProxy === null) this._superProxy = new Proxy(this, superProxyHandler);
    return this._superProxy;
  }
  get [Symbol.toStringTag]() { return 'ArkTSLiveObject'; }
  toString() {
    return `[ArkTS ${this._className}#${this._id}]`;
  }
  _activeScope() {
    return this._scope !== null && !this._scope._disposed ? this._scope : this._bridge._ambientScope();
  }
  _markReleasedLocally() {
    if (this._released) return;
    this._released = true;
    if (this._handleState !== null) this._handleState.released = true;
    if (this._scope !== null) this._scope.untrackHandle(this);
    if (this._weak !== null) {
      try { Script.unbindWeak(this._weak); } catch (_) {}
      this._weak = null;
    }
  }
  $retain() {
    if (this._scope !== null) this._scope.untrackHandle(this);
    return this;
  }
  $inspect(options = {}) {
    if (options === null || typeof options !== 'object' || Array.isArray(options))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected an inspect options object');
    const request = { operation: 'heap.object.inspect', object: this._id };
    for (const key of Object.keys(options)) {
      if (!['ownOnly', 'offset', 'limit', 'maxStringBytes', 'maxDepth'].includes(key))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown inspect option: ' + key);
    }
    if (options.ownOnly !== undefined) {
      if (typeof options.ownOnly !== 'boolean') throw new BridgeError('ARGUMENT_MISMATCH', 'ownOnly must be a boolean');
      request.ownOnly = options.ownOnly;
    }
    for (const key of ['offset', 'limit', 'maxStringBytes', 'maxDepth']) {
      if (options[key] !== undefined) {
        if (!Number.isInteger(options[key]) || options[key] < 0)
          throw new BridgeError('ARGUMENT_MISMATCH', key + ' must be a non-negative integer');
        request[key] = options[key];
      }
    }
    return this._bridge._request(request);
  }
  $dump(options = {}) {
    if (options === null || typeof options !== 'object' || Array.isArray(options))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a dump options object');
    const request = { operation: 'heap.object.dump', object: this._id };
    for (const key of Object.keys(options)) {
      if (!['depth', 'maxKeys', 'maxItems', 'maxStringBytes'].includes(key))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown dump option: ' + key);
      if (options[key] !== undefined) {
        if (!Number.isInteger(options[key]) || options[key] < 0)
          throw new BridgeError('ARGUMENT_MISMATCH', key + ' must be a non-negative integer');
        request[key] = options[key];
      }
    }
    return this._bridge._request(request);
  }
  $discoverMethods() {
    return this._bridge._request({ operation: 'heap.object.discover', object: this._id });
  }
  async $invoke(method, args = [], options = {}) {
    if (typeof method !== 'string' || options === null || typeof options !== 'object' ||
        (options.await !== undefined && typeof options.await !== 'boolean'))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a method name and an optional boolean await setting');
    return this._bridge._call('heap.object.invoke', args, {
      method, object: this._id, awaitResult: options.await
    }, this._activeScope());
  }
  async $invokeSuper(method, args = [], options = {}) {
    if (typeof method !== 'string' || options === null || typeof options !== 'object' ||
        (options.await !== undefined && typeof options.await !== 'boolean') ||
        (options.depth !== undefined && (!Number.isInteger(options.depth) || options.depth < 1 || options.depth > 32)))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a superclass method name and valid options');
    const fields = { method, object: this._id, awaitResult: options.await };
    if (options.depth !== undefined) fields.depth = options.depth;
    return this._bridge._call('heap.object.invokeSuper', args, fields, this._activeScope());
  }
  async $get(name) {
    return this._bridge._valueRequest({
      operation: 'heap.object.get', object: this._id, property: propertyName(name)
    }, this._activeScope());
  }
  async $set(name, value) {
    return this._bridge._request({
      operation: 'heap.object.set', object: this._id, property: propertyName(name),
      value: this._bridge._encode(value)
    });
  }
  async $has(name, options = {}) {
    if (options === null || typeof options !== 'object' ||
        (options.ownOnly !== undefined && typeof options.ownOnly !== 'boolean'))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected optional { ownOnly?: boolean }');
    const request = { operation: 'heap.object.has', object: this._id, property: propertyName(name) };
    if (options.ownOnly !== undefined) request.ownOnly = options.ownOnly;
    return this._bridge._request(request);
  }
  async $delete(name) {
    return this._bridge._request({
      operation: 'heap.object.delete', object: this._id, property: propertyName(name)
    });
  }
  async $keys(options = {}) {
    if (options === null || typeof options !== 'object' ||
        (options.enumerableOnly !== undefined && typeof options.enumerableOnly !== 'boolean'))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected optional { enumerableOnly?: boolean }');
    const request = { operation: 'heap.object.keys', object: this._id };
    if (options.enumerableOnly !== undefined) request.enumerableOnly = options.enumerableOnly;
    return this._bridge._request(request);
  }
  async $sameObject(other) {
    return this._bridge._request({
      operation: 'heap.object.same', object: this._id, other: this._bridge._objectId(other)
    });
  }
  $equals(other) { return this.$sameObject(other); }
  async $instanceOf(target) {
    if (target instanceof LiveObject) {
      return this._bridge._request({
        operation: 'heap.object.instanceOf', object: this._id, other: this._bridge._objectId(target)
      });
    }
    return this._bridge._request({
      operation: 'heap.object.instanceOf', object: this._id, selector: normalizeTypeSelector(target)
    });
  }
  $toString() {
    return this._bridge._request({ operation: 'heap.object.toString', object: this._id });
  }
  async $bytes(offset = 0, length) {
    if (!Number.isInteger(offset) || offset < 0 || offset > 0xffffffff)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid byte offset');
    if (length !== undefined && (!Number.isInteger(length) || length < 0 || length > 0xffffffff))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid byte length');
    const firstRequest = { operation: 'heap.object.bytes', object: this._id, offset };
    if (length !== undefined) firstRequest.length = Math.min(length, BINARY_CHUNK_BYTES);
    const first = await this._bridge._request(firstRequest);
    const total = length === undefined ? Math.max(0, first.byteLength - offset) : Math.min(length, Math.max(0, first.byteLength - offset));
    const firstBytes = decodeBase64(first.base64);
    if (firstBytes.length >= total) return firstBytes.subarray(0, total);
    const result = new Uint8Array(total);
    result.set(firstBytes, 0);
    let cursor = firstBytes.length;
    while (cursor < total) {
      const chunkLen = Math.min(BINARY_CHUNK_BYTES, total - cursor);
      const chunk = await this._bridge._request({
        operation: 'heap.object.bytes', object: this._id, offset: offset + cursor, length: chunkLen
      });
      const decoded = decodeBase64(chunk.base64);
      if (decoded.length === 0) break;
      result.set(decoded, cursor);
      cursor += decoded.length;
    }
    return result;
  }
  async $writeBytes(data, offset = 0) {
    if (!Number.isInteger(offset) || offset < 0 || offset > 0xffffffff)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid byte offset');
    const desc = binaryDescriptor(data);
    if (desc === null) throw new BridgeError('ARGUMENT_MISMATCH', 'Expected an ArrayBuffer, TypedArray, or DataView');
    const bytes = desc.bytes;
    let written = 0;
    if (bytes.length === 0) {
      return this._bridge._request({
        operation: 'heap.object.writeBytes', object: this._id, offset, base64: ''
      });
    }
    while (written < bytes.length) {
      const slice = bytes.subarray(written, Math.min(bytes.length, written + BINARY_CHUNK_BYTES));
      written += await this._bridge._request({
        operation: 'heap.object.writeBytes', object: this._id, offset: offset + written, base64: encodeBase64(slice)
      });
    }
    return written;
  }
  async $release() {
    this._markReleasedLocally();
    return this._bridge._request({ operation: 'heap.object.release', object: this._id });
  }
}
if (typeof Symbol.asyncDispose === 'symbol') {
  LiveObject.prototype[Symbol.asyncDispose] = function () { return this.$release(); };
}

class LiveArray extends LiveObject {
  async $items(offset = 0, limit = 1024) {
    if (!Number.isInteger(offset) || offset < 0 || offset > 0xffffffff ||
        !Number.isInteger(limit) || limit < 0 || limit > 4096)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid array slice');
    const items = await this._bridge._request({ operation: 'heap.object.items', object: this._id, offset, limit });
    if (!Array.isArray(items)) throw new BridgeError('PROTOCOL_ERROR', 'Expected array items');
    const scope = this._activeScope();
    return items.map(value => this._bridge._decode(value, scope));
  }
}

class LiveFunction extends LiveObject {
  $call(...args) {
    return this._bridge._call('heap.object.call', args, { object: this._id }, this._activeScope());
  }
  $apply(thisArg, args = [], options = {}) {
    if (options === null || typeof options !== 'object' ||
        (options.await !== undefined && typeof options.await !== 'boolean'))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected optional { await?: boolean }');
    const fields = { object: this._id, awaitResult: options.await };
    if (thisArg !== undefined) fields.thisArg = this._bridge._encode(thisArg);
    return this._bridge._call('heap.object.call', args, fields, this._activeScope());
  }
  $new(...args) {
    return this._bridge._call('heap.object.construct', args, { object: this._id }, this._activeScope());
  }
  $create(...args) {
    return this.$new(...args);
  }
}

class LivePromise extends LiveObject {
  $wait() {
    return this._bridge._valueRequest({ operation: 'heap.object.wait', object: this._id }, this._activeScope());
  }
}

class LiveBytes extends LiveObject {
  constructor(bridge, id, className, byteLength, scope) {
    super(bridge, id, 'bytes', className, scope);
    this._byteLength = byteLength;
  }
  get $byteLength() { return this._byteLength; }
  toString() {
    return `[ArkTS ${this._className}(${this._byteLength})#${this._id}]`;
  }
}

const liveTargets = new WeakMap();

export function unwrapLive(value) {
  if (value !== null && typeof value === 'object') {
    const target = liveTargets.get(value);
    if (target !== undefined) return target;
  }
  return value instanceof LiveObject ? value : null;
}

const liveObjectHandler = {
  get(handle, name, receiver) {
    // Promise adoption, JSON serialization, and Symbol probes stay local.
    if (typeof name !== 'string' || name === 'then' || name === 'toJSON') {
      const prop = Reflect.get(handle, name, handle);
      return typeof prop === 'function' ? prop.bind(handle) : prop;
    }
    if (name === '$retain') {
      return () => {
        handle.$retain();
        return receiver;
      };
    }
    if (name === 'toString' || (name.startsWith('$') && Reflect.has(handle, name))) {
      const prop = Reflect.get(handle, name, handle);
      return typeof prop === 'function' ? prop.bind(handle) : prop;
    }
    return (...args) => handle.$invoke(name, args);
  }
};

export function liveObject(bridge, id, kind = 'object', className, byteLength, scope = null) {
  const defaultClass = kind === 'array' ? 'Array'
    : kind === 'function' ? 'Function'
    : kind === 'promise' ? 'Promise'
    : kind === 'bytes' ? 'Uint8Array'
    : 'Object';
  const resolvedClass = typeof className === 'string' && className.length > 0 ? className : defaultClass;
  let instance;
  if (kind === 'array') instance = new LiveArray(bridge, id, kind, resolvedClass, scope);
  else if (kind === 'function') instance = new LiveFunction(bridge, id, kind, resolvedClass, scope);
  else if (kind === 'promise') instance = new LivePromise(bridge, id, kind, resolvedClass, scope);
  else if (kind === 'bytes') instance = new LiveBytes(bridge, id, resolvedClass, byteLength ?? 0, scope);
  else instance = new LiveObject(bridge, id, 'object', resolvedClass, scope);
  const proxy = new Proxy(instance, liveObjectHandler);
  liveTargets.set(proxy, instance);
  const stateRef = bridge._state;
  const handleState = { released: false };
  instance._handleState = handleState;
  const releaseObj = bridge._abi.releaseObject;
  const session = bridge._session;
  if (releaseObj !== null) {
    instance._weak = Script.bindWeak(proxy, () => {
      if (!stateRef.closed && !handleState.released) {
        handleState.released = true;
        releaseObj(session, id);
      }
    });
  }
  return proxy;
}
