import type { Connection } from './connection.js';
import type { HandleScope } from './scope.js';
export class ScriptCallback {
  _bridge: Connection;
  _id: number;
  _scope: HandleScope | null;
  _released: boolean;

  constructor(bridge: Connection, id: number, scope: HandleScope | null = null) {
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
  $release() {
    return this.release();
  }
}
