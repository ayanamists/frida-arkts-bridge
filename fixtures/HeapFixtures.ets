import { common } from '@kit.AbilityKit';
import { hidebug } from '@kit.PerformanceAnalysisKit';
import arktsBridge from 'libarktsbridge.so';

class FixtureBusinessError extends Error {
  code: number;
  constructor(code: number, message: string) {
    super(message);
    this.name = 'BusinessError';
    this.code = code;
  }
}

class HeapFixtureBase {
  fixtureKind(): string { return 'heap-fixture'; }
  describe(): string { return 'base'; }
}

class HeapOnlyEntity extends HeapFixtureBase {
  marker: string;
  labels: string[] = ['fixture'];
  note: string = 'x'.repeat(300);
  private value: number;
  private payload: Object | null = null;
  constructor(index: number) {
    super();
    this.marker = `arkts-heap-only-${index}`;
    this.value = index + 30;
  }
  get preview(): string { throw new Error('Inspect must not evaluate this getter'); }
  describe(): string { return `entity:${this.value}`; }
  private reveal(): number { return this.value; }
  private advance(amount: number): number { this.value += amount; return this.value; }
  private echoObject(other: HeapOnlyEntity): HeapOnlyEntity { return other; }
  private multiplier(factor: number): (value: number) => number {
    return (value: number): number => value * factor;
  }
  private async later(delay: number): Promise<HeapOnlyEntity> {
    await new Promise<void>(resolve => setTimeout(() => resolve(), delay));
    return this;
  }
  private async rejectLater(message: string): Promise<void> {
    await new Promise<void>(resolve => setTimeout(() => resolve(), 5));
    throw new Error(message);
  }
  private async withCallback(callback: (object: HeapOnlyEntity) => Promise<number>): Promise<number> {
    return await callback(this);
  }
}

class HeapSubEntity extends HeapOnlyEntity {
  tag: string;
  constructor(index: number, tag: string) {
    super(index);
    this.tag = tag;
  }
  describe(): string { return `sub:${this.tag}`; }
}

class CollidingService {
  private store: Map<string, string> = new Map<string, string>();
  constructor() {
    this.store.set('init', 'ready');
  }
  get(key: string): string { return this.store.get(key) ?? ''; }
  set(key: string, value: string): string {
    this.store.set(key, value);
    return `${key}=${value}`;
  }
  release(reason: string): string { return `arkts-release:${reason}`; }
  inspect(): string { return `arkts-inspect:${this.store.size}`; }
  invoke(label: string): string { return `arkts-invoke:${label}`; }
  create(name: string): string { return `arkts-create:${name}`; }
  wait(ms: number): string { return `arkts-wait:${ms}`; }
  makeMap(): Map<string, string> { return this.store; }
}

class RichValueFixture {
  static echoNumber(value: number): number { return value; }
  static nextBigInt(value: bigint): bigint { return value + 1n; }
  static sumBytes(bytes: Uint8Array): number {
    let total = 0;
    for (let i = 0; i < bytes.length; i++) total += bytes[i];
    return total;
  }
  static makeBytes(size: number): Uint8Array {
    const out = new Uint8Array(size);
    for (let i = 0; i < size; i++) out[i] = i & 0xff;
    return out;
  }
  static readByteAt(bytes: Uint8Array, index: number): number { return bytes[index]; }
  static arrayBufferLength(buffer: ArrayBuffer): number { return buffer.byteLength; }
  static dateEpoch(value: Date): number { return value.getTime(); }
  static testRegExp(pattern: RegExp, text: string): boolean { return pattern.test(text); }
  static bigString(length: number): string { return 'Z'.repeat(length); }
  static returnVoid(): void {}
  static throwBusinessError(code: number, message: string): void {
    throw new FixtureBusinessError(code, message);
  }
  static async rejectBusinessError(code: number, message: string): Promise<void> {
    await new Promise<void>(resolve => setTimeout(() => resolve(), 5));
    throw new FixtureBusinessError(code, message);
  }
}

let objects: HeapOnlyEntity[] = [];
let subObjects: HeapSubEntity[] = [];
let snapshotterRegistered: boolean = false;
export class HeapFixtureControl {
  static allocate(count: number): number {
    if (count < 0 || count > 8 || !Number.isInteger(count)) throw new Error('Invalid heap fixture count');
    objects = [];
    for (let i = 0; i < count; i++) objects.push(new HeapOnlyEntity(i));
    return objects.length;
  }
  static allocateSub(count: number): number {
    if (count < 0 || count > 8 || !Number.isInteger(count)) throw new Error('Invalid heap sub fixture count');
    subObjects = [];
    for (let i = 0; i < count; i++) subObjects.push(new HeapSubEntity(100 + i, `sub-${i}`));
    return subObjects.length;
  }
  static clearSub(): number { subObjects = []; return subObjects.length; }
  static count(): number { return objects.length; }
  static clear(): number { objects = []; return objects.length; }
}

export function registerHeapFixtures(context: common.UIAbilityContext): void {
  if (snapshotterRegistered) return;
  arktsBridge.registerDiscoveryRoot('fixture.heapControl', HeapFixtureControl, 'static');
  const filesDir = context.getApplicationContext().filesDir;
  arktsBridge.registerHeapSnapshotter((name: string): string => {
    hidebug.dumpJsHeapData(name);
    return `${filesDir}/${name}.heapsnapshot`;
  });
  HeapFixtureControl.allocate(3);
  snapshotterRegistered = true;
}
