import { ScriptCallback } from './callback.js';
import { BridgeError } from './errors.js';
import { HeapSnapshot } from './heap-snapshot.js';
import type { ClassHandle, LiveHandle } from './live-object.js';
import { LiveObject, liveObject, unwrapLive } from './live-object.js';
import { bindNativeApi } from './native-abi.js';
import type {
  CallbackEvent,
  CallFields,
  CallOperation,
  Capabilities,
  ChooseOptions,
  Discovery,
  Execution,
  Handler,
  MethodInfo,
  ModuleInfo,
  ModuleSelector,
  Pattern,
  Query,
  Request,
  Selector,
  SnapshotMetadata,
  TypeInfo,
} from './protocol.js';
import { HandleScope, ScopedFacade } from './scope.js';
import {
  createClassesProxy,
  matchPattern,
  normalizeChooseOptions,
  normalizeModuleSelector,
  normalizeTypeSelector,
  parseEnumerateClassesArg,
  parseEnumerateModulesArg,
} from './selectors.js';
import { decodeValue, encodeValue } from './value-codec.js';

const MAX_RESPONSE_BYTES = 4 * 1024 * 1024 + 1;

export class Connection {
  _abi;
  _session;
  _closed;
  _state;
  _pending = new Map<
    number,
    { deadline: number; resolve: (value: unknown) => void; reject: (error: unknown) => void }
  >();
  _pollTimer: ReturnType<typeof setTimeout> | null;
  _pollDelay;
  _callbacks = new Map<number, Handler>();
  _nextCallback;
  _callbackTimer: ReturnType<typeof setInterval> | null;
  _pollingCallbacks;
  _timeout;
  _activePerformCount;
  _currentAmbientScope: HandleScope | null;
  _token;
  _weak;
  lastExecution: Execution | null;
  classes: Record<string, ReturnType<Connection['use']>>;

  constructor(options: { module?: string; timeout?: number } = {}) {
    if (Process.codeSigningPolicy !== 'required')
      throw new BridgeError('POLICY_MISMATCH', 'This bridge requires code_signing=required');
    const module = Process.getModuleByName(options.module || 'libarktsbridge.so');
    this._abi = bindNativeApi(module);
    this._session = this._abi.open();
    if (this._session === 0)
      throw new BridgeError(
        'BRIDGE_UNAVAILABLE',
        'Initialize ArkTS bridge before loading Gadget; session limit is 64',
      );
    this._closed = false;
    this._state = { closed: false };
    this._pollTimer = null;
    this._pollDelay = 1;
    this._nextCallback = 1;
    this._callbackTimer = null;
    this._pollingCallbacks = false;
    this._timeout = options.timeout || 5000;
    this._activePerformCount = 0;
    this._currentAmbientScope = null;
    this._token = {};
    const close = this._abi.close,
      session = this._session,
      stateRef = this._state;
    this._weak = Script.bindWeak(this._token, () => {
      if (!stateRef.closed) {
        stateRef.closed = true;
        close(session);
      }
    });
    this.lastExecution = null;
    this.classes = createClassesProxy((name) => this.use(name));
  }
  _ambientScope() {
    return this._activePerformCount === 1 && this._currentAmbientScope && !this._currentAmbientScope._disposed
      ? this._currentAmbientScope
      : null;
  }
  async perform<T>(fn: (scope: ScopedFacade) => T): Promise<Awaited<T>> {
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
  retain<T extends LiveObject | ScriptCallback>(object: T): T {
    if (object instanceof ScriptCallback) {
      if (object._bridge !== this)
        throw new BridgeError('CALLBACK_CLOSED', 'Expected a callback from this session');
      object.$retain();
      return object;
    }
    this._objectId(object);
    object.$retain();
    return object;
  }
  capabilities() {
    return this._request<Capabilities>({ operation: 'capabilities' });
  }
  enumerateMethods() {
    return this._request<MethodInfo[]>({ operation: 'methods' });
  }
  enumerateRoots() {
    return this._request<{ name: string; kind: string; source: string }[]>({ operation: 'roots' });
  }
  discoverMethods(root: string) {
    return this._request<Discovery>({ operation: 'discover', root });
  }
  _invokeDiscovered(method: string, args: unknown[] = [], scope: HandleScope | null = null) {
    if (typeof method !== 'string')
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a discovered method ID');
    return this._call('invoke.discovered', args, { method }, scope ?? this._ambientScope());
  }
  invokeDiscovered(method: string, args: unknown[] = []) {
    return this._invokeDiscovered(method, args, this._ambientScope());
  }
  releaseDiscovered(method: string) {
    return this._request({ operation: 'discovery.release', method });
  }
  captureHeapSnapshot() {
    return this._request<SnapshotMetadata>({ operation: 'heap.capture' });
  }
  readHeapChunk(snapshot: number, offset: number) {
    return this._request<{ nextOffset: number; data: string }>({ operation: 'heap.read', snapshot, offset });
  }
  releaseHeapSnapshot(snapshot: number) {
    return this._request<boolean>({ operation: 'heap.release', snapshot });
  }
  async loadHeapSnapshot(metadata: SnapshotMetadata) {
    if (
      !metadata ||
      !Number.isInteger(metadata.id) ||
      metadata.id < 1 ||
      !Number.isInteger(metadata.byteSize) ||
      metadata.byteSize < 1 ||
      metadata.byteSize > 32 * 1024 * 1024
    )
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
      let data: ConstructorParameters<typeof HeapSnapshot>[1];
      try {
        data = JSON.parse(parts.join(''));
      } catch (_) {
        throw new BridgeError('SNAPSHOT_FORMAT', 'Runtime snapshot is not valid JSON');
      }
      return new HeapSnapshot(metadata, data);
    } finally {
      await this.releaseHeapSnapshot(metadata.id);
    }
  }
  async takeHeapSnapshot() {
    return this.loadHeapSnapshot(await this.captureHeapSnapshot());
  }
  async _choose(selector: Selector, options: ChooseOptions | undefined, scope: HandleScope | null) {
    const type = normalizeTypeSelector(selector);
    const opts = normalizeChooseOptions(options);
    const request: Request = { operation: 'heap.choose', selector: type };
    if (opts.subclasses !== undefined) request.subclasses = opts.subclasses;
    if (opts.limit !== undefined) request.limit = opts.limit;
    const entries = await this._request(request);
    if (!Array.isArray(entries))
      throw new BridgeError('PROTOCOL_ERROR', 'Expected live object handle entries');
    const effectiveScope = scope ?? this._ambientScope();
    const handles = entries.map((entry) => {
      if (Number.isInteger(entry) && entry >= 1 && entry <= 0xffffffff)
        return liveObject(this, entry, 'object', type.name, undefined, effectiveScope);
      const handle = this._decode(entry, effectiveScope);
      if (!(handle instanceof LiveObject)) throw new BridgeError('PROTOCOL_ERROR', 'Expected a live object');
      return handle;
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
      if (nextUnvisited < handles.length) await this._releaseHandlesQuietly(handles.slice(nextUnvisited));
      throw error;
    }
    if (nextUnvisited < handles.length) {
      await this._releaseHandlesQuietly(handles.slice(nextUnvisited));
    }
    if (opts.onComplete !== undefined) await opts.onComplete();
  }
  async _releaseHandlesQuietly(handles: unknown[]) {
    const ids = [];
    for (const h of handles) {
      const target = unwrapLive(h);
      if (target !== null && !target._released) {
        target._markReleasedLocally();
        ids.push(target._id);
      }
    }
    if (ids.length > 0 && !this._closed) {
      try {
        await this._releaseMany(ids);
      } catch (_) {}
    }
  }
  _releaseMany(ids: number[]) {
    return this._request({ operation: 'heap.object.releaseMany', objects: ids });
  }
  choose(selector: Selector, options?: ChooseOptions & { onMatch?: undefined }): Promise<LiveHandle[]>;
  choose(
    selector: Selector,
    options: ChooseOptions & Required<Pick<ChooseOptions, 'onMatch'>>,
  ): Promise<undefined>;
  choose(selector: Selector, options?: ChooseOptions): Promise<LiveHandle[] | undefined>;
  choose(selector: Selector, options?: ChooseOptions) {
    return this._choose(selector, options, this._ambientScope());
  }
  enumerateClasses(filter?: Pattern | (Query<TypeInfo> & { onMatch?: undefined })): Promise<TypeInfo[]>;
  enumerateClasses(filter: Query<TypeInfo> & Required<Pick<Query<TypeInfo>, 'onMatch'>>): Promise<undefined>;
  enumerateClasses(filterOrCallbacks?: Pattern | Query<TypeInfo>): Promise<TypeInfo[] | undefined>;
  async enumerateClasses(filterOrCallbacks?: Pattern | Query<TypeInfo>) {
    const { filter, source, onMatch, onComplete } = parseEnumerateClassesArg(filterOrCallbacks);
    const request: Request = { operation: 'heap.types' };
    if (source !== undefined) request.source = source;
    const types = await this._request<TypeInfo[]>(request);
    const matched =
      filter === undefined
        ? types
        : types.filter(
            (item) =>
              matchPattern(item.name, filter.name) &&
              matchPattern(item.module, filter.module) &&
              matchPattern(item.file, filter.file) &&
              matchPattern(item.recordName, filter.recordName),
          );
    if (onMatch === undefined) return matched;
    for (const item of matched) {
      if ((await onMatch(item)) === 'stop') break;
    }
    if (onComplete !== undefined) await onComplete();
  }
  enumerateTypes: Connection['enumerateClasses'] = this.enumerateClasses.bind(this);
  enumerateModules(filter?: Pattern | (Query<ModuleInfo> & { onMatch?: undefined })): Promise<ModuleInfo[]>;
  enumerateModules(
    filter: Query<ModuleInfo> & Required<Pick<Query<ModuleInfo>, 'onMatch'>>,
  ): Promise<undefined>;
  enumerateModules(filterOrCallbacks?: Pattern | Query<ModuleInfo>): Promise<ModuleInfo[] | undefined>;
  async enumerateModules(filterOrCallbacks?: Pattern | Query<ModuleInfo>) {
    const { queryPattern, filter, onMatch, onComplete } = parseEnumerateModulesArg(filterOrCallbacks);
    const modules = await this._request<ModuleInfo[]>({ operation: 'vm.modules' });
    const matched =
      queryPattern !== undefined
        ? modules.filter(
            (item) => matchPattern(item.recordName, queryPattern) || matchPattern(item.file, queryPattern),
          )
        : filter === undefined
          ? modules
          : modules.filter(
              (item) =>
                matchPattern(item.recordName, filter.recordName) &&
                matchPattern(item.module, filter.module) &&
                matchPattern(item.file, filter.file),
            );
    if (onMatch === undefined) return matched;
    for (const item of matched) {
      if ((await onMatch(item)) === 'stop') break;
    }
    if (onComplete !== undefined) await onComplete();
  }
  async _handleRequest(request: Request, scope: HandleScope | null) {
    const handle = await this._valueRequest(request, scope);
    if (!(handle instanceof LiveObject))
      throw new BridgeError('PROTOCOL_ERROR', 'Expected a live object reference');
    return handle;
  }
  _module(selector: ModuleSelector, scope: HandleScope | null) {
    return this._handleRequest(
      {
        operation: 'vm.module.exports',
        selector: normalizeModuleSelector(selector),
      },
      scope ?? this._ambientScope(),
    );
  }
  module(selector: ModuleSelector) {
    return this._module(selector, this._ambientScope());
  }
  _use(selector: Selector, scope: HandleScope | null) {
    return this._handleRequest(
      {
        operation: 'heap.type.use',
        selector: normalizeTypeSelector(selector),
      },
      scope ?? this._ambientScope(),
    ) as Promise<ClassHandle>;
  }
  use(selector: Selector) {
    return this._use(selector, this._ambientScope());
  }
  _global(scope: HandleScope | null) {
    return this._handleRequest({ operation: 'global.get' }, scope ?? this._ambientScope());
  }
  global() {
    return this._global(this._ambientScope());
  }
  async _callback(handler: Handler, scope: HandleScope | null) {
    if (typeof handler !== 'function')
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a Gadget callback function');
    if (this._nextCallback > 0xffffffff) throw new BridgeError('SIZE_LIMIT', 'Callback IDs exhausted');
    const id = this._nextCallback++;
    await this._request({ operation: 'callback.register', id });
    if (this._closed) throw new BridgeError('SESSION_CLOSED', 'Bridge session closed');
    this._callbacks.set(id, handler);
    if (this._callbackTimer === null) this._callbackTimer = setInterval(() => this._pollCallbacks(), 5);
    return new ScriptCallback(this, id, scope ?? this._ambientScope());
  }
  callback(handler: Handler) {
    return this._callback(handler, this._ambientScope());
  }
  async _releaseCallback(id: number) {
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
        const event = await this._request<CallbackEvent | null>({ operation: 'callback.take' });
        if (event === null) break;
        this._runCallback(event);
      }
    } catch (_) {
      // Closing the session or failing to read a ticket is handled on the ArkTS side.
    } finally {
      this._pollingCallbacks = false;
    }
  }
  async _runCallback(event: CallbackEvent) {
    try {
      const handler = this._callbacks.get(event.callback);
      const args = event.arguments.map((value) => this._decode(value, null));
      if (handler === undefined) {
        await this._releaseHandlesQuietly(args.filter((value) => value instanceof LiveObject));
        throw new BridgeError('CALLBACK_CLOSED', 'Gadget callback was released');
      }
      const value = await handler(...args);
      await this._request({ operation: 'callback.resolve', id: event.id, value: this._encode(value) });
    } catch (error) {
      try {
        const message = error instanceof Error ? error.message : String(error);
        await this._request({ operation: 'callback.reject', id: event.id, message: message.slice(0, 1024) });
      } catch (_) {
        // The ArkTS session may have cancelled this callback already.
      }
    }
  }
  invoke(method: string, args: unknown[] = []) {
    return this._invoke('invoke', method, args);
  }
  _invoke(operation: 'invoke', method: string, args: unknown[], fields = {}) {
    if (typeof method !== 'string' || !Array.isArray(args))
      return Promise.reject(
        new BridgeError('ARGUMENT_MISMATCH', 'Expected a method identity and an argument array'),
      );
    for (let i = 0; i < args.length; i++) {
      const value = args[i];
      if (
        value !== null &&
        !(
          typeof value === 'string' ||
          typeof value === 'boolean' ||
          (typeof value === 'number' && Number.isFinite(value) && !Object.is(value, -0))
        )
      )
        return Promise.reject(
          new BridgeError(
            'ARGUMENT_MISMATCH',
            'Supported values are finite numbers excluding negative zero, strings, booleans and null',
          ),
        );
    }
    return this._request({ operation, method, arguments: args, ...fields });
  }
  _objectId(value: unknown) {
    const target = unwrapLive(value);
    if (target === null || target._bridge !== this)
      throw new BridgeError('OBJECT_HANDLE_INVALID', 'Expected a live object from this session');
    return target._id;
  }
  _encode(value: unknown) {
    return encodeValue(this, value);
  }
  _decode(value: unknown, scope: HandleScope | null = null) {
    return decodeValue(this, value, scope);
  }
  async _valueRequest(request: Request, scope: HandleScope | null = null) {
    return this._decode(await this._request(request), scope);
  }
  _call<K extends CallOperation>(
    operation: K,
    args: unknown[],
    fields: CallFields<K>,
    scope?: HandleScope | null,
  ): ReturnType<Connection['_valueRequest']>;
  async _call(
    operation: CallOperation,
    args: unknown[],
    fields: CallFields<CallOperation> & { method?: string },
    scope: HandleScope | null = null,
  ) {
    if (
      (fields.method !== undefined && typeof fields.method !== 'string') ||
      !Array.isArray(args) ||
      args.length > 32
    )
      throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a method identity and up to 32 arguments');
    return this._valueRequest(
      // The overload ties each operation to its corresponding field type.
      { operation, arguments: Array.from(args, (value) => this._encode(value)), ...fields } as Request,
      scope,
    );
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
  _schedulePoll(delay: number) {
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
            throw new BridgeError(
              'TIMEOUT',
              'ArkTS response timed out; an executing method cannot be interrupted',
            );
          continue;
        }
        if (size > MAX_RESPONSE_BYTES)
          throw new BridgeError('PROTOCOL_ERROR', 'Invalid bridge response size');
        const buffer = Memory.alloc(size);
        if (this._abi.read(this._session, ticket, buffer, size) !== size)
          throw new BridgeError('PROTOCOL_ERROR', 'Bridge response changed while reading');
        const response = JSON.parse(buffer.readUtf8String() ?? '');
        finish();
        progress = true;
        this.lastExecution = {
          registrationThread: response.registrationThread,
          executionThread: response.executionThread,
          originThread: response.originThread,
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
  _request<T = unknown>(request: Request): Promise<T> {
    if (this._closed) return Promise.reject(new BridgeError('SESSION_CLOSED', 'Bridge session closed'));
    const ticket = this._abi.submit(this._session, Memory.allocUtf8String(JSON.stringify(request)));
    if (ticket === 0)
      return Promise.reject(
        new BridgeError('SUBMIT_REJECTED', 'Bridge unavailable or request/queue limit exceeded'),
      );
    return new Promise((resolve, reject) => {
      this._pending.set(ticket, {
        deadline: Date.now() + this._timeout,
        resolve: (value) => resolve(value as T),
        reject,
      });
      this._pollDelay = 1;
      this._schedulePoll(1);
    });
  }
}
