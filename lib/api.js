import { BridgeError } from './errors.js';
import { normalizeTypeSelector, normalizeModuleSelector, createClassesProxy, normalizeChooseOptions, parseEnumerateClassesArg, parseEnumerateModulesArg } from './selectors.js';
import { findExport } from './native-abi.js';
import { LiveObject } from './live-object.js';
import { ScriptCallback } from './callback.js';
import { HeapSnapshot } from './heap-snapshot.js';
import { Connection } from './connection.js';

const VERSION = '0.4.0';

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

export default api;
