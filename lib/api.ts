import { ScriptCallback } from './callback.js';
import { Connection } from './connection.js';
import { BridgeError } from './errors.js';
import { HeapSnapshot } from './heap-snapshot.js';
import type { LiveHandle } from './live-object.js';
import { LiveObject } from './live-object.js';
import { findExport } from './native-abi.js';
import type {
  ChooseOptions,
  Handler,
  ModuleInfo,
  ModuleSelector,
  Pattern,
  Query,
  Selector,
  TypeInfo,
} from './protocol.js';
import type { ScopedFacade } from './scope.js';
import {
  createClassesProxy,
  normalizeChooseOptions,
  normalizeModuleSelector,
  normalizeTypeSelector,
  parseEnumerateClassesArg,
  parseEnumerateModulesArg,
} from './selectors.js';

const VERSION = '0.4.0';

let defaultConnection: Connection | undefined;

function getDefaultConnection() {
  if (defaultConnection && !defaultConnection._closed) return defaultConnection;
  defaultConnection = new Connection();
  return defaultConnection;
}

function isAvailable() {
  try {
    if (Process.codeSigningPolicy !== 'required') return false;
    const moduleName = 'libarktsbridge.so';
    const mod =
      typeof Process.findModuleByName === 'function'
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

function choose(selector: Selector, options?: ChooseOptions & { onMatch?: undefined }): Promise<LiveHandle[]>;
function choose(
  selector: Selector,
  options: ChooseOptions & Required<Pick<ChooseOptions, 'onMatch'>>,
): Promise<undefined>;
function choose(selector: Selector, optionsOrCallbacks?: ChooseOptions): Promise<LiveHandle[] | undefined>;
async function choose(selector: Selector, optionsOrCallbacks?: ChooseOptions) {
  normalizeTypeSelector(selector);
  normalizeChooseOptions(optionsOrCallbacks);
  return getDefaultConnection().choose(selector, optionsOrCallbacks);
}

function enumerateClasses(
  filter?: Pattern | (Query<TypeInfo> & { onMatch?: undefined }),
): Promise<TypeInfo[]>;
function enumerateClasses(
  filter: Query<TypeInfo> & Required<Pick<Query<TypeInfo>, 'onMatch'>>,
): Promise<undefined>;
function enumerateClasses(filterOrCallbacks?: Pattern | Query<TypeInfo>): Promise<TypeInfo[] | undefined>;
async function enumerateClasses(filterOrCallbacks?: Pattern | Query<TypeInfo>) {
  parseEnumerateClassesArg(filterOrCallbacks);
  return getDefaultConnection().enumerateClasses(filterOrCallbacks);
}

function enumerateModules(
  filter?: Pattern | (Query<ModuleInfo> & { onMatch?: undefined }),
): Promise<ModuleInfo[]>;
function enumerateModules(
  filter: Query<ModuleInfo> & Required<Pick<Query<ModuleInfo>, 'onMatch'>>,
): Promise<undefined>;
function enumerateModules(filterOrCallbacks?: Pattern | Query<ModuleInfo>): Promise<ModuleInfo[] | undefined>;
async function enumerateModules(filterOrCallbacks?: Pattern | Query<ModuleInfo>) {
  parseEnumerateModulesArg(filterOrCallbacks);
  return getDefaultConnection().enumerateModules(filterOrCallbacks);
}

const api = {
  version: VERSION,
  get available() {
    return isAvailable();
  },
  perform<T>(fn: (scope: ScopedFacade) => T) {
    return getDefaultConnection().perform(fn);
  },
  retain<T extends LiveObject | ScriptCallback>(object: T): T {
    if (object instanceof ScriptCallback) {
      object.$retain();
      return object;
    }
    if (object instanceof LiveObject) {
      object.$retain();
      return object;
    }
    throw new BridgeError('OBJECT_HANDLE_INVALID', 'Expected a live object or callback handle');
  },
  capabilities: () => getDefaultConnection().capabilities(),
  enumerateMethods: () => getDefaultConnection().enumerateMethods(),
  enumerateRoots: () => getDefaultConnection().enumerateRoots(),
  discoverMethods: (root: string) => getDefaultConnection().discoverMethods(root),
  invokeDiscovered: (method: string, args: unknown[] = []) =>
    getDefaultConnection().invokeDiscovered(method, args),
  releaseDiscovered: (method: string) => getDefaultConnection().releaseDiscovered(method),
  invoke: (method: string, args: unknown[] = []) => getDefaultConnection().invoke(method, args),
  takeHeapSnapshot: () => getDefaultConnection().takeHeapSnapshot(),
  enumerateClasses,
  enumerateTypes(filterOrCallbacks?: Pattern | Query<TypeInfo>) {
    return api.enumerateClasses(filterOrCallbacks);
  },
  enumerateModules,
  async module(selector: ModuleSelector) {
    normalizeModuleSelector(selector);
    return getDefaultConnection().module(selector);
  },
  classes: createClassesProxy((name): ReturnType<Connection['use']> => api.use(name)),
  async use(selector: Selector) {
    normalizeTypeSelector(selector);
    return getDefaultConnection().use(selector);
  },
  choose,
  global: () => getDefaultConnection().global(),
  callback: (handler: Handler) => getDefaultConnection().callback(handler),
  BridgeError,
  HeapSnapshot,
  LiveObject,
};

export default api;
