import type { LiveObject } from './live-object.js';

export type Scalar = string | number | boolean | null;
export type WireValue =
  | Scalar
  | { $arkts: 'undefined' }
  | { $arkts: 'reference' | 'callback'; id: number }
  | { $arkts: 'bigint' | 'number'; value: string }
  | { $arkts: 'bytes'; view: string; base64: string }
  | { $arkts: 'date'; ms: number | 'NaN' }
  | { $arkts: 'regexp'; source: string; flags: string }
  | { $arkts: 'array'; items: WireValue[] }
  | { $arkts: 'record'; items: [string, WireValue][] };
export interface TypeInfo {
  name: string;
  module?: string;
  file?: string;
  recordName?: string;
  source?: string;
}
export type Selector = string | TypeInfo;
export interface ModuleInfo {
  recordName: string;
  module?: string;
  file?: string;
}
export type ModuleSelector = string | (Partial<ModuleInfo> & { query?: string });
export type Pattern = string | RegExp;
export interface Visit<T> {
  onMatch?: (value: T) => unknown;
  onComplete?: () => unknown;
}
export type Query<T> = Visit<T> & {
  name?: Pattern;
  module?: Pattern;
  file?: Pattern;
  recordName?: Pattern;
  source?: 'all' | 'registered' | 'runtime';
};
export type ChooseOptions = Visit<LiveObject> & { limit?: number; subclasses?: boolean };
export interface SnapshotMetadata {
  id: number;
  byteSize: number;
}
export interface MethodInfo {
  id: string;
  name: string;
  root: string;
  kind: string;
  source: string;
  parameters: string[];
  returnType: string;
}
export interface Execution {
  registrationThread: number;
  executionThread: number;
  originThread: number;
}
export interface CallbackEvent {
  id: number;
  callback: number;
  arguments: unknown[];
}
export type Handler = (...args: unknown[]) => unknown;
export type InspectOptions = {
  ownOnly?: boolean;
  offset?: number;
  limit?: number;
  maxStringBytes?: number;
  maxDepth?: number;
};
export type DumpOptions = { depth?: number; maxKeys?: number; maxItems?: number; maxStringBytes?: number };
interface CallFieldsByOperation {
  'invoke.discovered': { method: string };
  'heap.object.invoke': { method: string; object: number; awaitResult?: boolean };
  'heap.object.invokeSuper': { method: string; object: number; awaitResult?: boolean; depth?: number };
  'heap.object.call': { object: number; awaitResult?: boolean; thisArg?: WireValue };
  'heap.object.construct': { object: number };
}
export type CallOperation = keyof CallFieldsByOperation;
export type CallFields<K extends CallOperation> = CallFieldsByOperation[K];
type CallRequest = {
  [K in CallOperation]: { operation: K; arguments: WireValue[] } & CallFields<K>;
}[CallOperation];
type ObjectRequest<T extends string> = { operation: T; object: number };
export type Request =
  | {
      operation:
        | 'capabilities'
        | 'methods'
        | 'roots'
        | 'heap.capture'
        | 'global.get'
        | 'vm.modules'
        | 'callback.take';
    }
  | { operation: 'discover'; root: string }
  | { operation: 'invoke'; method: string; arguments: unknown[] }
  | CallRequest
  | { operation: 'discovery.release'; method: string }
  | { operation: 'heap.read'; snapshot: number; offset: number }
  | { operation: 'heap.release'; snapshot: number }
  | { operation: 'heap.choose'; selector: TypeInfo; subclasses?: boolean; limit?: number }
  | { operation: 'heap.types'; source?: string }
  | { operation: 'heap.type.use'; selector: TypeInfo }
  | { operation: 'vm.module.exports'; selector: ModuleSelector }
  | { operation: 'callback.register' | 'callback.release'; id: number }
  | { operation: 'callback.resolve'; id: number; value: WireValue }
  | { operation: 'callback.reject'; id: number; message: string }
  | { operation: 'heap.object.releaseMany'; objects: number[] }
  | ObjectRequest<
      'heap.object.release' | 'heap.object.toString' | 'heap.object.wait' | 'heap.object.discover'
    >
  | (ObjectRequest<'heap.object.inspect'> & InspectOptions)
  | (ObjectRequest<'heap.object.dump'> & DumpOptions)
  | (ObjectRequest<'heap.object.has' | 'heap.object.get' | 'heap.object.delete'> & {
      property: string;
      ownOnly?: boolean;
    })
  | (ObjectRequest<'heap.object.set'> & { property: string; value: WireValue })
  | (ObjectRequest<'heap.object.same'> & { other: number })
  | (ObjectRequest<'heap.object.instanceOf'> & ({ other: number } | { selector: TypeInfo }))
  | (ObjectRequest<'heap.object.keys'> & { enumerableOnly?: boolean })
  | (ObjectRequest<'heap.object.items'> & { offset: number; limit: number })
  | (ObjectRequest<'heap.object.bytes'> & { offset: number; length?: number })
  | (ObjectRequest<'heap.object.writeBytes'> & { offset: number; base64: string });

export interface Capabilities {
  version: string;
  coverage: string;
  transport: string;
  observation: boolean;
  objectInteraction: boolean;
  typeCatalog: boolean;
  runtimeClassDiscovery: boolean;
  runtimeModuleDiscovery: boolean;
  runtimeModuleExports: boolean;
  asynchronousResults: boolean;
  callbacks: boolean;
  subclassChoose: boolean;
  binaryMarshaling: boolean;
  structuredErrors: boolean;
  registeredCallbacks: number;
  pendingCallbacks: number;
  nonPublicDiscovery: boolean;
  discoveryCoverage: string;
  privateSlotDiscovery: boolean;
  heapSnapshots: boolean;
  heapScope: string;
  liveHeapChoose: boolean;
  registeredHeapTypes: number;
  liveObjectHandles: number;
  activeSnapshots: number;
  discoveredMethodHandles: number;
  maxRequestBytes: number;
  maxPendingRequests: number;
  activeSessions: number;
  pendingRequests: number;
}
export interface DiscoveredMethod extends Omit<MethodInfo, 'parameters' | 'returnType'> {
  declaringDepth: number;
  parameters: null;
  returnType: null;
}
export interface Discovery {
  methods: DiscoveredMethod[];
  truncated: boolean;
  coverage: string;
  skippedAccessors: number;
}
export interface Inspection {
  className: string;
  truncated: boolean;
  members: {
    name: string;
    kind: string;
    declaringDepth: number;
    valueType?: string;
    value?: Scalar;
    valueOmitted?: boolean;
    getter?: boolean;
    setter?: boolean;
  }[];
}
