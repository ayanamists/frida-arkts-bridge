import { readFileSync } from 'node:fs';
import vm from 'node:vm';
import type api from '../lib/api.js';
import type { Request } from '../lib/protocol.js';
export function createHarness(
  respond: (
    request: Request,
    sequence: number,
  ) =>
    | { ok: true; result: unknown }
    | {
        ok: false;
        error: { code: string; message: string; arktsName?: string; arktsCode?: string; arktsStack?: string };
      },
  options: { pendingCallbacks?: number; ready?: number; policy?: string; missingModule?: boolean } = {},
) {
  const calls: { session: number; request: Request }[] = [];
  const replies: string[] = [];
  const releasedObjects: { session: number; id: number }[] = [];
  const closedSessions: number[] = [];
  const weakCallbacks = new Map<number, () => void>();
  let nextWeak = 1;
  let sessions = 0;
  let pendingCallbacks = options.pendingCallbacks ?? 0;
  let ready = options.ready ?? 1;
  const abi = {
    ready: () => ready,
    pending_callbacks: () => pendingCallbacks,
    release_object(session: number, id: number) {
      releasedObjects.push({ session, id });
      return 1;
    },
    open: () => ++sessions,
    submit(session: number, input: string) {
      const request = JSON.parse(input);
      calls.push({ session, request });
      replies.push(JSON.stringify(respond(request, calls.length)));
      return calls.length;
    },
    read(_session: number, ticket: number, buffer: { value: string } | null) {
      const reply = replies[ticket - 1];
      if (buffer !== null) buffer.value = reply;
      return reply.length + 1;
    },
    release() {},
    close(session: number) {
      closedSessions.push(session);
    },
  };
  const mod = {
    getExportByName: (name: string) => name.replace('frida_arkts_bridge_', ''),
    findExportByName: (name: string) => {
      const key = name.replace('frida_arkts_bridge_', '');
      return Object.hasOwn(abi, key) ? key : null;
    },
  };
  const context = {
    Process: {
      codeSigningPolicy: options.policy ?? 'required',
      getModuleByName: () => {
        if (options.missingModule) throw new Error('missing');
        return mod;
      },
      findModuleByName: () => (options.missingModule ? null : mod),
    },
    // Frida scripts construct NativeFunction with new.
    NativeFunction: function MockNativeFunction(name: keyof typeof abi) {
      return abi[name];
    },
    Memory: {
      allocUtf8String: (value: string) => value,
      alloc: () => ({
        value: '',
        readUtf8String() {
          return this.value;
        },
      }),
    },
    Script: {
      bindWeak(_target: object, cb: () => void) {
        const id = nextWeak++;
        weakCallbacks.set(id, cb);
        return id;
      },
      unbindWeak(id: number) {
        const cb = weakCallbacks.get(id);
        weakCallbacks.delete(id);
        // Frida's Script.unbindWeak invokes the callback immediately.
        if (cb) cb();
      },
    },
    NULL: null,
    setTimeout,
    clearTimeout,
    setInterval,
    clearInterval,
  };
  vm.runInNewContext(readFileSync(new URL('../build/index.js', import.meta.url), 'utf8'), context);
  return {
    ArkTS: (context as typeof context & { ArkTS: typeof api }).ArkTS,
    calls,
    releasedObjects,
    closedSessions,
    weakCallbacks,
    setPendingCallbacks(n: number) {
      pendingCallbacks = n;
    },
    setReady(n: number) {
      ready = n;
    },
    get sessions() {
      return sessions;
    },
  };
}
