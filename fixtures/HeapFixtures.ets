import { common } from '@kit.AbilityKit';
import { hidebug } from '@kit.PerformanceAnalysisKit';
import arktsBridge from 'libarktsbridge.so';

class HeapFixtureBase {
  fixtureKind(): string { return 'heap-fixture'; }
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

let objects: HeapOnlyEntity[] = [];
let snapshotterRegistered: boolean = false;
export class HeapFixtureControl {
  static allocate(count: number): number {
    if (count < 0 || count > 8 || !Number.isInteger(count)) throw new Error('Invalid heap fixture count');
    objects = [];
    for (let i = 0; i < count; i++) objects.push(new HeapOnlyEntity(i));
    return objects.length;
  }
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
