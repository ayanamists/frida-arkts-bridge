#pragma once

#include <napi/native_api.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ark_compat {

using Address = uintptr_t;

template<typename T>
T Load(Address address, size_t offset = 0) {
  T value;
  std::memcpy(&value, reinterpret_cast<const void *>(address + offset), sizeof(value));
  return value;
}

struct LocalSpace {
  size_t slot;
  size_t walk;
};

struct LegacyHeapAbi {
  size_t vmThread;
  size_t vmHeap;
  size_t runtimeSingleton;
  size_t sharedHeapSingleton;
  size_t enterManaged;
  size_t exitManaged;
  size_t enterSuspended;
  size_t exitSuspended;
  size_t suspendAll;
  size_t resumeAll;
  size_t prepareHeap;
  size_t prepareSharedHeap;
  size_t fillTlabs;
  size_t threadBarrierFlags;
  uint32_t readBarrier;
  size_t classFlags;
  size_t prototype;
  Address classAddressMask;
  Address nonHeapObjectTag;
  uint32_t classPrototype;
  uint32_t classConstructor;
  uint8_t firstJsObject;
  uint8_t jsProxy;
  uint8_t jsFunctionFirst;
  uint8_t jsFunctionLast;
  uint8_t jsApiFunction;
  uint8_t sourceTextModule;
  size_t jsFunctionModule;
  size_t moduleLocalExports;
  size_t moduleIndirectExports;
  size_t moduleNameDictionary;
  size_t moduleRecordNamePtr;
  const LocalSpace *spaces;
  size_t spaceCount;
};

struct Runtime {
  const LegacyHeapAbi &abi;
  Address base;
  void *(*getVm)(napi_env);
  Address (*newHandle)(void *, Address);
  napi_value (*toNapiValue)(napi_env, Address);
  bool (*hasCommonRuntime)();
  Address (*newObject)(const void *);
  void (*enterDebuggerManaged)(void *, const void *);
  void (*exitDebuggerManaged)(void *);
  void (*getLocalExportVariables)(const void *, Address *, const Address *, bool);
  void (*getIndirectExportVariables)(const void *, Address *, const Address *);

  template<typename T>
  T Entry(size_t offset) const {
    return reinterpret_cast<T>(base + offset);
  }
};

// Resolves the loaded libraries against a verified legacy-heap ABI. The
// returned descriptor contains process-wide addresses, and owns no VM state.
const Runtime *ResolveLegacyHeapRuntime();

}  // namespace ark_compat
