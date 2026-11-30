#include "stock_heap.h"

#if defined(__aarch64__) && defined(__OHOS__)
#include "compat/ark_runtime.h"

#include <algorithm>
#include <functional>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {
using ark_compat::Address;
using ark_compat::Load;
using ark_compat::Runtime;

using Visitor = std::function<void(void *)>;
using EnterScope = void (*)(void *, void *);
using ExitScope = void (*)(void *);
using Suspend = void (*)(void *, void *);
using PrepareHeap = void (*)(void *);
using PrepareSharedHeap = void (*)(void *, bool);
using WalkSpace = void (*)(void *, const Visitor &);

constexpr Address kTaggedUndefined = 0x2;

class StoppedHeap {
public:
  StoppedHeap(const Runtime &runtime, void *thread, void *vmRuntime)
      : runtime_(runtime), thread_(thread), vmRuntime_(vmRuntime) {
    runtime_.Entry<EnterScope>(runtime_.abi.enterManaged)(managedScope_, thread_);
    runtime_.Entry<EnterScope>(runtime_.abi.enterSuspended)(suspendedScope_, thread_);
    runtime_.Entry<Suspend>(runtime_.abi.suspendAll)(vmRuntime_, thread_);
  }
  ~StoppedHeap() {
    runtime_.Entry<Suspend>(runtime_.abi.resumeAll)(vmRuntime_, thread_);
    runtime_.Entry<ExitScope>(runtime_.abi.exitSuspended)(suspendedScope_);
    runtime_.Entry<ExitScope>(runtime_.abi.exitManaged)(managedScope_);
  }
  StoppedHeap(const StoppedHeap &) = delete;
  StoppedHeap &operator=(const StoppedHeap &) = delete;

private:
  const Runtime &runtime_;
  void *thread_;
  void *vmRuntime_;
  alignas(8) uint8_t managedScope_[24] {};
  alignas(8) uint8_t suspendedScope_[24] {};
};

class DebuggerManagedGuard {
public:
  DebuggerManagedGuard(const Runtime &runtime, const void *vm) : runtime_(runtime) {
    runtime_.enterDebuggerManaged(storage_, vm);
  }
  ~DebuggerManagedGuard() {
    runtime_.exitDebuggerManaged(storage_);
  }
  DebuggerManagedGuard(const DebuggerManagedGuard &) = delete;
  DebuggerManagedGuard &operator=(const DebuggerManagedGuard &) = delete;

private:
  const Runtime &runtime_;
  alignas(8) uint8_t storage_[16] {};
};

struct HeapContext {
  const Runtime *runtime = nullptr;
  void *vmPtr = nullptr;
  void *thread = nullptr;
  Address heap = 0;
  void *sharedHeap = nullptr;
  void *vmRuntime = nullptr;
};

bool ResolveHeapContext(napi_env env, HeapContext &ctx) {
  const auto *resolved = ark_compat::ResolveLegacyHeapRuntime();
  if (resolved == nullptr) return false;
  void *vmPtr = resolved->getVm(env);
  const auto vm = reinterpret_cast<Address>(vmPtr);
  if (vm == 0) return false;
  const auto &abi = resolved->abi;
  void *thread = Load<void *>(vm, abi.vmThread);
  const Address heap = Load<Address>(vm, abi.vmHeap);
  void *sharedHeap = Load<void *>(resolved->base, abi.sharedHeapSingleton);
  void *vmRuntime = Load<void *>(resolved->base, abi.runtimeSingleton);
  if (thread == nullptr || heap == 0 || sharedHeap == nullptr || vmRuntime == nullptr) return false;
  ctx = {resolved, vmPtr, thread, heap, sharedHeap, vmRuntime};
  return true;
}

bool PrepareStoppedHeap(const HeapContext &ctx) {
  const auto &runtime = *ctx.runtime;
  const auto &abi = runtime.abi;
  runtime.Entry<PrepareHeap>(abi.prepareHeap)(reinterpret_cast<void *>(ctx.heap));
  runtime.Entry<PrepareSharedHeap>(abi.prepareSharedHeap)(ctx.sharedHeap, true);
  runtime.Entry<PrepareHeap>(abi.fillTlabs)(reinterpret_cast<void *>(ctx.heap));
  // The VM's GetPrototype implementation uses this bit to detect whether
  // tagged reference reads need a read barrier.
  return (Load<Address>(reinterpret_cast<Address>(ctx.thread), abi.threadBarrierFlags) & abi.readBarrier) == 0;
}

Address HClass(Address object, const ark_compat::LegacyHeapAbi &abi) {
  return Load<Address>(object) & abi.classAddressMask;
}

bool IsHeapAddress(Address value, const ark_compat::LegacyHeapAbi &abi) {
  return value != 0 && value != kTaggedUndefined && (value & abi.nonHeapObjectTag) == 0;
}

std::string ReadLibcxxString(Address strPtr, size_t maxLen = 2048) {
  if (strPtr == 0) return {};
  const uint8_t tag = Load<uint8_t>(strPtr, 0);
  if ((tag & 1u) == 0) {
    const size_t len = tag >> 1;
    if (len == 0 || len > 22) return {};
    return std::string(reinterpret_cast<const char *>(strPtr + 1), len);
  }
  const size_t cap = Load<size_t>(strPtr, 0) & ~size_t(1);
  const size_t len = Load<size_t>(strPtr, 8);
  const Address data = Load<Address>(strPtr, 16);
  if (len == 0 || len > maxLen || data == 0 || (cap != 0 && len > cap)) return {};
  return std::string(reinterpret_cast<const char *>(data), len);
}

std::string ReadModuleRecordName(Address modAddress, const ark_compat::LegacyHeapAbi &abi) {
  if (!IsHeapAddress(modAddress, abi)) return {};
  const Address klass = HClass(modAddress, abi);
  if (klass == 0) return {};
  const uint8_t type = Load<uint32_t>(klass, abi.classFlags) & 0xff;
  if (type != abi.sourceTextModule) return {};
  return ReadLibcxxString(Load<Address>(modAddress, abi.moduleRecordNamePtr));
}

void ParseRecordName(const std::string &recordName, std::string &moduleOut, std::string &fileOut) {
  moduleOut.clear();
  fileOut.clear();
  if (recordName.empty()) return;

  std::string_view sv(recordName);
  auto stripSrcMain = [](std::string_view p) -> std::string_view {
    if (p.compare(0, 9, "src/main/") == 0) return p.substr(9);
    if (p.compare(0, 13, "src/ohosTest/") == 0) return p.substr(13);
    return p;
  };

  // Normalized OHMURL: "&<module>/src/main/ets/foo&<version>" or "@normalized:N&<mod>&<bundle>&<path>&<ver>"
  if (sv.front() == '&') {
    const size_t second = sv.find('&', 1);
    std::string_view body = second == std::string_view::npos ? sv.substr(1) : sv.substr(1, second - 1);
    const size_t slash = body.find('/');
    if (slash != std::string_view::npos) {
      moduleOut.assign(body.substr(0, slash));
      fileOut.assign(stripSrcMain(body.substr(slash + 1)));
      return;
    }
    fileOut.assign(body);
    return;
  }
  if (sv.compare(0, 12, "@normalized:") == 0) {
    // @normalized:N&<moduleName>&<bundleName>&<importPath>&<version>
    size_t p1 = sv.find('&');
    size_t p2 = p1 == std::string_view::npos ? std::string_view::npos : sv.find('&', p1 + 1);
    size_t p3 = p2 == std::string_view::npos ? std::string_view::npos : sv.find('&', p2 + 1);
    size_t p4 = p3 == std::string_view::npos ? std::string_view::npos : sv.find('&', p3 + 1);
    if (p3 != std::string_view::npos) {
      std::string_view mod = sv.substr(p1 + 1, p2 - p1 - 1);
      std::string_view importPath = p4 == std::string_view::npos ? sv.substr(p3 + 1) : sv.substr(p3 + 1, p4 - p3 - 1);
      const size_t slash = importPath.find('/');
      if (slash != std::string_view::npos) {
        moduleOut.assign(mod.empty() ? importPath.substr(0, slash) : mod);
        fileOut.assign(stripSrcMain(importPath.substr(slash + 1)));
      } else {
        moduleOut.assign(mod);
        fileOut.assign(importPath);
      }
      return;
    }
  }

  // Bundle / legacy OHMURL: "[@bundle:]<bundle>/<module>/ets/..."
  if (sv.compare(0, 8, "@bundle:") == 0) sv = sv.substr(8);
  const size_t etsPos = sv.find("/ets/");
  if (etsPos != std::string_view::npos) {
    std::string_view prefix = sv.substr(0, etsPos);
    const size_t prevSlash = prefix.rfind('/');
    moduleOut.assign(prevSlash == std::string_view::npos ? prefix : prefix.substr(prevSlash + 1));
    fileOut.assign(sv.substr(etsPos + 1));
    return;
  }

  const size_t firstSlash = sv.find('/');
  if (firstSlash != std::string_view::npos) {
    const size_t secondSlash = sv.find('/', firstSlash + 1);
    if (secondSlash != std::string_view::npos) {
      moduleOut.assign(sv.substr(firstSlash + 1, secondSlash - firstSlash - 1));
      fileOut.assign(stripSrcMain(sv.substr(secondSlash + 1)));
      return;
    }
    moduleOut.assign(sv.substr(0, firstSlash));
    fileOut.assign(sv.substr(firstSlash + 1));
    return;
  }

  fileOut = recordName;
}

void ClearNapiException(napi_env env) {
  bool pending = false;
  if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
    napi_value ignored;
    napi_get_and_clear_last_exception(env, &ignored);
  }
}

struct OwnDescHelper {
  napi_env env = nullptr;
  napi_value objectCtor = nullptr;
  napi_value getDesc = nullptr;
  napi_value valueKey = nullptr;
  napi_value nameKey = nullptr;
  napi_value protoKey = nullptr;

  bool Init(napi_env e) {
    env = e;
    napi_value global = nullptr;
    if (napi_get_global(env, &global) != napi_ok) return false;
    if (napi_get_named_property(env, global, "Object", &objectCtor) != napi_ok) return false;
    if (napi_get_named_property(env, objectCtor, "getOwnPropertyDescriptor", &getDesc) != napi_ok) return false;
    if (napi_create_string_utf8(env, "value", 5, &valueKey) != napi_ok) return false;
    if (napi_create_string_utf8(env, "name", 4, &nameKey) != napi_ok) return false;
    if (napi_create_string_utf8(env, "prototype", 9, &protoKey) != napi_ok) return false;
    return true;
  }

  napi_value ReadOwnData(napi_value target, napi_value key) const {
    napi_value args[2] = {target, key};
    napi_value desc = nullptr;
    if (napi_call_function(env, objectCtor, getDesc, 2, args, &desc) != napi_ok) {
      ClearNapiException(env);
      return nullptr;
    }
    napi_valuetype descType = napi_undefined;
    if (napi_typeof(env, desc, &descType) != napi_ok || descType != napi_object) {
      ClearNapiException(env);
      return nullptr;
    }
    bool hasValue = false;
    if (napi_has_own_property(env, desc, valueKey, &hasValue) != napi_ok || !hasValue) {
      ClearNapiException(env);
      return nullptr;
    }
    napi_value val = nullptr;
    if (napi_get_named_property(env, desc, "value", &val) != napi_ok) {
      ClearNapiException(env);
      return nullptr;
    }
    return val;
  }
};

std::string ReadSmallUtf8(napi_env env, napi_value val, size_t maxBytes) {
  napi_valuetype type = napi_undefined;
  if (napi_typeof(env, val, &type) != napi_ok || type != napi_string) return {};
  size_t len = 0;
  if (napi_get_value_string_utf8(env, val, nullptr, 0, &len) != napi_ok || len == 0 || len > maxBytes) {
    ClearNapiException(env);
    return {};
  }
  std::string out(len + 1, '\0');
  size_t written = 0;
  if (napi_get_value_string_utf8(env, val, out.data(), out.size(), &written) != napi_ok) {
    ClearNapiException(env);
    return {};
  }
  out.resize(written);
  return out;
}
}  // namespace

bool HasStockHeapQuery() {
  return ark_compat::ResolveLegacyHeapRuntime() != nullptr;
}

bool HasStockModuleExports() {
  const auto *runtime = ark_compat::ResolveLegacyHeapRuntime();
  return runtime != nullptr &&
      runtime->newObject != nullptr &&
      runtime->enterDebuggerManaged != nullptr &&
      runtime->exitDebuggerManaged != nullptr &&
      runtime->getLocalExportVariables != nullptr &&
      runtime->getIndirectExportVariables != nullptr;
}

StockHeapResult QueryStockHeap(napi_env env, napi_value prototype, uint32_t limit, bool includeSubclasses,
    bool capOnly, napi_value &matches) {
  HeapContext ctx;
  if (prototype == nullptr || !ResolveHeapContext(env, ctx)) return StockHeapResult::Unavailable;
  const auto &runtime = *ctx.runtime;
  const auto &abi = runtime.abi;

  std::vector<Address> handles;
  handles.reserve(std::min<uint32_t>(limit, 256));
  bool overflow = false;
  bool capped = false;
  Address wantedPrototype = 0;
  const Visitor visit = [&](void *object) {
    if (overflow || capped) return;
    const Address address = reinterpret_cast<Address>(object);
    const Address klass = HClass(address, abi);
    if (klass == 0) return;
    const auto flags = Load<uint32_t>(klass, abi.classFlags);
    const uint8_t type = flags & 0xff;
    if (type < abi.firstJsObject || type >= abi.jsProxy || (flags & abi.classPrototype) == abi.classPrototype) return;
    Address proto = Load<Address>(klass, abi.prototype);
    if (!includeSubclasses) {
      if (proto != wantedPrototype) return;
    } else {
      bool matched = false;
      for (uint32_t depth = 0; depth < 32 && proto != 0 && (proto & abi.nonHeapObjectTag) == 0; depth++) {
        if (proto == wantedPrototype) {
          matched = true;
          break;
        }
        const Address protoClass = HClass(proto, abi);
        if (protoClass == 0) break;
        const auto protoFlags = Load<uint32_t>(protoClass, abi.classFlags);
        const uint8_t protoType = protoFlags & 0xff;
        if (protoType < abi.firstJsObject || protoType >= abi.jsProxy) break;
        proto = Load<Address>(protoClass, abi.prototype);
      }
      if (!matched) return;
    }
    if (handles.size() == limit) {
      if (capOnly) capped = true;
      else overflow = true;
      return;
    }
    handles.push_back(runtime.newHandle(ctx.thread, address));
  };

  {
    StoppedHeap stopped(runtime, ctx.thread, ctx.vmRuntime);
    if (!PrepareStoppedHeap(ctx)) return StockHeapResult::Unavailable;
    wantedPrototype = Load<Address>(reinterpret_cast<Address>(prototype));
    if (wantedPrototype == 0 || (wantedPrototype & abi.nonHeapObjectTag) != 0)
      return StockHeapResult::InvalidPrototype;
    const Address wantedClass = HClass(wantedPrototype, abi);
    if (wantedClass == 0 || (Load<uint32_t>(wantedClass, abi.classFlags) & abi.classPrototype) != abi.classPrototype)
      return StockHeapResult::InvalidPrototype;

    for (size_t i = 0; i < abi.spaceCount && !overflow && !capped; i++) {
      const auto &space = abi.spaces[i];
      runtime.Entry<WalkSpace>(space.walk)(Load<void *>(ctx.heap, space.slot), visit);
    }
  }

  if (overflow) return StockHeapResult::LimitExceeded;
  if (napi_create_array_with_length(env, handles.size(), &matches) != napi_ok) return StockHeapResult::NapiError;
  for (uint32_t i = 0; i < handles.size(); i++) {
    if (handles[i] == 0 || napi_set_element(env, matches, i, runtime.toNapiValue(env, handles[i])) != napi_ok)
      return StockHeapResult::NapiError;
  }
  return StockHeapResult::Success;
}

StockHeapResult DiscoverStockClasses(napi_env env, uint32_t limit, std::vector<StockClassEntry> &classes) {
  classes.clear();
  HeapContext ctx;
  if (!ResolveHeapContext(env, ctx)) return StockHeapResult::Unavailable;
  const auto &runtime = *ctx.runtime;
  const auto &abi = runtime.abi;

  struct RawClass {
    Address handle;
    std::string recordName;
  };
  std::vector<RawClass> raw;
  raw.reserve(256);
  std::unordered_set<Address> seen;
  seen.reserve(512);

  const Visitor visit = [&](void *object) {
    if (raw.size() >= limit) return;
    const Address address = reinterpret_cast<Address>(object);
    const Address klass = HClass(address, abi);
    if (klass == 0) return;
    const auto flags = Load<uint32_t>(klass, abi.classFlags);
    if ((flags & abi.classConstructor) != abi.classConstructor) return;
    const uint8_t type = flags & 0xff;
    if (type < abi.jsFunctionFirst || type > abi.jsFunctionLast) return;
    if (!seen.insert(address).second) return;

    std::string recordName;
    if (type != abi.jsApiFunction) {
      const Address modAddress = Load<Address>(address, abi.jsFunctionModule);
      recordName = ReadModuleRecordName(modAddress, abi);
    }
    const Address handle = runtime.newHandle(ctx.thread, address);
    if (handle != 0) raw.push_back(RawClass{handle, std::move(recordName)});
  };

  {
    StoppedHeap stopped(runtime, ctx.thread, ctx.vmRuntime);
    if (!PrepareStoppedHeap(ctx)) return StockHeapResult::Unavailable;
    for (size_t i = 0; i < abi.spaceCount && raw.size() < limit; i++) {
      const auto &space = abi.spaces[i];
      runtime.Entry<WalkSpace>(space.walk)(Load<void *>(ctx.heap, space.slot), visit);
    }
  }

  OwnDescHelper helper;
  if (!helper.Init(env)) {
    ClearNapiException(env);
    return StockHeapResult::NapiError;
  }

  classes.reserve(raw.size());
  for (const auto &item : raw) {
    napi_value ctor = runtime.toNapiValue(env, item.handle);
    if (ctor == nullptr) continue;
    napi_valuetype ctorType = napi_undefined;
    if (napi_typeof(env, ctor, &ctorType) != napi_ok || ctorType != napi_function) {
      ClearNapiException(env);
      continue;
    }
    napi_value nameVal = helper.ReadOwnData(ctor, helper.nameKey);
    if (nameVal == nullptr) continue;
    std::string name = ReadSmallUtf8(env, nameVal, 512);
    if (name.empty()) continue;

    napi_value proto = helper.ReadOwnData(ctor, helper.protoKey);
    if (proto == nullptr) continue;
    napi_valuetype protoType = napi_undefined;
    if (napi_typeof(env, proto, &protoType) != napi_ok || protoType != napi_object) {
      ClearNapiException(env);
      continue;
    }

    StockClassEntry entry;
    entry.name = std::move(name);
    entry.recordName = item.recordName;
    ParseRecordName(entry.recordName, entry.module, entry.file);
    entry.constructor = ctor;
    entry.prototype = proto;
    classes.push_back(std::move(entry));
  }
  return StockHeapResult::Success;
}

StockHeapResult DiscoverStockModules(napi_env env, uint32_t limit, std::vector<StockModuleEntry> &modules) {
  modules.clear();
  HeapContext ctx;
  if (!ResolveHeapContext(env, ctx)) return StockHeapResult::Unavailable;
  const auto &runtime = *ctx.runtime;
  const auto &abi = runtime.abi;

  std::unordered_set<std::string> seen;
  seen.reserve(256);
  std::vector<std::string> names;
  names.reserve(256);

  const Visitor visit = [&](void *object) {
    if (names.size() >= limit) return;
    const Address address = reinterpret_cast<Address>(object);
    const Address klass = HClass(address, abi);
    if (klass == 0) return;
    const uint8_t type = Load<uint32_t>(klass, abi.classFlags) & 0xff;
    if (type != abi.sourceTextModule) return;
    std::string recordName = ReadLibcxxString(Load<Address>(address, abi.moduleRecordNamePtr));
    if (recordName.empty()) return;
    if (seen.insert(recordName).second) names.push_back(std::move(recordName));
  };

  {
    StoppedHeap stopped(runtime, ctx.thread, ctx.vmRuntime);
    if (!PrepareStoppedHeap(ctx)) return StockHeapResult::Unavailable;
    for (size_t i = 0; i < abi.spaceCount && names.size() < limit; i++) {
      const auto &space = abi.spaces[i];
      runtime.Entry<WalkSpace>(space.walk)(Load<void *>(ctx.heap, space.slot), visit);
    }
  }

  std::sort(names.begin(), names.end());
  modules.reserve(names.size());
  for (auto &recordName : names) {
    StockModuleEntry entry;
    ParseRecordName(recordName, entry.module, entry.file);
    entry.recordName = std::move(recordName);
    modules.push_back(std::move(entry));
  }
  return StockHeapResult::Success;
}

StockHeapResult ReadStockModuleExports(napi_env env, const std::string &targetRecordName, napi_value &exportsOut) {
  exportsOut = nullptr;
  if (!HasStockModuleExports()) return StockHeapResult::Unavailable;
  HeapContext ctx;
  if (!ResolveHeapContext(env, ctx)) return StockHeapResult::Unavailable;
  const auto &runtime = *ctx.runtime;
  const auto &abi = runtime.abi;

  Address modHandle = 0;
  bool safeLocal = false;
  bool hasIndirect = false;

  const Visitor visit = [&](void *object) {
    if (modHandle != 0) return;
    const Address address = reinterpret_cast<Address>(object);
    const Address klass = HClass(address, abi);
    if (klass == 0) return;
    const uint8_t type = Load<uint32_t>(klass, abi.classFlags) & 0xff;
    if (type != abi.sourceTextModule) return;
    if (ReadLibcxxString(Load<Address>(address, abi.moduleRecordNamePtr)) != targetRecordName) return;

    const Address localExports = Load<Address>(address, abi.moduleLocalExports);
    const Address indirectExports = Load<Address>(address, abi.moduleIndirectExports);
    const Address nameDict = Load<Address>(address, abi.moduleNameDictionary);
    if (IsHeapAddress(localExports, abi)) {
      if (nameDict == kTaggedUndefined) {
        safeLocal = true;
      } else if (IsHeapAddress(nameDict, abi)) {
        // Guard against DebuggerApi::GetLocalExportVariables FATAL on length mismatch.
        const uint32_t localLen = Load<uint32_t>(localExports, 8);
        const uint32_t dictLen = Load<uint32_t>(nameDict, 8);
        safeLocal = (localLen == dictLen);
      }
    }
    hasIndirect = IsHeapAddress(indirectExports, abi);
    modHandle = runtime.newHandle(ctx.thread, address);
  };

  {
    StoppedHeap stopped(runtime, ctx.thread, ctx.vmRuntime);
    if (!PrepareStoppedHeap(ctx)) return StockHeapResult::Unavailable;
    for (size_t i = 0; i < abi.spaceCount && modHandle == 0; i++) {
      const auto &space = abi.spaces[i];
      runtime.Entry<WalkSpace>(space.walk)(Load<void *>(ctx.heap, space.slot), visit);
    }
  }

  if (modHandle == 0) return StockHeapResult::NotFound;

  {
    DebuggerManagedGuard managed(runtime, ctx.vmPtr);
    Address objHandle = runtime.newObject(ctx.vmPtr);
    if (objHandle == 0) return StockHeapResult::NapiError;
    if (safeLocal) runtime.getLocalExportVariables(ctx.vmPtr, &objHandle, &modHandle, true);
    if (hasIndirect) runtime.getIndirectExportVariables(ctx.vmPtr, &objHandle, &modHandle);
    exportsOut = runtime.toNapiValue(env, objHandle);
  }

  ClearNapiException(env);
  return exportsOut != nullptr ? StockHeapResult::Success : StockHeapResult::NapiError;
}

#else
bool HasStockHeapQuery() { return false; }
bool HasStockModuleExports() { return false; }
StockHeapResult QueryStockHeap(napi_env, napi_value, uint32_t, bool, bool, napi_value &) {
  return StockHeapResult::Unavailable;
}
StockHeapResult DiscoverStockClasses(napi_env, uint32_t, std::vector<StockClassEntry> &) {
  return StockHeapResult::Unavailable;
}
StockHeapResult DiscoverStockModules(napi_env, uint32_t, std::vector<StockModuleEntry> &) {
  return StockHeapResult::Unavailable;
}
StockHeapResult ReadStockModuleExports(napi_env, const std::string &, napi_value &) {
  return StockHeapResult::Unavailable;
}
#endif
