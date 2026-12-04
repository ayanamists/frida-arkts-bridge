# frida-arkts-bridge

[Try the standalone HarmonyOS example](docs/quickstart.md) to select a live
ArkTS object, inspect its fields and call a method through embedded Frida Gadget.

This is an independent bridge layer. It does not add ArkTS runtime assumptions
to Gum, require Native Interceptor, or generate executable callbacks. Its first
target is the OHOS ARM64 Gadget with `code_signing: "required"` and QuickJS.

The bridge provides runtime property/prototype method discovery on known roots and
queries over real VM heap snapshots. Property-backed TypeScript/ArkTS private
and inherited methods can be discovered without adding them to the typed
method table. Unregistered heap objects and function metadata can be found in
snapshots. A compatible runtime can also return handles through `choose()`
for inspecting live objects and calling their methods. A prepared catalog
exposes constructors and their methods across App modules.

## Integration

Edit the TypeScript modules in `lib/`. Run `npm ci` to install the build tools,
then `npm run build` to generate `build/index.js` and the package declarations in `build/types/`. Both `npm test` and
`npm pack` build it automatically.

Run `npm run typecheck` for the bridge, device fixtures and Vitest suites.
Use `npm run lint` for Biome checks and `npm run format` to apply formatting.
In the HarmonyOS workspace on NixOS, run Biome inside the SDK shell, e.g.
`harmony -c "npm run lint"`.

Load `build/index.js` in a
Frida script running inside the App's embedded Gadget. The device-side
bridge is built with the OHOS Native SDK and packaged with that App.

Build this directory with the App's OHOS Native CMake toolchain, e.g. using
`add_subdirectory`, and package `libarktsbridge.so`. The `types/` directory is an
OHPM local native-module type package named `libarktsbridge.so`.

On the desired ArkTS thread, before loading Gadget, import the native module
and register roots. The same generic registration and invocation code handles
every method; descriptors provide the call signatures, not business wrappers.

```ts
import bridge from 'libarktsbridge.so';

class Calculator {
  static add(a: number, b: number): number { return a + b; }
}

bridge.registerRoot('app.calculator', Calculator, 'static', [
  { name: 'add', parameters: ['number', 'number'], returnType: 'number' }
]);
```

For instance methods, pass an object and the kind `instance`. For static
methods, pass its class and the kind `static`. A root identity is unique within
the current registering environment. Invalid or duplicate registrations throw
before publishing any method from that root. Registration retains the receiver
until environment teardown; script disposal releases transport sessions, not
registered App roots.

Load `build/index.js` into a Frida script, or bundle its CommonJS export. Then:

```js
const methods = await ArkTS.enumerateMethods();
const target = methods.find(m => m.root === 'app.calculator' && m.name === 'add');
const value = await ArkTS.invoke(target.id, [20, 22]); // 42
```

Use an async function or RPC export for this snippet. Method identities include
the registered root, property name and parameter types, such as
`app.calculator::add(number,number)`. Metadata includes `kind`, `returnType` and
the explicit discovery source `app-registration`.

## Runtime method discovery

`registerDiscoveryRoot(name, receiver, kind)` registers a class or object as an
anchor without any method list. Typed roots registered with `registerRoot`
are also available. `$global` is the registering NAPI environment's global
object, not an index of every module or VM in the process.

```js
const roots = await ArkTS.enumerateRoots();
const discovered = await ArkTS.discoverMethods('app.calculator');
const method = discovered.methods.find(m => m.name === 'somePrivateMethod');
const result = await ArkTS.invokeDiscovered(method.id, [42]);
await ArkTS.releaseDiscovered(method.id);
```

Discovery uses all own string property names and property descriptors on the
root and its prototype chain, including non-enumerable methods. Ordinary
getters and setters are skipped; Proxy traps may still run. Object.prototype
and Function.prototype are excluded. `$global` is inspected only at its own
level. Each result reports declaring depth, source
`runtime-property-descriptor`, and null signatures: the bridge does not infer
parameter or return types from function names or `Function.length`.

Property-backed private methods and inherited implementations are callable,
including selecting a base implementation explicitly. ECMAScript private
slots, lexical closures outside known roots, complete module discovery,
default/rest/overload typing and complex values are not covered. Calls accept
the same scalar transport types as before, while the actual target runtime
determines their semantics; only the typed `invoke` API enforces declared
signatures. Object or Promise returns are explicitly rejected.

Discovered handles retain the receiver and the function observed at discovery
time; they do not follow a later property replacement. They belong to one
script and expire on release or script unload. Failed discovery
rolls back new references. Limits are eight prototype levels, 1,024 own keys
per level, 64 returned methods per call and 256 outstanding method handles.
Truncation is reported explicitly. Discoveries are not hooks.

## Real VM heap snapshots

On the registering ArkTS thread, configure a snapshot provider backed by an
actual runtime API. The demo uses the SDK's `hidebug.dumpJsHeapData`:

```ts
import { hidebug } from '@kit.PerformanceAnalysisKit';
const filesDir = context.getApplicationContext().filesDir;
bridge.registerHeapSnapshotter((name: string): string => {
  hidebug.dumpJsHeapData(name);
  return `${filesDir}/${name}.heapsnapshot`;
});
```

The provider is App-configured, synchronous, and must return the generated
file's full path. The native bridge validates its requested filename and App
ownership, opens the regular file without following a final symlink, and
unlinks it immediately. It retains a session-scoped read-only descriptor until
release or cleanup. This is not an arbitrary file-read API. Each file is
limited to 32 MiB, with at most four retained snapshots.

```js
const heap = await ArkTS.takeHeapSnapshot();
const objects = heap.findObjects({ className: 'SomeClass', ownProperty: 'field' });
const edges = heap.properties(objects[0]);
const functions = heap.findFunctions({ nameIncludes: 'SomeFile.ts#privateMethod(' });
```

`takeHeapSnapshot` streams and validates the JSON graph, releases the native
file automatically, and returns a JS metadata view. For lower-level streaming,
use `captureHeapSnapshot`, `readHeapChunk` and `releaseHeapSnapshot`. Capture
and full transfer can be expensive; the test connection uses a 20-second
per-request timeout. The view allows up to one million nodes and four million
edges and rejects malformed counts, names and edge offsets.

`findObjects` filters object-node labels, including prototypes. `className`
extracts the short Ark class label, so use the complete `name` to disambiguate
identically named classes from different modules. `ownProperty` can distinguish
the fixture instances from their prototype. Properties and functions are
snapshot graph metadata, not live ArkTS values or callable method handles.
The provider's environment determines the VM scope; workers and every VM in
the process are not implied. IDs belong to that capture and must never be
interpreted as memory addresses.

## Live instance selection

`ArkTS.available` checks synchronously whether the bridge library is loaded and
ready under `code_signing: "required"` without opening a session.

`ArkTS.choose('Foo')` and `ArkTS.choose({ name: 'Foo' })` submit the same type
selector. Each script initializes its bridge on first use.

`module` optionally narrows the selector to a HarmonyOS application module
such as `entry`. `file` optionally narrows it to the declaring source file.
Omitting `module` leaves it unfiltered within the selected ArkTS environment.

The App registers each queryable class and its declaring module and file
with `registerHeapType({ name, module, file }, Class)` (or calls `bridge.attach()`
to bind the environment for `ArkTS.global()` and root discovery). The bridge holds the
class prototype to resolve selectors. When a short name resolves to more than
one class, specify the module or file. On supported stock VMs, `choose()` matches
subclasses by default (`{ subclasses: true }`); pass `{ subclasses: false }` for
exact prototype matches only. Optional `{ limit }` caps returned matches, and
`{ onMatch, onComplete }` streams matches and releases unvisited handles immediately
when `onMatch` returns `'stop'`.

```js
await ArkTS.perform(async ark => {
  const objects = await ark.choose({ name: 'HeapOnlyEntity', module: 'entry' });
  for (const object of objects) {
    console.log(object.$className, (await object.$inspect()).members);
    console.log(await object.reveal());
  }
});
```

Each returned handle owns a strong NAPI reference. Call ArkTS methods directly
with `await object.method(arg)` — including names like `get`, `set`, `release`,
`inspect`, `invoke`, `create`, `call`, and `wait`. Bridge operations live under
the `$` prefix (`$inspect`, `$dump`, `$get`, `$set`, `$has`, `$delete`, `$keys`,
`$invoke`, `$invokeSuper`, `$super`, `$sameObject`, `$equals`, `$instanceOf`,
`$toString`, `$bytes`, `$writeBytes`, `$retain`, `$release`, `$discoverMethods`,
plus `$id`, `$kind`, `$className`, and `$byteLength`). Only JS protocol probes
(`then`, `toJSON`) and synchronous `toString()` stay unprefixed; use
`await object.$invoke('then')` or `await object.$toString()` to invoke those on
ArkTS.

`object.$inspect(options?)` returns `{ className, members, truncated }` for the
object's properties and custom prototypes, supporting `{ ownOnly, offset, limit,
maxStringBytes, maxDepth }`. Each member has `name`, `kind`, and `declaringDepth`
(0 = own property). Ordinary accessors report `getter`/`setter` flags without
evaluating them. `object.$dump(options?)` returns a bounded plain-JS snapshot of
own data fields in a single round-trip without evaluating getters.

Handles created inside `ArkTS.perform(async ark => { ... })` are batch-released
automatically when the scope exits unless preserved with `object.$retain()` or
`ArkTS.retain(object)`. Each handle also binds `Script.bindWeak` to queue
native reference cleanup on GC. Explicit `$release()` invalidates the handle
immediately; subsequent operations fail with `OBJECT_HANDLE_INVALID`.

On Mate 70 firmware `6.1.0.135(SP8C00E120R9P8)`, the App packages the
bridge as a Native library. The query runs on the registering ArkTS thread
and uses the system Ark heap profiler's suspend and resume protocol. The
runtime requests a safepoint from its other ArkTS threads, including
Workers. The bridge waits for pending heap work, walks the registering VM's
local heap, and roots matches before resuming the runtime. It creates the
result array and NAPI references after resuming. Time spent reaching a
safepoint and walking the heap varies with the App. The query has no fixed
pause budget and does not request a GC, so unreclaimed objects can match.

A bridge instance accepts one registering NAPI environment. ArkTS Workers
have separate VMs and ordinary objects in a Worker's local heap are queried
only through that Worker's environment. The current bridge rejects a second
environment with `WRONG_ENVIRONMENT`.

The [native compatibility layer](native/compat/ark_runtime.cpp) matches
loaded Ark and NAPI binaries to verified ABI profiles. Each entry in its
build table can reuse a profile when the private layout and entry points
have been verified on that binary pair. The walker takes the chosen profile
from this layer. Check `capabilities().liveHeapChoose` for availability.
An unrecognized build reports `LIVE_HEAP_CHOOSE_UNSUPPORTED` unless the
VM independently provides the opt-in `ArkTools.queryLiveObjects` builtin.

The heap test finds three instances held only in an ArkTS module array, with
no object registration in the bridge. After the array is cleared and the
runtime captures again, they disappear; the older view remains historical
data. It also finds the unregistered class's private function metadata. Raw
heap contents are not included in the acceptance report.

## Runtime class & module discovery and object values

On supported stock VMs (check `capabilities().runtimeClassDiscovery` and
`capabilities().runtimeModuleExports`), the bridge walks the ArkVM heap
directly—with **zero `registerHeapType` registration**—to discover all loaded
ArkTS `class`es, `@Component struct`s (including `@Entry` pages), ArkUI
framework classes (such as `ViewPU`), and loaded ES `SourceTextModule`s.
`ArkTS.enumerateClasses(filter?)` (alias `enumerateTypes`) lists the
deduplicated union of registered and runtime-discovered constructors by
`name`, `module`, `file`, `recordName`, and `source` (`'app-registration'` or
`'vm-runtime'`), with optional string/glob (`*`/`?`), `RegExp`,
`{ name?, module?, file?, recordName?, source?: 'all' | 'runtime' | 'registered' }`
filters, or `{ onMatch, onComplete }` streaming.

`ArkTS.use(selector)` and `ArkTS.classes.<Name>` resolve any loaded or
registered class with the same selector rules as `choose()` (supporting
`recordName` disambiguation and extension-insensitive `.ets` `file` matching).
`ArkTS.enumerateModules(filter?)` lists loaded ES modules (`{ recordName,
module?, file? }`), and `ArkTS.module(selector)` returns a live `LiveObject`
view of a module's exported bindings (local and indirect exports, including
`default` and `@ohos:` kits).

```js
await ArkTS.perform(async ark => {
  // Zero registration needed for loaded App & framework classes:
  const abilities = await ark.choose('EntryAbility');
  const pages = await ark.choose('Index');
  const EntryAbility = await ark.classes.EntryAbility;

  // Inspect loaded ES module exports directly:
  const taskMod = await ark.module('TaskStore');
  const TaskStore = await taskMod.$get('TaskStore');
  const tasks = await TaskStore.load();
  console.log(abilities.length, pages.length, EntryAbility.$className, await tasks.$get('length'));
});
```

`ArkTS.global()` returns a live handle to `globalThis`. A function handle exposes
static methods directly, `$new(...args)` (alias `$create`) runs the constructor,
and `$call(...args)` / `$apply(thisArg, args)` invoke the function.
`object.$super.method(...args)` (or `object.$invokeSuper(name, args, { depth? })`)
calls the superclass implementation on the current receiver.
`object.$discoverMethods()` returns session-scoped method IDs with declaring depth.

For environments without stock heap scanning, `tools/prepare-type-catalog.cjs`
remains available as an optional build-time fallback catalog.

```js
await ArkTS.perform(async ark => {
  const Task = await ark.use({ name: 'Task', module: 'entry' });
  const task = await Task.$new('example', 'Check M3A');
  await task.$set('completed', true);
  console.log(await task.$get('title'));
});
```

An object, array, binary buffer, or function returned by ArkTS is a reference
to the original value. Use `$get(name)` / `$set(name, value)` / `$has(name)` /
`$delete(name)` / `$keys()` for property access. Arrays return slices through
`$items(offset = 0, limit = 1024)`. Binary views (`ArrayBuffer`, `TypedArray`,
`DataView`) expose `$byteLength`, `$bytes(offset?, length?)`, and
`$writeBytes(data, offset?)`. Passing a handle back to its own session preserves
the referent. `$sameObject(other)` (alias `$equals`) compares referents in the
owning VM; `$instanceOf(target)` checks prototype ancestry.

Object-layer marshaling supports finite numbers, `NaN`, `Infinity`, `-Infinity`,
`-0`, `BigInt`, `Uint8Array` / `ArrayBuffer` / `TypedArray` / `DataView`, `Date`,
`RegExp`, `null`, `undefined`, live references, callbacks, plain arrays, and
plain records. Registered M2A signatures through `ArkTS.invoke(id, args)`
continue to enforce the declared scalar subset.

## Promises and callbacks

A method returning an ArkTS Promise normally waits for its settlement and
yields the resolved value. A rejection produces `ARKTS_REJECTION` with
its message and structured `arktsName`, `arktsCode`, and `arktsStack` fields
when present (including HarmonyOS `BusinessError.code`). With
`object.$invoke(name, args, { await: false })`, the result is a live Promise
handle: call `$wait()` to await settlement and `$release()` to drop it.

`await ArkTS.callback(fn)` creates an asynchronous Gadget callback for
use as an ArkTS argument. The ArkTS side invokes a precompiled NAPI function
that returns a Promise. A lightweight native pending-callback counter avoids
submitting idle `callback.take` requests to the UI thread when no callbacks are
queued. Live argument handles follow normal release rules. Releasing the
callback or closing the session invalidates it and rejects pending invocations.

## Call path and lifecycle

1. `NativeFunction` invokes a precompiled C export to submit a bounded JSON
   request, and immediately returns a ticket.
2. The native bridge queues a precompiled callback through
   `napi_call_threadsafe_function(..., napi_tsfn_nonblocking)`.
3. On the original ArkTS registration thread, the callback validates the
   signature, resolves the registered receiver and method property, and calls
   it with `napi_call_function`.
4. The response, including thread identities, is copied into ticket-owned
   storage. A Frida timer polls it and settles the JS Promise.

The Gadget thread never calls NAPI object APIs. No `NativeCallback`, libffi
closure, inline hook, LLDB bootstrap, or executable-memory allocation is used
by this layer. `lastExecution` exposes the submission, registration and
execution thread IDs for diagnostics.

On script unload, `Script.bindWeak` closes the native session and releases its tickets. Queued work whose
ticket has been released is skipped. A method that has already started cannot
be interrupted or rolled back, including after a timeout. NAPI environment
teardown invalidates sessions, releases receiver references and aborts the
queue. One registering environment is supported per process; workers and
replacement environments are not yet supported.

Discovered NAPI references and snapshot descriptors are reaped on the ArkTS
thread. Close queues a precompiled cleanup callback; no NAPI reference is
destroyed from the Gadget thread. Session invalidation itself is immediate.

## Types, errors and limits

Object-layer calls support finite numbers, `NaN`, `Infinity`, `-Infinity`, `-0`,
`BigInt`, strings (including Unicode and embedded NUL), booleans, `null`,
`undefined`, binary views (`ArrayBuffer`/`TypedArray`/`DataView`), `Date`,
`RegExp`, live references, callbacks, plain arrays, and plain records. Symbols
remain outside the value transport. M2A's typed `invoke(id, args)` continues to
enforce its declared scalar subset (`void` returns `null`).

ArkTS exceptions (`ARKTS_EXCEPTION`) and rejected Promises (`ARKTS_REJECTION`)
preserve structured `arktsName`, `arktsCode` (e.g. HarmonyOS `BusinessError.code`),
and `arktsStack` properties on `BridgeError` when available.

| Error code | Meaning |
| --- | --- |
| `METHOD_NOT_FOUND` | No registered method matches the requested identity |
| `ARGUMENT_MISMATCH` | Wrong argument count, type or unsupported value |
| `ARKTS_EXCEPTION` | The actual target method threw; its exception was cleared and reported |
| `RETURN_TYPE_MISMATCH` | Return value does not match the declared supported type |
| `SESSION_CLOSED` | The connection or ticket has been disposed |
| `SUBMIT_REJECTED` | Request/queue limit reached or native bridge unavailable |
| `TIMEOUT` | No response by the configured deadline; executing work cannot be interrupted |
| `SIZE_LIMIT` | The response or retained handle count exceeds the bridge limit |
| `ROOT_NOT_FOUND` | The requested discovery anchor is unavailable |
| `METHOD_HANDLE_INVALID` | Discovered method released or owned by another session |
| `UNSUPPORTED_RETURN_TYPE` | An ArkTS value is outside the supported transport |
| `ARKTS_REJECTION` | An awaited ArkTS Promise rejected |
| `CALLBACK_CLOSED` | The Gadget callback is released or its session ended |
| `SNAPSHOT_INVALID` | Snapshot released or owned by another session |
| `SNAPSHOT_FORMAT` | Invalid heap graph schema or references |
| `LIVE_HEAP_CHOOSE_UNSUPPORTED` | The VM has no enabled live heap query |
| `RUNTIME_DISCOVERY_UNSUPPORTED` | Stock VM runtime class/module discovery or export inspection is unavailable |
| `HEAP_TYPE_NOT_FOUND` | No loaded or registered class matches the selector |
| `AMBIGUOUS_HEAP_TYPE` | More than one class matches the selector |
| `MODULE_NOT_FOUND` | No loaded ES module matches the selector |
| `AMBIGUOUS_MODULE` | More than one loaded ES module matches the selector |
| `LIVE_HEAP_QUERY_FAILED` | The runtime rejected the query or returned an invalid match |
| `OBJECT_HANDLE_INVALID` | A live object handle has been released or belongs to another session |

The transport allows 64 sessions, 256 outstanding requests, 1024 registered
method descriptors, 4096 registered heap types, 32 parameters per call, and
4 MiB JSON requests/responses. The JS facade uses a single adaptive poller
(1–4 ms) per connection and defaults to a 5-second timeout. The bridge retains
up to 16384 live object handles across sessions and 512 registered callbacks.
`capabilities()` reports runtime feature availability and live resource counts.

The native C ABI is experimental: `ready() -> uint32`, `open() -> uint32`,
`submit(session, utf8_json) -> uint32`,
`read(session, ticket, buffer, capacity) -> int32`,
`release(session, ticket) -> uint32`,
`release_object(session, object_id) -> uint32`,
`pending_callbacks(session) -> uint32`, and `close(session) -> uint32`.
Zero from `open` or `submit` means rejection. A read returns zero while pending,
negative for an invalid ticket, or the required byte count including NUL; it
copies only when the buffer is large enough. Reading does not consume a ticket.

## Validation

`fixtures/BridgeFixtures.ets` registers 13 actual ArkTS methods across a static
class and two separate instances. It is independent of ordinary Todo data.
`tests/session.ts` checks metadata, dynamic target selection, scalar/string
conversion, receiver identity and state across script reloads, argument errors,
target exceptions, recovery, concurrent requests, immediate close and ticket
cleanup. It is loaded by the HarmonyOS workspace's `scripts/test-gadget.py
--arkts`; the existing M1 clean-process and required-policy checks run as part
of that suite.

`tests/discovery.ts` adds private/inherited method calls, getter skipping,
session ownership, real unregistered heap instances, private function metadata,
GC disappearance and snapshot cleanup. Run the workspace harness with
`--discovery` to include M1, M2A and these checks. The first script generation
in each process captures before and after collection; the next generation
checks resource cleanup and repeats method discovery without another dump.
`npm test -- tests/heap-snapshot.test.ts` exercises malformed graph rejection using
a deliberately tiny synthetic graph; those unit tests are not runtime heap
evidence.

Run the workspace harness with `--live-choose` on the supported Mate 70.
In each cold process, `tests/live-choose.ts` checks selector equivalence,
session ownership, inspecting fields and calling own and inherited methods
under `required` without a tracer, and the runtime's system library path. It
checks that a method mutation appears in a fresh inspection and that a
throwing getter remains unevaluated. The lifetime check clears the
fixture's only App references, collects explicitly, and calls the objects
through the handles. After releasing the handles and explicitly collecting
again, the query returns an empty array.

Run the workspace harness with `--m3a` to exercise the generated catalog,
same-named types, constructors, reference identity, property access, array
conversion, interface dispatch, overload inputs, generic return values,
Promise completion, callbacks, and reload cleanup. The same run uses the
App's existing `addTask`, `toggleTask`, and `deleteTask` methods and checks
an attached ArkUI node.

The validated environment is Mate 70 / ARM64 / HongMeng Kernel 1.12.0 with
Command Line Tools 26.0.0.851, Native Clang 15.0.4 and an ordinary
debug-signed App. Live heap queries use the verified runtime ABI profile and
the owning ArkTS environment.
