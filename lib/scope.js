import { createClassesProxy } from './selectors.js';

export class HandleScope {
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

export class ScopedFacade {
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
