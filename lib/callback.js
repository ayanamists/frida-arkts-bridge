export class ScriptCallback {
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
