export class Counter {
  private value: number = 40;

  read(): number {
    return this.value;
  }

  add(delta: number): number {
    this.value += delta;
    return this.value;
  }
}

export const counter: Counter = new Counter();
