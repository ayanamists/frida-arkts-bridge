/* A separate bridge layer: QuickJS -> precompiled C ABI -> ArkTS's NAPI thread. */
(function () {
  'use strict';
  class BridgeError extends Error {
    constructor(code, message) {
      super(message);
      this.name = 'ArkTSBridgeError';
      this.code = code;
    }
  }

  function normalizeTypeSelector(selector) {
    if (typeof selector === 'string') selector = { name: selector };
    if (selector === null || typeof selector !== 'object' || Array.isArray(selector))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a class name or a { name, module?, file? } selector');

    for (const key of Object.keys(selector)) {
      if (key !== 'name' && key !== 'module' && key !== 'file')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Unknown type selector field: ' + key);
    }

    const { name, module, file } = selector;
    if (typeof name !== 'string' || name.trim().length === 0)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector name must be a non-empty string');
    if (module !== undefined && (typeof module !== 'string' || module.trim().length === 0))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector module must be a non-empty string');
    if (file !== undefined && (typeof file !== 'string' || file.trim().length === 0))
      throw new BridgeError('ARGUMENT_MISMATCH', 'Type selector file must be a non-empty string');
    return { name, module, file };
  }
  class LiveObject {
    constructor(bridge, id) {
      this._bridge = bridge;
      this._id = id;
    }
    inspect() {
      return this._bridge._request({ operation: 'heap.object.inspect', object: this._id });
    }
    discoverMethods() {
      return this._bridge._request({ operation: 'heap.object.discover', object: this._id });
    }
    async invoke(method, args = [], options = {}) {
      if (typeof method !== 'string' || options === null || typeof options !== 'object' ||
          (options.await !== undefined && typeof options.await !== 'boolean'))
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a method name and an optional boolean await setting');
      return this._bridge._call('heap.object.invoke', args, {
        method, object: this._id, awaitResult: options.await
      });
    }
    async get(name) {
      return this._bridge._valueRequest({
        operation: 'heap.object.get', object: this._id, property: propertyName(name)
      });
    }
    async set(name, value) {
      return this._bridge._request({
        operation: 'heap.object.set', object: this._id, property: propertyName(name),
        value: this._bridge._encode(value)
      });
    }
    async sameObject(other) {
      return this._bridge._request({
        operation: 'heap.object.same', object: this._id, other: this._bridge._objectId(other)
      });
    }
    release() {
      return this._bridge._request({ operation: 'heap.object.release', object: this._id });
    }
  }
  class LiveArray extends LiveObject {
    async items(offset = 0, limit = 256) {
      if (!Number.isInteger(offset) || offset < 0 || offset > 0xffffffff ||
          !Number.isInteger(limit) || limit < 0 || limit > 256)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid array slice');
      const items = await this._bridge._request({ operation: 'heap.object.items', object: this._id, offset, limit });
      if (!Array.isArray(items)) throw new BridgeError('PROTOCOL_ERROR', 'Expected array items');
      return items.map(value => this._bridge._decode(value));
    }
  }
  class LiveFunction extends LiveObject {
    call(...args) {
      return this._bridge._call('heap.object.call', args, { object: this._id });
    }
    create(...args) {
      return this._bridge._call('heap.object.construct', args, { object: this._id });
    }
  }
  class LivePromise extends LiveObject {
    wait() {
      return this._bridge._valueRequest({ operation: 'heap.object.wait', object: this._id });
    }
  }
  class ScriptCallback {
    constructor(bridge, id) {
      this._bridge = bridge;
      this._id = id;
    }
    release() {
      return this._bridge._releaseCallback(this._id);
    }
  }
  function propertyName(name) {
    if (typeof name === 'string') return name;
    if (Number.isInteger(name) && name >= 0 && name < 0xffffffff) return String(name);
    throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a property name or array index');
  }
  const liveObjectHandler = {
    get(handle, name, receiver) {
      // Promise adoption and JSON serialization probe these names implicitly.
      if (typeof name !== 'string' || name === 'then' || name === 'toJSON' || Reflect.has(handle, name))
        return Reflect.get(handle, name, receiver);
      return (...args) => handle.invoke(name, args);
    }
  };
  function liveObject(bridge, id, kind = 'object') {
    const wrappers = { array: LiveArray, function: LiveFunction, promise: LivePromise, object: LiveObject };
    const Wrapper = wrappers[kind];
    return new Proxy(new Wrapper(bridge, id), liveObjectHandler);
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
  class Connection {
    constructor(options = {}) {
      if (Process.codeSigningPolicy !== 'required')
        throw new BridgeError('POLICY_MISMATCH', 'This bridge requires code_signing=required');
      const module = Process.getModuleByName(options.module || 'libarktsbridge.so');
      const bind = (name, result, args) => new NativeFunction(module.getExportByName('frida_arkts_bridge_' + name), result, args);
      this._abi = {
        open: bind('open', 'uint32', []),
        submit: bind('submit', 'uint32', ['uint32', 'pointer']),
        read: bind('read', 'int32', ['uint32', 'uint32', 'pointer', 'uint32']),
        release: bind('release', 'uint32', ['uint32', 'uint32']),
        close: bind('close', 'uint32', ['uint32'])
      };
      this._session = this._abi.open();
      if (this._session === 0)
        throw new BridgeError('BRIDGE_UNAVAILABLE', 'Register ArkTS roots before loading Gadget; session limit is 32');
      this._closed = false;
      this._pending = new Map();
      this._callbacks = new Map();
      this._nextCallback = 1;
      this._callbackTimer = null;
      this._pollingCallbacks = false;
      this._timeout = options.timeout || 5000;
      this._token = {};
      const close = this._abi.close, session = this._session;
      this._weak = Script.bindWeak(this._token, () => close(session));
      this.lastExecution = null;
    }
    capabilities() { return this._request({ operation: 'capabilities' }); }
    enumerateMethods() { return this._request({ operation: 'methods' }); }
    enumerateRoots() { return this._request({ operation: 'roots' }); }
    discoverMethods(root) { return this._request({ operation: 'discover', root }); }
    async invokeDiscovered(method, args = []) {
      if (typeof method !== 'string') throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a discovered method ID');
      return this._call('invoke.discovered', args, { method });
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
    choose(selector) { return choose(selector, this); }
    enumerateTypes() { return this._request({ operation: 'heap.types' }); }
    async use(selector) {
      return this._valueRequest({ operation: 'heap.type.use', selector: normalizeTypeSelector(selector) });
    }
    async callback(handler) {
      if (typeof handler !== 'function')
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a Gadget callback function');
      if (this._nextCallback > 0xffffffff)
        throw new BridgeError('SIZE_LIMIT', 'Callback IDs exhausted');
      const id = this._nextCallback++;
      await this._request({ operation: 'callback.register', id });
      if (this._closed) throw new BridgeError('SESSION_CLOSED', 'Bridge session closed');
      this._callbacks.set(id, handler);
      if (this._callbackTimer === null) this._callbackTimer = setInterval(() => this._pollCallbacks(), 10);
      return new ScriptCallback(this, id);
    }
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
      if (this._pollingCallbacks) return;
      this._pollingCallbacks = true;
      try {
        const event = await this._request({ operation: 'callback.take' });
        if (event !== null) this._runCallback(event);
      } catch (_) {
        // Closing the session or failing to read a ticket is handled on the ArkTS side.
      } finally {
        this._pollingCallbacks = false;
      }
    }
    async _runCallback(event) {
      try {
        const handler = this._callbacks.get(event.callback);
        const args = event.arguments.map(value => this._decode(value));
        if (handler === undefined) {
          await Promise.allSettled(args.filter(value => value instanceof LiveObject).map(value => value.release()));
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
      if (!(value instanceof LiveObject) || value._bridge !== this)
        throw new BridgeError('OBJECT_HANDLE_INVALID', 'Expected a live object from this session');
      return value._id;
    }
    _encode(value, visiting = new Set(), depth = 0) {
      if (value === undefined) return { $arkts: 'undefined' };
      if (value === null || typeof value === 'string' || typeof value === 'boolean' ||
          (typeof value === 'number' && Number.isFinite(value) && !Object.is(value, -0))) return value;
      if (value instanceof LiveObject) return { $arkts: 'reference', id: this._objectId(value) };
      if (value instanceof ScriptCallback) {
        if (value._bridge !== this || !this._callbacks.has(value._id))
          throw new BridgeError('CALLBACK_CLOSED', 'Expected an active callback from this session');
        return { $arkts: 'callback', id: value._id };
      }
      if (typeof value !== 'object' || depth === 16)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a scalar, live reference, array, or plain record');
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
          if (value.length > 1024) throw new BridgeError('SIZE_LIMIT', 'Argument array exceeds 1024 elements');
          return { $arkts: 'array', items: Array.from({ length: value.length }, (_, index) => copy(index)) };
        }
        const prototype = Object.getPrototypeOf(value);
        if (prototype !== null && Object.getPrototypeOf(prototype) !== null)
          throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a plain record');
        const keys = Object.keys(value);
        if (keys.length > 1024) throw new BridgeError('SIZE_LIMIT', 'Argument record exceeds 1024 keys');
        return { $arkts: 'record', items: keys.map(key => [key, copy(key)]) };
      } finally {
        visiting.delete(value);
      }
    }
    _decode(value) {
      if (value === null || typeof value !== 'object') return value;
      if (value.$arkts === 'undefined') return undefined;
      if (value.$arkts !== 'reference' || !Number.isInteger(value.id) || value.id < 1 ||
          value.id > 0xffffffff || !['object', 'array', 'function', 'promise'].includes(value.kind))
        throw new BridgeError('PROTOCOL_ERROR', 'Expected a marshalled ArkTS value');
      return liveObject(this, value.id, value.kind);
    }
    async _valueRequest(request) {
      return this._decode(await this._request(request));
    }
    async _call(operation, args, fields) {
      if ((fields.method !== undefined && typeof fields.method !== 'string') || !Array.isArray(args) || args.length > 16)
        throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a method identity and up to 16 arguments');
      return this._valueRequest({ operation, arguments: Array.from(args, value => this._encode(value)), ...fields });
    }
    close() {
      if (this._closed) return;
      this._closed = true;
      this._stopCallbacks();
      // Weak callbacks may be deferred; explicit close must cancel immediately.
      this._abi.close(this._session);
      for (const [ticket, pending] of this._pending) {
        clearInterval(pending.timer);
        pending.reject(new BridgeError('SESSION_CLOSED', 'Bridge session closed'));
      }
      this._pending.clear();
      Script.unbindWeak(this._weak);
    }
    _request(request) {
      if (this._closed)
        return Promise.reject(new BridgeError('SESSION_CLOSED', 'Bridge session closed'));
      const ticket = this._abi.submit(this._session, Memory.allocUtf8String(JSON.stringify(request)));
      if (ticket === 0)
        return Promise.reject(new BridgeError('SUBMIT_REJECTED', 'Bridge unavailable or request/queue limit exceeded'));
      return new Promise((resolve, reject) => {
        const deadline = Date.now() + this._timeout;
        const finish = () => {
          const pending = this._pending.get(ticket);
          if (pending) clearInterval(pending.timer);
          this._pending.delete(ticket);
          this._abi.release(this._session, ticket);
        };
        const poll = () => {
          try {
            const size = this._abi.read(this._session, ticket, NULL, 0);
            if (size < 0) throw new BridgeError('SESSION_CLOSED', 'Bridge ticket is no longer valid');
            if (size === 0) {
              if (Date.now() >= deadline) throw new BridgeError('TIMEOUT', 'ArkTS response timed out; an executing method cannot be interrupted');
              return;
            }
            if (size > 65537) throw new BridgeError('PROTOCOL_ERROR', 'Invalid bridge response size');
            const buffer = Memory.alloc(size);
            if (this._abi.read(this._session, ticket, buffer, size) !== size)
              throw new BridgeError('PROTOCOL_ERROR', 'Bridge response changed while reading');
            const response = JSON.parse(buffer.readUtf8String());
            finish();
            this.lastExecution = {
              registrationThread: response.registrationThread,
              executionThread: response.executionThread,
              originThread: response.originThread
            };
            if (response.ok) resolve(response.result);
            else reject(new BridgeError(response.error.code, response.error.message));
          } catch (error) { finish(); reject(error); }
        };
        const timer = setInterval(poll, 5);
        this._pending.set(ticket, { timer, reject });
      });
    }
  }
  let defaultConnection;
  async function choose(selector, connection) {
    const type = normalizeTypeSelector(selector);
    const bridge = connection ?? (defaultConnection ??= new Connection());
    const ids = await bridge._request({ operation: 'heap.choose', selector: type });
    if (!Array.isArray(ids) || ids.some(id => !Number.isInteger(id) || id < 1 || id > 0xffffffff))
      throw new BridgeError('PROTOCOL_ERROR', 'Expected live object handle IDs');
    return ids.map(id => liveObject(bridge, id));
  }

  const api = { version: '0.2.0', connect: options => new Connection(options), choose: selector => choose(selector), BridgeError, HeapSnapshot };
  if (typeof module === 'object' && module.exports) module.exports = api;
  else globalThis.ArkTS = api;
})();
