import { objectTag } from './binary.js';
import { BridgeError } from './errors.js';
import type {
  ChooseOptions,
  ModuleInfo,
  ModuleSelector,
  Pattern,
  Query,
  Selector,
  TypeInfo,
} from './protocol.js';

export function normalizeTypeSelector(selector: Selector) {
  if (typeof selector === 'string') selector = { name: selector };
  if (selector === null || typeof selector !== 'object' || Array.isArray(selector))
    throw new BridgeError(
      'ARGUMENT_MISMATCH',
      'Expected a class name or a { name, module?, file?, recordName? } selector',
    );

  for (const key of Object.keys(selector)) {
    if (key !== 'name' && key !== 'module' && key !== 'file' && key !== 'recordName' && key !== 'source')
      throw new BridgeError('ARGUMENT_MISMATCH', `Unknown type selector field: ${key}`);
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
  const out: TypeInfo = { name };
  if (module !== undefined) out.module = module;
  if (file !== undefined) out.file = file;
  if (recordName !== undefined) out.recordName = recordName;
  return out;
}

export function normalizeModuleSelector(selector: ModuleSelector) {
  if (typeof selector === 'string') {
    if (selector.trim().length === 0)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Module selector must be a non-empty string');
    return { query: selector };
  }
  if (selector === null || typeof selector !== 'object' || Array.isArray(selector))
    throw new BridgeError(
      'ARGUMENT_MISMATCH',
      'Expected a module name/path or { recordName?, module?, file?, query? } selector',
    );
  for (const key of Object.keys(selector)) {
    if (key !== 'query' && key !== 'recordName' && key !== 'module' && key !== 'file')
      throw new BridgeError('ARGUMENT_MISMATCH', `Unknown module selector field: ${key}`);
  }
  const out: Exclude<ModuleSelector, string> = {};
  for (const key of ['query', 'recordName', 'module', 'file'] as const) {
    if (selector[key] !== undefined) {
      if (typeof selector[key] !== 'string' || selector[key].trim().length === 0)
        throw new BridgeError('ARGUMENT_MISMATCH', `Module selector ${key} must be a non-empty string`);
      out[key] = selector[key];
    }
  }
  if (Object.keys(out).length === 0)
    throw new BridgeError(
      'ARGUMENT_MISMATCH',
      'Module selector must specify query, recordName, module, or file',
    );
  return out;
}

export function createClassesProxy<T>(useFn: (name: string) => T): Record<string, T> {
  return new Proxy(Object.create(null), {
    get(_, name) {
      if (typeof name !== 'string' || name === 'then' || name === 'toJSON' || name === 'inspect')
        return undefined;
      return useFn(name);
    },
  });
}

export function normalizeChooseOptions(options?: ChooseOptions): ChooseOptions {
  if (options === undefined) return {};
  if (options === null || typeof options !== 'object' || Array.isArray(options))
    throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a choose options/callbacks object');
  for (const key of Object.keys(options)) {
    if (!['subclasses', 'limit', 'onMatch', 'onComplete'].includes(key))
      throw new BridgeError('ARGUMENT_MISMATCH', `Unknown choose option: ${key}`);
  }
  if (options.subclasses !== undefined && typeof options.subclasses !== 'boolean')
    throw new BridgeError('ARGUMENT_MISMATCH', 'choose subclasses option must be a boolean');
  if (
    options.limit !== undefined &&
    (!Number.isInteger(options.limit) || options.limit < 1 || options.limit > 16384)
  )
    throw new BridgeError('ARGUMENT_MISMATCH', 'choose limit must be an integer between 1 and 16384');
  if (options.onMatch !== undefined && typeof options.onMatch !== 'function')
    throw new BridgeError('ARGUMENT_MISMATCH', 'choose onMatch must be a function');
  if (options.onComplete !== undefined && typeof options.onComplete !== 'function')
    throw new BridgeError('ARGUMENT_MISMATCH', 'choose onComplete must be a function');
  if (options.onComplete !== undefined && options.onMatch === undefined)
    throw new BridgeError('ARGUMENT_MISMATCH', 'choose onComplete requires onMatch');
  return options;
}

export function matchPattern(value: string | undefined, pattern?: Pattern) {
  if (pattern === undefined) return true;
  if (typeof value !== 'string') return false;
  if (pattern instanceof RegExp || objectTag(pattern) === '[object RegExp]')
    return (pattern as RegExp).test(value);
  if (typeof pattern !== 'string')
    throw new BridgeError('ARGUMENT_MISMATCH', 'Filter pattern must be a string or RegExp');
  if (!pattern.includes('*') && !pattern.includes('?')) return value === pattern;
  const escaped = pattern
    .replace(/[.+^${}()|[\]\\]/g, '\\$&')
    .replace(/\*/g, '.*')
    .replace(/\?/g, '.');
  return new RegExp(`^${escaped}$`).test(value);
}

export function parseEnumerateClassesArg(filterOrCallbacks?: Pattern | Query<TypeInfo>) {
  if (filterOrCallbacks === undefined) return {};
  if (
    typeof filterOrCallbacks === 'string' ||
    filterOrCallbacks instanceof RegExp ||
    objectTag(filterOrCallbacks) === '[object RegExp]'
  ) {
    return { filter: { name: filterOrCallbacks as Pattern } };
  }
  if (filterOrCallbacks === null || typeof filterOrCallbacks !== 'object' || Array.isArray(filterOrCallbacks))
    throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a pattern, filter object, or callbacks object');
  for (const key of Object.keys(filterOrCallbacks)) {
    if (!['name', 'module', 'file', 'recordName', 'source', 'onMatch', 'onComplete'].includes(key))
      throw new BridgeError('ARGUMENT_MISMATCH', `Unknown enumerateClasses option: ${key}`);
  }
  const { onMatch, onComplete, source } = filterOrCallbacks;
  if (onMatch !== undefined && typeof onMatch !== 'function')
    throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onMatch must be a function');
  if (onComplete !== undefined && typeof onComplete !== 'function')
    throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onComplete must be a function');
  if (onComplete !== undefined && onMatch === undefined)
    throw new BridgeError('ARGUMENT_MISMATCH', 'enumerateClasses onComplete requires onMatch');
  if (source !== undefined && !['all', 'runtime', 'registered'].includes(source))
    throw new BridgeError(
      'ARGUMENT_MISMATCH',
      'enumerateClasses source must be "all", "runtime", or "registered"',
    );
  return {
    source,
    onMatch,
    onComplete,
    filter: {
      name: filterOrCallbacks.name,
      module: filterOrCallbacks.module,
      file: filterOrCallbacks.file,
      recordName: filterOrCallbacks.recordName,
    },
  };
}

export function parseEnumerateModulesArg(filterOrCallbacks?: Pattern | Query<ModuleInfo>) {
  if (filterOrCallbacks === undefined) return {};
  if (
    typeof filterOrCallbacks === 'string' ||
    filterOrCallbacks instanceof RegExp ||
    objectTag(filterOrCallbacks) === '[object RegExp]'
  ) {
    return { queryPattern: filterOrCallbacks as Pattern };
  }
  if (filterOrCallbacks === null || typeof filterOrCallbacks !== 'object' || Array.isArray(filterOrCallbacks))
    throw new BridgeError('ARGUMENT_MISMATCH', 'Expected a pattern, filter object, or callbacks object');
  for (const key of Object.keys(filterOrCallbacks)) {
    if (!['recordName', 'module', 'file', 'onMatch', 'onComplete'].includes(key))
      throw new BridgeError('ARGUMENT_MISMATCH', `Unknown enumerateModules option: ${key}`);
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
      file: filterOrCallbacks.file,
    },
  };
}
