export interface MethodDescriptor {
  name: string;
  parameters: string[];
  returnType: string;
}
export const attach: () => void;
export const registerRoot: (name: string, receiver: Object, kind: string, methods: MethodDescriptor[]) => void;
export const registerHeapSnapshotter: (snapshotter: (name: string) => string) => void;
export const registerDiscoveryRoot: (name: string, receiver: Object, kind: string) => void;

export interface HeapTypeDescriptor {
  name: string;
  module: string;
  file: string;
}
export const registerHeapType: (type: HeapTypeDescriptor, constructor: Object) => void;
