import type { SnapshotMetadata } from './protocol.js';

interface SnapshotData {
  snapshot: {
    node_count: number;
    edge_count: number;
    meta: { node_fields: string[]; edge_fields: string[]; node_types: string[][]; edge_types: string[][] };
  };
  nodes: number[];
  edges: number[];
  strings: string[];
}

import { BridgeError } from './errors.js';

export class HeapSnapshot {
  metadata;
  _nodes;
  _edges;
  _strings: string[];
  _nodeTypes: string[];
  _edgeTypes: string[];
  _nw;
  _ew;
  _nf: Record<string, number>;
  _ef: Record<string, number>;
  nodeCount;
  edgeCount;
  _edgeOffsets;

  constructor(metadata: SnapshotMetadata, data: SnapshotData) {
    const fail = (message: string) => {
      throw new BridgeError('SNAPSHOT_FORMAT', message);
    };
    const header = data?.snapshot;
    const meta = header?.meta;
    if (
      !meta ||
      !Array.isArray(data.nodes) ||
      !Array.isArray(data.edges) ||
      !Array.isArray(data.strings) ||
      !Array.isArray(meta.node_fields) ||
      !Array.isArray(meta.edge_fields) ||
      !Array.isArray(meta.node_types) ||
      !Array.isArray(meta.edge_types) ||
      !Array.isArray(meta.node_types[0]) ||
      !Array.isArray(meta.edge_types[0])
    )
      fail('Missing heap snapshot schema');
    this.metadata = metadata;
    this._nodes = data.nodes;
    this._edges = data.edges;
    this._strings = data.strings;
    this._nodeTypes = meta.node_types[0];
    this._edgeTypes = meta.edge_types[0];
    this._nw = meta.node_fields.length;
    this._ew = meta.edge_fields.length;
    if (this._nw < 5 || this._nw > 32 || this._ew < 3 || this._ew > 16)
      fail('Unsupported snapshot field widths');
    if (
      new Set(meta.node_fields).size !== this._nw ||
      new Set(meta.edge_fields).size !== this._ew ||
      !this._nodeTypes.every((t) => typeof t === 'string') ||
      !this._edgeTypes.every((t) => typeof t === 'string')
    )
      fail('Invalid snapshot field or type table');
    this._nf = {};
    this._ef = {};
    for (const field of ['type', 'name', 'id', 'self_size', 'edge_count']) {
      const i = meta.node_fields.indexOf(field);
      if (i < 0) fail(`Missing node field ${field}`);
      this._nf[field] = i;
    }
    for (const field of ['type', 'name_or_index', 'to_node']) {
      const i = meta.edge_fields.indexOf(field);
      if (i < 0) fail(`Missing edge field ${field}`);
      this._ef[field] = i;
    }
    this.nodeCount = this._nodes.length / this._nw;
    this.edgeCount = this._edges.length / this._ew;
    if (
      !Number.isInteger(this.nodeCount) ||
      !Number.isInteger(this.edgeCount) ||
      this.nodeCount > 1000000 ||
      this.edgeCount > 4000000 ||
      header.node_count !== this.nodeCount ||
      header.edge_count !== this.edgeCount
    )
      fail('Inconsistent or excessive heap counts');
    if (!this._strings.every((value) => typeof value === 'string')) fail('Invalid string table');
    const valid = (value: number, limit: number) =>
      Number.isSafeInteger(value) && value >= 0 && value < limit;
    this._edgeOffsets = new Uint32Array(this.nodeCount + 1);
    let edgeOffset = 0;
    for (let index = 0; index < this.nodeCount; index++) {
      const offset = index * this._nw;
      const count = this._nodes[offset + this._nf.edge_count];
      if (
        !valid(this._nodes[offset + this._nf.type], this._nodeTypes.length) ||
        !valid(this._nodes[offset + this._nf.name], this._strings.length) ||
        !Number.isSafeInteger(this._nodes[offset + this._nf.id]) ||
        this._nodes[offset + this._nf.id] < 0 ||
        !Number.isSafeInteger(this._nodes[offset + this._nf.self_size]) ||
        this._nodes[offset + this._nf.self_size] < 0 ||
        !Number.isSafeInteger(count) ||
        count < 0 ||
        edgeOffset + count * this._ew > this._edges.length
      )
        fail('Invalid heap node or edge count');
      this._edgeOffsets[index] = edgeOffset;
      edgeOffset += count * this._ew;
    }
    this._edgeOffsets[this.nodeCount] = edgeOffset;
    if (edgeOffset !== this._edges.length) fail('Heap edge totals do not match');
    for (let offset = 0; offset < this._edges.length; offset += this._ew) {
      const type = this._edges[offset + this._ef.type];
      const name = this._edges[offset + this._ef.name_or_index];
      const target = this._edges[offset + this._ef.to_node];
      if (
        !valid(type, this._edgeTypes.length) ||
        !valid(target, this._nodes.length) ||
        target % this._nw !== 0
      )
        fail('Invalid or misaligned heap edge');
      const kind = this._edgeTypes[type];
      if (kind === 'element' || kind === 'hidden') {
        if (!Number.isSafeInteger(name) || name < 0) fail('Invalid indexed edge');
      } else if (!valid(name, this._strings.length)) fail('Invalid edge name');
    }
  }
  _node(index: number) {
    const offset = index * this._nw;
    return {
      snapshot: this.metadata.id,
      index,
      id: this._nodes[offset + this._nf.id],
      type: this._nodeTypes[this._nodes[offset + this._nf.type]],
      name: this._strings[this._nodes[offset + this._nf.name]],
      selfSize: this._nodes[offset + this._nf.self_size],
      edgeCount: this._nodes[offset + this._nf.edge_count],
      liveObjectHandle: false,
    };
  }
  _className(name: string) {
    const hash = name.lastIndexOf('#');
    const short = hash < 0 ? name : name.slice(hash + 1);
    return short.replace(/\(line:.*$/, '').replace(/\[[^\]]*\]$/, '');
  }
  properties(node: { snapshot: number; index: number; id: number }, limit = 128) {
    if (
      !node ||
      node.snapshot !== this.metadata.id ||
      !Number.isInteger(node.index) ||
      node.index < 0 ||
      node.index >= this.nodeCount ||
      this._node(node.index).id !== node.id
    )
      throw new BridgeError('SNAPSHOT_NODE_INVALID', 'Node does not belong to this snapshot');
    if (!Number.isInteger(limit) || limit < 0 || limit > 1024)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Property limit must be between 0 and 1024');
    const result = [];
    for (
      let offset = this._edgeOffsets[node.index];
      offset < this._edgeOffsets[node.index + 1] && result.length < limit;
      offset += this._ew
    ) {
      const type = this._edgeTypes[this._edges[offset + this._ef.type]];
      const name = this._edges[offset + this._ef.name_or_index];
      result.push({
        name: type === 'element' || type === 'hidden' ? name : this._strings[name],
        edgeType: type,
        target: this._node(this._edges[offset + this._ef.to_node] / this._nw),
      });
    }
    return result;
  }
  findObjects(options: { limit?: number; name?: string; className?: string; ownProperty?: string } = {}) {
    const limit = options.limit === undefined ? 100 : options.limit;
    if (!Number.isInteger(limit) || limit < 1 || limit > 1000)
      throw new BridgeError('ARGUMENT_MISMATCH', 'Object limit must be between 1 and 1000');
    for (const key of ['className', 'name', 'ownProperty'] as const)
      if (options[key] !== undefined && typeof options[key] !== 'string')
        throw new BridgeError('ARGUMENT_MISMATCH', `${key} must be a string`);
    const result = [];
    for (let index = 0; index < this.nodeCount && result.length < limit; index++) {
      const offset = index * this._nw;
      if (this._nodeTypes[this._nodes[offset + this._nf.type]] !== 'object') continue;
      const name = this._strings[this._nodes[offset + this._nf.name]];
      if (options.name !== undefined && name !== options.name) continue;
      if (options.className !== undefined && this._className(name) !== options.className) continue;
      const node = this._node(index);
      if (options.ownProperty !== undefined) {
        let found = false;
        for (let e = this._edgeOffsets[index]; e < this._edgeOffsets[index + 1]; e += this._ew)
          if (
            this._edgeTypes[this._edges[e + this._ef.type]] === 'property' &&
            this._strings[this._edges[e + this._ef.name_or_index]] === options.ownProperty
          ) {
            found = true;
            break;
          }
        if (!found) continue;
      }
      result.push(node);
    }
    return result;
  }
  findFunctions(options: { nameIncludes?: string; limit?: number } = {}) {
    const limit = options.limit === undefined ? 100 : options.limit;
    if (
      !Number.isInteger(limit) ||
      limit < 1 ||
      limit > 1000 ||
      (options.nameIncludes !== undefined && typeof options.nameIncludes !== 'string')
    )
      throw new BridgeError('ARGUMENT_MISMATCH', 'Invalid function query or limit');
    const result = [];
    for (let index = 0; index < this.nodeCount && result.length < limit; index++) {
      const offset = index * this._nw;
      if (this._nodeTypes[this._nodes[offset + this._nf.type]] !== 'closure') continue;
      const name = this._strings[this._nodes[offset + this._nf.name]];
      if (options.nameIncludes !== undefined && !name.includes(options.nameIncludes)) continue;
      result.push(this._node(index));
    }
    return result;
  }
}
