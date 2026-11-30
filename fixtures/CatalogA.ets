import { Labelled } from './CatalogInterface';

class CatalogBase implements Labelled {
  label(): string { return 'base'; }
}

class SameName extends CatalogBase implements Labelled {
  private prefix: string;
  constructor(prefix: string) {
    super();
    this.prefix = prefix;
  }
  label(): string { return 'A:' + this.prefix; }
  private static origin(): string { return 'catalog-a'; }
  private dispatch(target: Labelled): string { return target.label(); }
  private keep<T>(value: T): T { return value; }
  format(value: number): string;
  format(value: string): string;
  format(value: number | string): string { return typeof value + ':' + value; }
}
