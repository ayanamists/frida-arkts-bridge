/* A separate bridge layer: QuickJS -> precompiled C ABI -> ArkTS's NAPI thread. */
(function () {
  'use strict';

  const VERSION = '0.4.0';
  const MAX_RESPONSE_BYTES = 4 * 1024 * 1024 + 1;
  const BINARY_CHUNK_BYTES = 1024 * 1024;
  const BASE64_ALPHABET = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  const BASE64_DECODE = new Int16Array(128).fill(-1);
  for (let i = 0; i < BASE64_ALPHABET.length; i++) BASE64_DECODE[BASE64_ALPHABET.charCodeAt(i)] = i;

  class BridgeError extends Error {
    constructor(code, message, detail) {
      super(message);
      this.name = 'ArkTSBridgeError';
      this.code = code;
      if (detail && typeof detail === 'object') {
        if (detail.arktsName !== undefined) this.arktsName = detail.arktsName;
        if (detail.arktsCode !== undefined) this.arktsCode = detail.arktsCode;
        if (detail.arktsStack !== undefined) this.arktsStack = detail.arktsStack;
      }
    }
  }

  function encodeBase64(bytes) {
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

  function decodeBase64(input) {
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
      const c = pad2 ? 0 : (cc < 128 ? BASE64_DECODE[cc] : -1);
      const d = pad3 ? 0 : (cd < 128 ? BASE64_DECODE[cd] : -1);
      if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 !== input.length))
        throw new BridgeError('PROTOCOL_ERROR', 'Invalid Base64 payload');
      const triple = (a << 18) | (b << 12) | (c << 6) | d;
      out[pos++] = (triple >> 16) & 0xff;
      if (!pad2) out[pos++] = (triple >> 8) & 0xff;
      if (!pad3) out[pos++] = triple & 0xff;
    }
    return out;
  }

  function objectTag(value) {
    return Object.prototype.toString.call(value);
  }

  function binaryDescriptor(value) {
    const tag = objectTag(value);
    if (tag === '[object ArrayBuffer]')
      return { view: 'ArrayBuffer', bytes: new Uint8Array(value) };
    if (ArrayBuffer.isView(value)) {
      const view = tag === '[object DataView]' ? 'DataView' : tag.slice(8, -1);
      if (view) return { view, bytes: new Uint8Array(value.buffer, value.byteOffset, value.byteLength) };
    }
    return null;
  }

  function normalizeTypeSelector(selector) {
    if (typeof selector === 'string') selector = { name: selector };
    if (selector === null || typeof selector !== 'object' || Array.isArray(selector))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a class name or a { name, module?, file?, recordName? } selector');

    for (const key of Object.keys(selector)) {
      if (key !== 'name' && key !== 'module' && key !== 'file' && key !== 'recordName' && key !== 'source')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown type selector field: ' + key);
    }

    const { name, module, file, recordName, source } = selector;
    if (typeof name !== 'string' || name.trim().length === 0)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector name must be a non-empty string');
    if (module !== undefined && (typeof module !== 'string' || module.trim().length === 0))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector module must be a non-empty string');
    if (file !== undefined && (typeof file !== 'string' || file.trim().length === 0))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector file must be a non-empty string');
    if (recordName !== undefined && (typeof recordName !== 'string' || recordName.trim().length === 0))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector recordName must be a non-empty string');
    if (source !== undefined && typeof source !== 'string')
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector source must be a string');
    const out = { name };
    if (module !== undefined) out.module = module;
    if (file !== undefined) out.file = file;
    if (recordName !== undefined) out.recordName = recordName;
    return out;
  }

  function normalizeModuleSelector(selector) {
    if (typeof selector === 'string') {
      if (selector.trim().length === 0)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Module selector must be a non-empty string');
      return { query: selector };
    }
    if (selector === null || typeof selector !== 'object' || Array.isArray(selector))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a module name/path or { recordName?, module?, file?, query? } selector');
    for (const key of Object.keys(selector)) {
      if (key !== 'query' && key !== 'recordName' && key !== 'module' && key !== 'file')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown module selector field: ' + key);
    }
    const out = {};
    for (const key of ['query', 'recordName', 'module', 'file']) {
      if (selector[key] !== undefined) {
        if (typeof selector[key] !== 'string' || selector[key].trim().length === 0)
          throw new BridgeError('ARGUMENT_MISMATCH', 'Module selector ' + key + ' must be a non-empty string');
        out[key] = selector[key];
      }
    }
    if (Object.keys(out).length === 0)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Module selector must specify query, recordName, module, or file');
    return out;
  }

  function createClassesProxy(useFn) {
    return new Proxy(Object.create(null), {
      get(_, name) {
        if (typeof name !== 'string' || name === 'then' || name === 'toJSON' || name === 'inspect')
          return undefined;
        return useFn(name);
      }
    });
  }

  function normalizeChooseOptions(options) {
    if (options === undefined) return {};
    if (options === null || typeof options !== 'object' || Array.isArray(options))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a choose options/callbacks object');
    for (const key of Object.keys(options)) {
      if (!['subclasses', 'limit', 'onMatch', 'onComplete'].includes(key))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown choose option: ' + key);
    }
    if (options.subclasses !== undefined && typeof options.subclasses !== 'boolean')
      throw new BridgeError('ARGUMENT_MISMATCH', 'choose subclasses option must be a boolean');
    if (options.limit !== undefined && (!Number.isInteger(options.limit) || options.limit < 1 || options.limit > 16384))
      throw new BridgeError('ARGUMENT_MISMATCH', 'choose limit must be an integer between 1 and 16384');
    if (options.onMatch !== undefined && typeof options.onMatch !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'choose onMatch must be a function');
    if (options.onComplete !== undefined && typeof options.onComplete !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'choose onComplete must be a function');
    if (options.onComplete !== undefined && options.onMatch === undefined)
      throw new BridgeError('ARGUMENT_MISMATCH', 'choose onComplete requires onMatch');
    return options;
  }

  function matchPattern(value, pattern) {
    if (pattern === undefined) return true;
    if (typeof value !== 'string') return false;
    if (pattern instanceof RegExp || objectTag(pattern) === '[object RegExp]') return pattern.test(value);
    if (typeof pattern !== 'string')
      throw new BridgeError('ARGUMENT_MISMATCH', 'Filter pattern must be a string or RegExp');
    if (!pattern.includes('*') && !pattern.includes('?')) return value === pattern;
    const escaped = pattern.replace(/[.+^${}()|[\]\\]/g, '\\$&').replace(/\*/g, '.*').replace(/\?/g, '.');
    return new RegExp('^' + escaped + '$').test(value);
  }

  function parseEnumerateClassesArg(filterOrCallbacks) {
    if (filterOrCallbacks === undefined) return {};
    if (typeof filterOrCallbacks === 'string' || objectTag(filterOrCallbacks) === '[object RegExp]') {
      return { filter: { name: filterOrCallbacks } };
    }
    if (filterOrCallbacks === null || typeof filterOrCallbacks !== 'object' || Array.isArray(filterOrCallbacks))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a pattern, filter object, or callbacks object');
    for (const key of Object.keys(filterOrCallbacks)) {
      if (!['name', 'module', 'file', 'recordName', 'source', 'onMatch', 'onComplete'].includes(key))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown enumerateClasses option: ' + key);
    }
    const { onMatch, onComplete, source } = filterOrCallbacks;
    if (onMatch !== undefined && typeof onMatch !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onMatch must be a function');
    if (onComplete !== undefined && typeof onComplete !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onComplete must be a function');
    if (onComplete !== undefined && onMatch === undefined)
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onComplete requires onMatch');
    if (source !== undefined && !['all', 'runtime', 'registered'].includes(source))
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses source must be "all", "runtime", or "registered"');
    return {
      source,
      onMatch,
      onComplete,
      filter: {
        name: filterOrCallbacks.name,
        module: filterOrCallbacks.module,
        file: filterOrCallbacks.file,
        recordName: filterOrCallbacks.recordName
      }
    };
  }

  function parseEnumerateModulesArg(filterOrCallbacks) {
    if (filterOrCallbacks === undefined) return {};
    if (typeof filterOrCallbacks === 'string' || objectTag(filterOrCallbacks) === '[object RegExp]') {
      return { queryPattern: filterOrCallbacks };
    }
    if (filterOrCallbacks === null || typeof filterOrCallbacks !== 'object' || Array.isArray(filterOrCallbacks))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a pattern, filter object, or callbacks object');
    for (const key of Object.keys(filterOrCallbacks)) {
      if (!['recordName', 'module', 'file', 'onMatch', 'onComplete'].includes(key))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown enumerateModules option: ' + key);
    }
    const { onMatch, onComplete } = filterOrCallbacks;
    if (onMatch !== undefined && typeof onMatch !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateModules onMatch must be a function');
    if (onComplete !== undefined && typeof onComplete !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateModules onComplete must be a function');
    if (onComplete !== undefined && onMatch === undefined)
      throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateModules onComplete requires onMatch');
    return {
      onMatch,
      onComplete,
      filter: {
        recordName: filterOrCallbacks.recordName,
        module: filterOrCallbacks.module,
        file: filterOrCallbacks.file
      }
    };
  }

  function propertyName(name) {
    if (typeof name === 'string') return name;
    if (Number.isInteger(name) && name >= 0 && name < 0xffffffff) return String(name);
    throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a property name or array index');
  }

  function findExport(module, name) {
    if (typeof module.findExportByName === 'function') return module.findExportByName(name);
    try {
      const address = module.getExportByName(name);
      return address || null;
    } catch (_) {
      return null;
    }
  }

  class HandleScope {
    constructor(bridge) {
      this._bridge = bridge;
      this._handles = new Set();
      this._callbacks = new Set();
      this._disposed = false;
    }
    trackHandle(handle) {
      if (!this._disposed && !handle._released) {
        this._handles.add(handle);
        handle._scope = this;
      }
    }
    untrackHandle(handle) {
      this._handles.delete(handle);
      if (handle._scope === this) handle._scope = null;
    }
    trackCallback(cb) {
      if (!this._disposed && !cb._released) {
        this._callbacks.add(cb);
        cb._scope = this;
      }
    }
    untrackCallback(cb) {
      this._callbacks.delete(cb);
      if (cb._scope === this) cb._scope = null;
    }
    async dispose() {
      if (this._disposed) return;
      this._disposed = true;
      const callbacks = Array.from(this._callbacks);
      this._callbacks.clear();
      const ids = [];
      for (const handle of this._handles) {
        handle._scope = null;
        if (!handle._released) {
          handle._markReleasedLocally();
          ids.push(handle._id);
        }
      }
      this._handles.clear();
      for (const cb of callbacks) {
        cb._scope = null;
        if (!cb._released && !this._bridge._closed) {
          try { await cb.release(); } catch (_) { /* session or callback already closed */ }
        }
      }
      if (ids.length > 0 && !this._bridge._closed) {
        try {
          await this._bridge._releaseMany(ids);
        } catch (_) {
          // Session may have closed concurrently.
        }
      }
    }
  }

  const superProxyHandler = {
    get(handle, name, receiver) {
      if (typeof name !== 'string' || name === 'then' || name === 'toJSON')
        return Reflect.get(handle, name, receiver);
      return (...args) => handle.$invokeSuper(name, args);
    }
  };

  class LiveObject {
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

  class ScriptCallback {
    constructor(bridge, id, scope = null) {
      this._bridge = bridge;
      this._id = id;
      this._scope = null;
      this._released = false;
      if (scope !== null && !scope._disposed) scope.trackCallback(this);
    }
    $retain() {
      if (this._scope !== null) this._scope.untrackCallback(this);
      return this;
    }
    release() {
      this._released = true;
      if (this._scope !== null) this._scope.untrackCallback(this);
      return this._bridge._releaseCallback(this._id);
    }
    $release() { return this.release(); }
  }

  const liveTargets = new WeakMap();

  function unwrapLive(value) {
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

  function liveObject(bridge, id, kind = 'object', className, byteLength, scope = null) {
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

  class HeapSnapshot {
    constructor(metadata, data) {
      const fail = message => { throw new BridgeError('SNAPSHOT_FORMAT', message); };
      const header = data && data.snapshot;
      const meta = header && header.meta;
      if (!meta || !Array.isArray(data.nodes) || !Array.isArray(data.edges) || !Array.isArray(data.strings) ||
          !Array.isArray(meta.node_fields) || !Array.isArray(meta.edge_fields) ||
          !Array.isArray(meta.node_types) || !Array.isArray(meta.edge_types) ||
          !Array.isArray(meta.node_types[0]) || !Array.isArray(meta.edge_types[0])) fail('Missing heap snapshot schema');
      this.metadata = metadata;
      this._nodes = data.nodes;
      this._edges = data.edges;
      this._strings = data.strings;
      this._nodeTypes = meta.node_types[0];
      this._edgeTypes = meta.edge_types[0];
      this._nw = meta.node_fields.length;
      this._ew = meta.edge_fields.length;
      if (this._nw < 5 || this._nw > 32 || this._ew < 3 || this._ew > 16) fail('Unsupported snapshot field widths');
      if (new Set(meta.node_fields).size !== this._nw || new Set(meta.edge_fields).size !== this._ew ||
          !this._nodeTypes.every(t => typeof t === 'string') || !this._edgeTypes.every(t => typeof t === 'string'))
        fail('Invalid snapshot field or type table');
      this._nf = {};
      this._ef = {};
      for (const field of ['type', 'name', 'id', 'self_size', 'edge_count']) {
        const i = meta.node_fields.indexOf(field); if (i < 0) fail('Missing node field ' + field); this._nf[field] = i;
      }
      for (const field of ['type', 'name_or_index', 'to_node']) {
        const i = meta.edge_fields.indexOf(field); if (i < 0) fail('Missing edge field ' + field); this._ef[field] = i;
      }
      this.nodeCount = this._nodes.length / this._nw;
      this.edgeCount = this._edges.length / this._ew;
      if (!Number.isInteger(this.nodeCount) || !Number.isInteger(this.edgeCount) ||
          this.nodeCount > 1000000 || this.edgeCount > 4000000 ||
          header.node_count !== this.nodeCount || header.edge_count !== this.edgeCount) fail('Inconsistent or excessive heap counts');
      if (!this._strings.every(value => typeof value === 'string')) fail('Invalid string table');
      const valid = (value, limit) => Number.isSafeInteger(value) && value >= 0 && value < limit;
      this._edgeOffsets = new Uint32Array(this.nodeCount + 1);
      let edgeOffset = 0;
      for (let index = 0; index < this.nodeCount; index++) {
        const offset = index * this._nw;
        const count = this._nodes[offset + this._nf.edge_count];
        if (!valid(this._nodes[offset + this._nf.type], this._nodeTypes.length) ||
            !valid(this._nodes[offset + this._nf.name], this._strings.length) ||
            !Number.isSafeInteger(this._nodes[offset + this._nf.id]) || this._nodes[offset + this._nf.id] < 0 ||
            !Number.isSafeInteger(this._nodes[offset + this._nf.self_size]) || this._nodes[offset + this._nf.self_size] < 0 ||
            !Number.isSafeInteger(count) || count < 0 || edgeOffset + count * this._ew > this._edges.length)
          fail('Invalid heap node or edge count');
        this._edgeOffsets[index] = edgeOffset;
        edgeOffset += count * this._ew;
      }
      this._edgeOffsets[this.nodeCount] = edgeOffset;
      if (edgeOffset !== this._edges.length) fail('Heap edge totals do not match');
      for (let offset = 0; offset < this._edges.length; offset += this._ew) {
        const type = this._edges[offset + this._ef.type];
        const name = this._edges[offset + this._ef.name_or_index];
        const target = this._edges[offset + this._ef.to_node];
        if (!valid(type, this._edgeTypes.length) || !valid(target, this._nodes.length) || target % this._nw !== 0)
          fail('Invalid or misaligned heap edge');
        const kind = this._edgeTypes[type];
        if (kind === 'element' || kind === 'hidden') {
          if (!Number.isSafeInteger(name) || name < 0) fail('Invalid indexed edge');
        } else if (!valid(name, this._strings.length)) fail('Invalid edge name');
      }
    }
    _node(index) {
      const offset = index * this._nw;
      return { snapshot: this.metadata.id, index, id: this._nodes[offset + this._nf.id],
        type: this._nodeTypes[this._nodes[offset + this._nf.type]],
        name: this._strings[this._nodes[offset + this._nf.name]],
        selfSize: this._nodes[offset + this._nf.self_size],
        edgeCount: this._nodes[offset + this._nf.edge_count], liveObjectHandle: false };
    }
    _className(name) {
      const hash = name.lastIndexOf('#');
      const short = hash < 0 ? name : name.slice(hash + 1);
      return short.replace(/\(line:.*$/, '').replace(/\[[^\]]*\]$/, '');
    }
    properties(node, limit = 128) {
      if (!node || node.snapshot !== this.metadata.id || !Number.isInteger(node.index) || node.index < 0 ||
          node.index >= this.nodeCount || this._node(node.index).id !== node.id)
        throw new BridgeError('SNAPSHOT_NODE_INVALID', 'Node does not belong to this snapshot');
      if (!Number.isInteger(limit) || limit < 0 || limit > 1024)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Property limit must be between 0 and 1024');
      const result = [];
      for (let offset = this._edgeOffsets[node.index]; offset < this._edgeOffsets[node.index + 1] && result.length < limit; offset += this._ew) {
        const type = this._edgeTypes[this._edges[offset + this._ef.type]];
        const name = this._edges[offset + this._ef.name_or_index];
        result.push({ name: type === 'element' || type === 'hidden' ? name : this._strings[name],
          edgeType: type, target: this._node(this._edges[offset + this._ef.to_node] / this._nw) });
      }
      return result;
    }
    findObjects(options = {}) {
      const limit = options.limit === undefined ? 100 : options.limit;
      if (!Number.isInteger(limit) || limit < 1 || limit > 1000)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Object limit must be between 1 and 1000');
      for (const key of ['className', 'name', 'ownProperty'])
        if (options[key] !== undefined && typeof options[key] !== 'string')
          throw new BridgeError('ARGUMENT_MISMATCH', key + ' must be a string');
      const result = [];
      for (let index = 0; index < this.nodeCount && result.length < limit; index++) {
        const offset = index * this._nw;
        if (this._nodeTypes[this._nodes[offset + this._nf.type]] !== 'object') continue;
        const name = this._strings[this._nodes[offset + this._nf.name]];
        if (options.name !== undefined && name !== options.name) continue;
        if (options.className !== undefined && this._className(name) !== options.className) continue;
        const node = this._node(index);
        if (options.ownProperty !== undefined) {
          let found = false;
          for (let e = this._edgeOffsets[index]; e < this._edgeOffsets[index + 1]; e += this._ew)
            if (this._edgeTypes[this._edges[e + this._ef.type]] === 'property' &&
                this._strings[this._edges[e + this._ef.name_or_index]] === options.ownProperty) { found = true; break; }
          if (!found) continue;
        }
        result.push(node);
      }
      return result;
    }
    findFunctions(options = {}) {
      const limit = options.limit === undefined ? 100 : options.limit;
      if (!Number.isInteger(limit) || limit < 1 || limit > 1000 ||
          (options.nameIncludes !== undefined && typeof options.nameIncludes !== 'string'))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid function query or limit');
      const result = [];
      for (let index = 0; index < this.nodeCount && result.length < limit; index++) {
        const offset = index * this._nw;
        if (this._nodeTypes[this._nodes[offset + this._nf.type]] !== 'closure') continue;
        const name = this._strings[this._nodes[offset + this._nf.name]];
        if (options.nameIncludes !== undefined && !name.includes(options.nameIncludes)) continue;
        result.push(this._node(index));
      }
      return result;
    }
  }

  class ScopedFacade {
    constructor(bridge, scope) {
      this._bridge = bridge;
      this._scope = scope;
      this.classes = createClassesProxy(name => this._bridge._use(name, this._scope));
    }
    get lastExecution() { return this._bridge.lastExecution; }
    capabilities() { return this._bridge.capabilities(); }
    enumerateMethods() { return this._bridge.enumerateMethods(); }
    enumerateRoots() { return this._bridge.enumerateRoots(); }
    discoverMethods(root) { return this._bridge.discoverMethods(root); }
    invokeDiscovered(method, args = []) { return this._bridge._invokeDiscovered(method, args, this._scope); }
    releaseDiscovered(method) { return this._bridge.releaseDiscovered(method); }
    invoke(method, args = []) { return this._bridge.invoke(method, args); }
    captureHeapSnapshot() { return this._bridge.captureHeapSnapshot(); }
    readHeapChunk(snapshot, offset) { return this._bridge.readHeapChunk(snapshot, offset); }
    releaseHeapSnapshot(snapshot) { return this._bridge.releaseHeapSnapshot(snapshot); }
    loadHeapSnapshot(metadata) { return this._bridge.loadHeapSnapshot(metadata); }
    takeHeapSnapshot() { return this._bridge.takeHeapSnapshot(); }
    enumerateClasses(filter) { return this._bridge.enumerateClasses(filter); }
    enumerateTypes(filter) { return this._bridge.enumerateTypes(filter); }
    enumerateModules(filter) { return this._bridge.enumerateModules(filter); }
    module(selector) { return this._bridge._module(selector, this._scope); }
    use(selector) { return this._bridge._use(selector, this._scope); }
    choose(selector, options) { return this._bridge._choose(selector, options, this._scope); }
    global() { return this._bridge._global(this._scope); }
    callback(handler) { return this._bridge._callback(handler, this._scope); }
    retain(object) { return this._bridge.retain(object); }
    perform(fn) { return this._bridge.perform(fn); }
  }

  class Connection {
    constructor(options = {}) {
      if (Process.codeSigningPolicy !== 'required')
        throw new BridgeError('POLICY_MISMATCH', 'This bridge requires code_signing=required');
      const module = Process.getModuleByName(options.module || 'libarktsbridge.so');
      const bind = (name, result, args) => new NativeFunction(module.getExportByName('frida_arkts_bridge_' + name), result, args);
      const bindOptional = (name, result, args) => {
        const address = findExport(module, 'frida_arkts_bridge_' + name);
        return address !== null ? new NativeFunction(address, result, args) : null;
      };
      this._abi = {
        open: bind('open', 'uint32', []),
        submit: bind('submit', 'uint32', ['uint32', 'pointer']),
        read: bind('read', 'int32', ['uint32', 'uint32', 'pointer', 'uint32']),
        release: bind('release', 'uint32', ['uint32', 'uint32']),
        close: bind('close', 'uint32', ['uint32']),
        pendingCallbacks: bindOptional('pending_callbacks', 'uint32', ['uint32']),
        releaseObject: bindOptional('release_object', 'uint32', ['uint32', 'uint32'])
      };
      this._session = this._abi.open();
      if (this._session === 0)
        throw new BridgeError('BRIDGE_UNAVAILABLE', 'Initialize ArkTS bridge before loading Gadget; session limit is 64');
      this._closed = false;
      this._state = { closed: false };
      this._pending = new Map();
      this._pollTimer = null;
      this._pollDelay = 1;
      this._callbacks = new Map();
      this._nextCallback = 1;
      this._callbackTimer = null;
      this._pollingCallbacks = false;
      this._timeout = options.timeout || 5000;
      this._activePerformCount = 0;
      this._currentAmbientScope = null;
      this._token = {};
      const close = this._abi.close, session = this._session, stateRef = this._state;
      this._weak = Script.bindWeak(this._token, () => {
        if (!stateRef.closed) {
          stateRef.closed = true;
          close(session);
        }
      });
      this.lastExecution = null;
      this.classes = createClassesProxy(name => this.use(name));
    }
    _ambientScope() {
      return this._activePerformCount === 1 && this._currentAmbientScope && !this._currentAmbientScope._disposed
        ? this._currentAmbientScope : null;
    }
    async perform(fn) {
      if (typeof fn !== 'function')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected an async or sync function for perform()');
      const scope = new HandleScope(this);
      const facade = new ScopedFacade(this, scope);
      this._activePerformCount++;
      this._currentAmbientScope = this._activePerformCount === 1 ? scope : null;
      try {
        return await fn(facade);
      } finally {
        this._activePerformCount--;
        if (this._activePerformCount === 0) this._currentAmbientScope = null;
        await scope.dispose();
      }
    }
    retain(object) {
      if (object instanceof ScriptCallback) {
        if (object._bridge !== this) throw new BridgeError('CALLBACK_CLOSED', 'Expected a callback from this session');
        return object.$retain();
      }
      this._objectId(object);
      return object.$retain();
    }
    capabilities() { return this._request({ operation: 'capabilities' }); }
    enumerateMethods() { return this._request({ operation: 'methods' }); }
    enumerateRoots() { return this._request({ operation: 'roots' }); }
    discoverMethods(root) { return this._request({ operation: 'discover', root }); }
    _invokeDiscovered(method, args = [], scope = null) {
      if (typeof method !== 'string') throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a discovered method ID');
      return this._call('invoke.discovered', args, { method }, scope ?? this._ambientScope());
    }
    invokeDiscovered(method, args = []) {
      return this._invokeDiscovered(method, args, this._ambientScope());
    }
    releaseDiscovered(method) { return this._request({ operation: 'discovery.release', method }); }
    captureHeapSnapshot() { return this._request({ operation: 'heap.capture' }); }
    readHeapChunk(snapshot, offset) { return this._request({ operation: 'heap.read', snapshot, offset }); }
    releaseHeapSnapshot(snapshot) { return this._request({ operation: 'heap.release', snapshot }); }
    async loadHeapSnapshot(metadata) {
      if (!metadata || !Number.isInteger(metadata.id) || metadata.id < 1 ||
          !Number.isInteger(metadata.byteSize) || metadata.byteSize < 1 || metadata.byteSize > 32 * 1024 * 1024)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid snapshot metadata');
      const parts = [];
      let offset = 0;
      try {
        while (offset < metadata.byteSize) {
          const chunk = await this.readHeapChunk(metadata.id, offset);
          if (chunk.nextOffset <= offset || chunk.nextOffset > metadata.byteSize)
            throw new BridgeError('PROTOCOL_ERROR', 'Heap snapshot stream did not advance correctly');
          parts.push(chunk.data);
          offset = chunk.nextOffset;
        }
        let data;
        try { data = JSON.parse(parts.join('')); }
        catch (_) { throw new BridgeError('SNAPSHOT_FORMAT', 'Runtime snapshot is not valid JSON'); }
        return new HeapSnapshot(metadata, data);
      } finally { await this.releaseHeapSnapshot(metadata.id); }
    }
    async takeHeapSnapshot() { return this.loadHeapSnapshot(await this.captureHeapSnapshot()); }
    async _choose(selector, options, scope) {
      const type = normalizeTypeSelector(selector);
      const opts = normalizeChooseOptions(options);
      const request = { operation: 'heap.choose', selector: type };
      if (opts.subclasses !== undefined) request.subclasses = opts.subclasses;
      if (opts.limit !== undefined) request.limit = opts.limit;
      const entries = await this._request(request);
      if (!Array.isArray(entries)) throw new BridgeError('PROTOCOL_ERROR', 'Expected live object handle entries');
      const effectiveScope = scope ?? this._ambientScope();
      const handles = entries.map(entry => {
        if (Number.isInteger(entry) && entry >= 1 && entry <= 0xffffffff)
          return liveObject(this, entry, 'object', type.name, undefined, effectiveScope);
        return this._decode(entry, effectiveScope);
      });
      if (opts.onMatch === undefined) return handles;
      let nextUnvisited = 0;
      try {
        for (let i = 0; i < handles.length; i++) {
          nextUnvisited = i + 1;
          const decision = await opts.onMatch(handles[i]);
          if (decision === 'stop') break;
        }
      } catch (error) {
        if (nextUnvisited < handles.length)
          await this._releaseHandlesQuietly(handles.slice(nextUnvisited));
        throw error;
      }
      if (nextUnvisited < handles.length) {
        await this._releaseHandlesQuietly(handles.slice(nextUnvisited));
      }
      if (opts.onComplete !== undefined) await opts.onComplete();
    }
    async _releaseHandlesQuietly(handles) {
      const ids = [];
      for (const h of handles) {
        const target = unwrapLive(h);
        if (target !== null && !target._released) {
          target._markReleasedLocally();
          ids.push(target._id);
        }
      }
      if (ids.length > 0 && !this._closed) {
        try { await this._releaseMany(ids); } catch (_) {}
      }
    }
    _releaseMany(ids) {
      return this._request({ operation: 'heap.object.releaseMany', objects: ids });
    }
    choose(selector, options) { return this._choose(selector, options, this._ambientScope()); }
    async enumerateClasses(filterOrCallbacks) {
      const { filter, source, onMatch, onComplete } = parseEnumerateClassesArg(filterOrCallbacks);
      const request = { operation: 'heap.types' };
      if (source !== undefined) request.source = source;
      const types = await this._request(request);
      const matched = filter === undefined ? types : types.filter(item =>
        matchPattern(item.name, filter.name) &&
        matchPattern(item.module, filter.module) &&
        matchPattern(item.file, filter.file) &&
        matchPattern(item.recordName, filter.recordName));
      if (onMatch === undefined) return matched;
      for (const item of matched) {
        if (await onMatch(item) === 'stop') break;
      }
      if (onComplete !== undefined) await onComplete();
    }
    enumerateTypes(filterOrCallbacks) { return this.enumerateClasses(filterOrCallbacks); }
    async enumerateModules(filterOrCallbacks) {
      const { queryPattern, filter, onMatch, onComplete } = parseEnumerateModulesArg(filterOrCallbacks);
      const modules = await this._request({ operation: 'vm.modules' });
      const matched = queryPattern !== undefined
        ? modules.filter(item => matchPattern(item.recordName, queryPattern) || matchPattern(item.file, queryPattern))
        : filter === undefined ? modules : modules.filter(item =>
            matchPattern(item.recordName, filter.recordName) &&
            matchPattern(item.module, filter.module) &&
            matchPattern(item.file, filter.file));
      if (onMatch === undefined) return matched;
      for (const item of matched) {
        if (await onMatch(item) === 'stop') break;
      }
      if (onComplete !== undefined) await onComplete();
    }
    _module(selector, scope) {
      return this._valueRequest({
        operation: 'vm.module.exports',
        selector: normalizeModuleSelector(selector)
      }, scope ?? this._ambientScope());
    }
    module(selector) { return this._module(selector, this._ambientScope()); }
    _use(selector, scope) {
      return this._valueRequest({
        operation: 'heap.type.use', selector: normalizeTypeSelector(selector)
      }, scope ?? this._ambientScope());
    }
    use(selector) { return this._use(selector, this._ambientScope()); }
    _global(scope) {
      return this._valueRequest({ operation: 'global.get' }, scope ?? this._ambientScope());
    }
    global() { return this._global(this._ambientScope()); }
    async _callback(handler, scope) {
      if (typeof handler !== 'function')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a Gadget callback function');
      if (this._nextCallback > 0xffffffff)
        throw new BridgeError('SIZE_LIMIT', 'Callback IDs exhausted');
      const id = this._nextCallback++;
      await this._request({ operation: 'callback.register', id });
      if (this._closed) throw new BridgeError('SESSION_CLOSED', 'Bridge session closed');
      this._callbacks.set(id, handler);
      if (this._callbackTimer === null) this._callbackTimer = setInterval(() => this._pollCallbacks(), 5);
      return new ScriptCallback(this, id, scope ?? this._ambientScope());
    }
    callback(handler) { return this._callback(handler, this._ambientScope()); }
    async _releaseCallback(id) {
      const released = await this._request({ operation: 'callback.release', id });
      this._callbacks.delete(id);
      if (this._callbacks.size === 0) this._stopCallbacks();
      return released;
    }
    _stopCallbacks() {
      if (this._callbackTimer !== null) clearInterval(this._callbackTimer);
      this._callbackTimer = null;
      this._callbacks.clear();
    }
    async _pollCallbacks() {
      if (this._pollingCallbacks || this._closed) return;
      if (this._abi.pendingCallbacks !== null && this._abi.pendingCallbacks(this._session) === 0) return;
      this._pollingCallbacks = true;
      try {
        while (!this._closed) {
          if (this._abi.pendingCallbacks !== null && this._abi.pendingCallbacks(this._session) === 0) break;
          const event = await this._request({ operation: 'callback.take' });
          if (event === null) break;
          this._runCallback(event);
        }
      } catch (_) {
        // Closing the session or failing to read a ticket is handled on the ArkTS side.
      } finally {
        this._pollingCallbacks = false;
      }
    }
    async _runCallback(event) {
      try {
        const handler = this._callbacks.get(event.callback);
        const args = event.arguments.map(value => this._decode(value, null));
        if (handler === undefined) {
          await this._releaseHandlesQuietly(args.filter(value => value instanceof LiveObject));
          throw new BridgeError('CALLBACK_CLOSED', 'Gadget callback was released');
        }
        const value = await handler(...args);
        await this._request({ operation: 'callback.resolve', id: event.id, value: this._encode(value) });
      } catch (error) {
        try {
          const message = typeof error?.message === 'string' ? error.message : String(error);
          await this._request({ operation: 'callback.reject', id: event.id, message: message.slice(0, 1024) });
        } catch (_) {
          // The ArkTS session may have cancelled this callback already.
        }
      }
    }
    invoke(method, args = []) {
      return this._invoke('invoke', method, args);
    }
    _invoke(operation, method, args, fields = {}) {
      if (typeof method !== 'string' || !Array.isArray(args))
        return Promise.reject(new BridgeError('ARGUMENT_MISMATCH', 'Expected a method identity and an argument array'));
      for (let i = 0; i < args.length; i++) {
        const value = args[i];
        if (value !== null && !(typeof value === 'string' || typeof value === 'boolean' ||
            (typeof value === 'number' && Number.isFinite(value) && !Object.is(value, -0))))
          return Promise.reject(new BridgeError('ARGUMENT_MISMATCH', 'Supported values are finite numbers excluding negative zero, strings, booleans and null'));
      }
      return this._request({ operation, method, arguments: args, ...fields });
    }
    _objectId(value) {
      const target = unwrapLive(value);
      if (target === null || target._bridge !== this)
        throw new BridgeError('OBJECT_HANDLE_INVALID', 'Expected a live object from this session');
      return target._id;
    }
    _encode(value, visiting = new Set(), depth = 0) {
      if (value === undefined) return { $arkts: 'undefined' };
      if (value === null || typeof value === 'string' || typeof value === 'boolean') return value;
      if (typeof value === 'number') {
        if (Number.isNaN(value)) return { $arkts: 'number', value: 'NaN' };
        if (!Number.isFinite(value)) return { $arkts: 'number', value: value < 0 ? '-Infinity' : 'Infinity' };
        if (Object.is(value, -0)) return { $arkts: 'number', value: '-0' };
        return value;
      }
      if (typeof value === 'bigint') return { $arkts: 'bigint', value: value.toString() };
      if (value instanceof LiveObject) return { $arkts: 'reference', id: this._objectId(value) };
      if (value instanceof ScriptCallback) {
        if (value._bridge !== this || !this._callbacks.has(value._id))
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
        const ms = value.getTime();
        return { $arkts: 'date', ms: Number.isFinite(ms) ? ms : 'NaN' };
      }
      if (value instanceof RegExp || objectTag(value) === '[object RegExp]') {
        return { $arkts: 'regexp', source: value.source, flags: value.flags };
      }
      if (typeof value !== 'object' || depth === 32)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a scalar, BigInt, binary view, Date, RegExp, live reference, array, or plain record');
      if (visiting.has(value)) throw new BridgeError('ARGUMENT_MISMATCH', 'Cyclic bridge argument');
      visiting.add(value);
      const copy = key => {
        const desc = Object.getOwnPropertyDescriptor(value, key);
        if (desc !== undefined && !Object.prototype.hasOwnProperty.call(desc, 'value'))
          throw new BridgeError('ARGUMENT_MISMATCH', 'Bridge arguments cannot contain accessors');
        return this._encode(desc?.value, visiting, depth + 1);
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
        return { $arkts: 'record', items: keys.map(key => [key, copy(key)]) };
      } finally {
        visiting.delete(value);
      }
    }
    _decode(value, scope = null) {
      if (value === null || typeof value !== 'object') return value;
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
      if (value.$arkts !== 'reference' || !Number.isInteger(value.id) || value.id < 1 ||
          value.id > 0xffffffff || !['object', 'array', 'function', 'promise', 'bytes'].includes(value.kind))
        throw new BridgeError('PROTOCOL_ERROR', 'Expected a marshalled ArkTS value');
      return liveObject(this, value.id, value.kind, value.className, value.byteLength, scope);
    }
    async _valueRequest(request, scope = null) {
      return this._decode(await this._request(request), scope);
    }
    async _call(operation, args, fields, scope = null) {
      if ((fields.method !== undefined && typeof fields.method !== 'string') || !Array.isArray(args) || args.length > 32)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a method identity and up to 32 arguments');
      return this._valueRequest({ operation, arguments: Array.from(args, value => this._encode(value)), ...fields }, scope);
    }
    close() {
      if (this._closed) return;
      this._closed = true;
      this._state.closed = true;
      this._stopCallbacks();
      if (this._pollTimer !== null) {
        clearTimeout(this._pollTimer);
        this._pollTimer = null;
      }
      // Weak callbacks may be deferred; explicit close must cancel immediately.
      this._abi.close(this._session);
      for (const [, pending] of this._pending) {
        pending.reject(new BridgeError('SESSION_CLOSED', 'Bridge session closed'));
      }
      this._pending.clear();
      Script.unbindWeak(this._weak);
    }
    _schedulePoll(delay) {
      if (this._pollTimer !== null || this._closed || this._pending.size === 0) return;
      this._pollTimer = setTimeout(() => {
        this._pollTimer = null;
        this._pollPending();
      }, delay);
    }
    _pollPending() {
      if (this._closed || this._pending.size === 0) return;
      const now = Date.now();
      let progress = false;
      for (const [ticket, pending] of Array.from(this._pending)) {
        const finish = () => {
          this._pending.delete(ticket);
          this._abi.release(this._session, ticket);
        };
        try {
          const size = this._abi.read(this._session, ticket, NULL, 0);
          if (size < 0) throw new BridgeError('SESSION_CLOSED', 'Bridge ticket is no longer valid');
          if (size === 0) {
            if (now >= pending.deadline)
              throw new BridgeError('TIMEOUT', 'ArkTS response timed out; an executing method cannot be interrupted');
            continue;
          }
          if (size > MAX_RESPONSE_BYTES) throw new BridgeError('PROTOCOL_ERROR', 'Invalid bridge response size');
          const buffer = Memory.alloc(size);
          if (this._abi.read(this._session, ticket, buffer, size) !== size)
            throw new BridgeError('PROTOCOL_ERROR', 'Bridge response changed while reading');
          const response = JSON.parse(buffer.readUtf8String());
          finish();
          progress = true;
          this.lastExecution = {
            registrationThread: response.registrationThread,
            executionThread: response.executionThread,
            originThread: response.originThread
          };
          if (response.ok) pending.resolve(response.result);
          else pending.reject(new BridgeError(response.error.code, response.error.message, response.error));
        } catch (error) {
          finish();
          progress = true;
          pending.reject(error);
        }
      }
      if (!this._closed && this._pending.size > 0) {
        this._pollDelay = progress ? 1 : Math.min(this._pollDelay * 2, 4);
        this._schedulePoll(this._pollDelay);
      }
    }
    _request(request) {
      if (this._closed)
        return Promise.reject(new BridgeError('SESSION_CLOSED', 'Bridge session closed'));
      const ticket = this._abi.submit(this._session, Memory.allocUtf8String(JSON.stringify(request)));
      if (ticket === 0)
        return Promise.reject(new BridgeError('SUBMIT_REJECTED', 'Bridge unavailable or request/queue limit exceeded'));
      return new Promise((resolve, reject) => {
        this._pending.set(ticket, { deadline: Date.now() + this._timeout, resolve, reject });
        this._pollDelay = 1;
        this._schedulePoll(1);
      });
    }
  }

  let defaultOptions = {};
  let defaultConnection;

  function getDefaultConnection() {
    if (defaultConnection && !defaultConnection._closed) return defaultConnection;
    defaultConnection = new Connection(defaultOptions);
    return defaultConnection;
  }

  function isAvailable() {
    try {
      if (Process.codeSigningPolicy !== 'required') return false;
      const moduleName = defaultOptions.module || 'libarktsbridge.so';
      const mod = typeof Process.findModuleByName === 'function'
        ? Process.findModuleByName(moduleName)
        : Process.getModuleByName(moduleName);
      if (mod === null || mod === undefined) return false;
      const readyAddr = findExport(mod, 'frida_arkts_bridge_ready');
      if (readyAddr !== null) {
        const readyFn = new NativeFunction(readyAddr, 'uint32', []);
        return readyFn() === 1;
      }
      return findExport(mod, 'frida_arkts_bridge_open') !== null;
    } catch (_) {
      return false;
    }
  }

  const api = {
    version: VERSION,
    get available() { return isAvailable(); },
    configure(options = {}) {
      if (options === null || typeof options !== 'object' || Array.isArray(options))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a configuration options object');
      defaultOptions = { ...defaultOptions, ...options };
      if (defaultConnection && !defaultConnection._closed && typeof options.timeout === 'number')
        defaultConnection._timeout = options.timeout;
    },
    connect: options => new Connection({ ...defaultOptions, ...(options || {}) }),
    close() {
      if (defaultConnection && !defaultConnection._closed) defaultConnection.close();
      defaultConnection = undefined;
    },
    perform(fn, options = {}) {
      const bridge = options?.connection ?? getDefaultConnection();
      return bridge.perform(fn);
    },
    retain(object) {
      if (object instanceof ScriptCallback) return object.$retain();
      if (object instanceof LiveObject) return object.$retain();
      throw new BridgeError('OBJECT_HANDLE_INVALID', 'Expected a live object or callback handle');
    },
    capabilities: () => getDefaultConnection().capabilities(),
    enumerateMethods: () => getDefaultConnection().enumerateMethods(),
    enumerateRoots: () => getDefaultConnection().enumerateRoots(),
    discoverMethods: root => getDefaultConnection().discoverMethods(root),
    invokeDiscovered: (method, args) => getDefaultConnection().invokeDiscovered(method, args),
    releaseDiscovered: method => getDefaultConnection().releaseDiscovered(method),
    invoke: (method, args) => getDefaultConnection().invoke(method, args),
    takeHeapSnapshot: () => getDefaultConnection().takeHeapSnapshot(),
    async enumerateClasses(filterOrCallbacks) {
      parseEnumerateClassesArg(filterOrCallbacks);
      return getDefaultConnection().enumerateClasses(filterOrCallbacks);
    },
    enumerateTypes(filterOrCallbacks) {
      return api.enumerateClasses(filterOrCallbacks);
    },
    async enumerateModules(filterOrCallbacks) {
      parseEnumerateModulesArg(filterOrCallbacks);
      return getDefaultConnection().enumerateModules(filterOrCallbacks);
    },
    async module(selector) {
      normalizeModuleSelector(selector);
      return getDefaultConnection().module(selector);
    },
    classes: createClassesProxy(name => api.use(name)),
    async use(selector) {
      normalizeTypeSelector(selector);
      return getDefaultConnection().use(selector);
    },
    async choose(selector, optionsOrCallbacks) {
      normalizeTypeSelector(selector);
      normalizeChooseOptions(optionsOrCallbacks);
      return getDefaultConnection().choose(selector, optionsOrCallbacks);
    },
    global: () => getDefaultConnection().global(),
    callback: handler => getDefaultConnection().callback(handler),
    BridgeError,
    HeapSnapshot,
    LiveObject
  };

  if (typeof module === 'object' && module.exports) module.exports = api;
  else globalThis.ArkTS = api;
})();
