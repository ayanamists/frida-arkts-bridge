import { Labelled } from './CatalogInterface';

class SameName implements Labelled {
  private prefix: string;
  constructor(prefix: string) { this.prefix = prefix; }
  label(): string { return 'B:' + this.prefix; }
}
