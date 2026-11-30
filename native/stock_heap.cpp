#include "stock_heap.h"

#if defined(__aarch64__) && defined(__OHOS__)
#include "compat/ark_runtime.h"

#include <algorithm>
#include <functional>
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

Address HClass(Address object, const ark_compat::LegacyHeapAbi &abi) {
  return Load<Address>(object) & abi.classAddressMask;
}
}

bool HasStockHeapQuery() {
  return ark_compat::ResolveLegacyHeapRuntime() != nullptr;
}

StockHeapResult QueryStockHeap(napi_env env, napi_value prototype, uint32_t limit, bool includeSubclasses,
    bool capOnly, napi_value &matches) {
  const auto *resolved = ark_compat::ResolveLegacyHeapRuntime();
  if (prototype == nullptr || resolved == nullptr) return StockHeapResult::Unavailable;
  const auto &runtime = *resolved;
  const auto &abi = runtime.abi;
  const auto vm = reinterpret_cast<Address>(runtime.getVm(env));
  if (vm == 0) return StockHeapResult::Unavailable;
  void *thread = Load<void *>(vm, abi.vmThread);
  const Address heap = Load<Address>(vm, abi.vmHeap);
  void *sharedHeap = Load<void *>(runtime.base, abi.sharedHeapSingleton);
  void *vmRuntime = Load<void *>(runtime.base, abi.runtimeSingleton);
  if (thread == nullptr || heap == 0 || sharedHeap == nullptr || vmRuntime == nullptr)
    return StockHeapResult::Unavailable;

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
    handles.push_back(runtime.newHandle(thread, address));
  };

  {
    StoppedHeap stopped(runtime, thread, vmRuntime);
    runtime.Entry<PrepareHeap>(abi.prepareHeap)(reinterpret_cast<void *>(heap));
    runtime.Entry<PrepareSharedHeap>(abi.prepareSharedHeap)(sharedHeap, true);
    runtime.Entry<PrepareHeap>(abi.fillTlabs)(reinterpret_cast<void *>(heap));
    // The VM's GetPrototype implementation uses this bit to detect whether
    // tagged reference reads need a read barrier.
    if ((Load<Address>(reinterpret_cast<Address>(thread), abi.threadBarrierFlags) & abi.readBarrier) != 0)
      return StockHeapResult::Unavailable;
    wantedPrototype = Load<Address>(reinterpret_cast<Address>(prototype));
    if (wantedPrototype == 0 || (wantedPrototype & abi.nonHeapObjectTag) != 0)
      return StockHeapResult::InvalidPrototype;
    const Address wantedClass = HClass(wantedPrototype, abi);
    if (wantedClass == 0 || (Load<uint32_t>(wantedClass, abi.classFlags) & abi.classPrototype) != abi.classPrototype)
      return StockHeapResult::InvalidPrototype;

    for (size_t i = 0; i < abi.spaceCount && !overflow && !capped; i++) {
      const auto &space = abi.spaces[i];
      runtime.Entry<WalkSpace>(space.walk)(Load<void *>(heap, space.slot), visit);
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

#else
bool HasStockHeapQuery() { return false; }
StockHeapResult QueryStockHeap(napi_env, napi_value, uint32_t, bool, bool, napi_value &) {
  return StockHeapResult::Unavailable;
}
#endif
