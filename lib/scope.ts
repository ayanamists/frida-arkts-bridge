import type { ScriptCallback } from './callback.js';
import type { Connection } from './connection.js';
import type { LiveHandle, LiveObject } from './live-object.js';
import type {
  ChooseOptions,
  Handler,
  ModuleInfo,
  ModuleSelector,
  Pattern,
  Query,
  Selector,
  SnapshotMetadata,
  TypeInfo,
} from './protocol.js';
import { createClassesProxy } from './selectors.js';

export class HandleScope {
  _bridge: Connection;
  _handles: Set<LiveObject>;
  _callbacks: Set<ScriptCallback>;
  _disposed: boolean;

  constructor(bridge: Connection) {
    this._bridge = bridge;
    this._handles = new Set();
    this._callbacks = new Set();
    this._disposed = false;
  }
  trackHandle(handle: LiveObject) {
    if (!this._disposed && !handle._released) {
      this._handles.add(handle);
      handle._scope = this;
    }
  }
  untrackHandle(handle: LiveObject) {
    this._handles.delete(handle);
    if (handle._scope === this) handle._scope = null;
  }
  trackCallback(cb: ScriptCallback) {
    if (!this._disposed && !cb._released) {
      this._callbacks.add(cb);
      cb._scope = this;
    }
  }
  untrackCallback(cb: ScriptCallback) {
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
        try {
          await cb.release();
        } catch (_) {
          /* session or callback already closed */
        }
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

export class ScopedFacade {
  _bridge: Connection;
  _scope: HandleScope;
  classes;

  constructor(bridge: Connection, scope: HandleScope) {
    this._bridge = bridge;
    this._scope = scope;
    this.classes = createClassesProxy((name) => this._bridge._use(name, this._scope));
  }
  get lastExecution() {
    return this._bridge.lastExecution;
  }
  capabilities() {
    return this._bridge.capabilities();
  }
  enumerateMethods() {
    return this._bridge.enumerateMethods();
  }
  enumerateRoots() {
    return this._bridge.enumerateRoots();
  }
  discoverMethods(root: string) {
    return this._bridge.discoverMethods(root);
  }
  invokeDiscovered(method: string, args: unknown[] = []) {
    return this._bridge._invokeDiscovered(method, args, this._scope);
  }
  releaseDiscovered(method: string) {
    return this._bridge.releaseDiscovered(method);
  }
  invoke(method: string, args: unknown[] = []) {
    return this._bridge.invoke(method, args);
  }
  captureHeapSnapshot() {
    return this._bridge.captureHeapSnapshot();
  }
  readHeapChunk(snapshot: number, offset: number) {
    return this._bridge.readHeapChunk(snapshot, offset);
  }
  releaseHeapSnapshot(snapshot: number) {
    return this._bridge.releaseHeapSnapshot(snapshot);
  }
  loadHeapSnapshot(metadata: SnapshotMetadata) {
    return this._bridge.loadHeapSnapshot(metadata);
  }
  takeHeapSnapshot() {
    return this._bridge.takeHeapSnapshot();
  }
  enumerateClasses(filter?: Pattern | (Query<TypeInfo> & { onMatch?: undefined })): Promise<TypeInfo[]>;
  enumerateClasses(filter: Query<TypeInfo> & Required<Pick<Query<TypeInfo>, 'onMatch'>>): Promise<undefined>;
  enumerateClasses(filter?: Pattern | Query<TypeInfo>): Promise<TypeInfo[] | undefined>;
  enumerateClasses(filter?: Pattern | Query<TypeInfo>) {
    return this._bridge.enumerateClasses(filter);
  }
  enumerateTypes: Connection['enumerateClasses'] = this.enumerateClasses.bind(this);
  enumerateModules(filter?: Pattern | (Query<ModuleInfo> & { onMatch?: undefined })): Promise<ModuleInfo[]>;
  enumerateModules(
    filter: Query<ModuleInfo> & Required<Pick<Query<ModuleInfo>, 'onMatch'>>,
  ): Promise<undefined>;
  enumerateModules(filter?: Pattern | Query<ModuleInfo>): Promise<ModuleInfo[] | undefined>;
  enumerateModules(filter?: Pattern | Query<ModuleInfo>) {
    return this._bridge.enumerateModules(filter);
  }
  module(selector: ModuleSelector) {
    return this._bridge._module(selector, this._scope);
  }
  use(selector: Selector) {
    return this._bridge._use(selector, this._scope);
  }
  choose(selector: Selector, options?: ChooseOptions & { onMatch?: undefined }): Promise<LiveHandle[]>;
  choose(
    selector: Selector,
    options: ChooseOptions & Required<Pick<ChooseOptions, 'onMatch'>>,
  ): Promise<undefined>;
  choose(selector: Selector, options?: ChooseOptions): Promise<LiveHandle[] | undefined>;
  choose(selector: Selector, options?: ChooseOptions) {
    return this._bridge._choose(selector, options, this._scope);
  }
  global() {
    return this._bridge._global(this._scope);
  }
  callback(handler: Handler) {
    return this._bridge._callback(handler, this._scope);
  }
  retain<T extends LiveObject | ScriptCallback>(object: T) {
    return this._bridge.retain(object);
  }
  perform<T>(fn: (scope: ScopedFacade) => T): Promise<Awaited<T>> {
    return this._bridge.perform(fn);
  }
}
