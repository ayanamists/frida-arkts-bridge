#include "ark_runtime.h"

#if defined(__aarch64__) && defined(__OHOS__)
#include <dlfcn.h>
#include <elf.h>
#include <iterator>
#include <link.h>
#include <optional>
#include <string_view>
#endif

namespace ark_compat {

#if defined(__aarch64__) && defined(__OHOS__)
namespace {
constexpr char kRuntimePath[] = "/system/lib64/platformsdk/libark_jsruntime.so";

// Mate 70 6.1.0.135(SP8C00E120R9P8). The local iteration sequence and
// offsets come from HeapProfiler::DumpHeapSnapshot, FillIdMap and
// JSTaggedValue::GetPrototype in the legacy runtime.
constexpr LocalSpace kMate70Spaces[] = {
  {0x1e0, 0x2ebfd8}, {0x1f0, 0x2ec1e4}, {0x218, 0x2ec1e4},
  {0x230, 0x2ec114}, {0x220, 0x2ec1e4}, {0x228, 0x2ec114},
  {0x238, 0x2ebfd8}, {0x208, 0x2ebfd8}, {0x210, 0x2ec734}
};

constexpr LegacyHeapAbi kMate70Heap {
  /* vmThread */ 0x640,
  /* vmHeap */ 0x5c8,
  /* runtimeSingleton */ 0xb5ad88,
  /* sharedHeapSingleton */ 0xb57280,
  /* enterManaged */ 0x54dfd0,
  /* exitManaged */ 0x54de60,
  /* enterSuspended */ 0x90289c,
  /* exitSuspended */ 0x902284,
  /* suspendAll */ 0x559854,
  /* resumeAll */ 0x55952c,
  /* prepareHeap */ 0x456e9c,
  /* prepareSharedHeap */ 0x5656fc,
  /* fillTlabs */ 0x8ffdd8,
  /* threadBarrierFlags */ 0x58b8,
  /* readBarrier */ 1u << 1,
  /* classFlags */ 8,
  /* prototype */ 16,
  /* classAddressMask */ 0xffffffffffff,
  /* nonHeapObjectTag */ 0xffff000000000007,
  /* classPrototype */ (1u << 11) | (1u << 21),
  /* classConstructor */ (1u << 9) | (1u << 21),
  /* firstJsObject */ 6,
  /* jsProxy */ 0x97,
  /* jsFunctionFirst */ 0x0c,
  /* jsFunctionLast */ 0x20,
  /* jsApiFunction */ 0x0d,
  /* sourceTextModule */ 0xcb,
  /* jsFunctionModule */ 0x68,
  /* moduleLocalExports */ 0x30,
  /* moduleIndirectExports */ 0x38,
  /* moduleNameDictionary */ 0x48,
  /* moduleRecordNamePtr */ 0x98,
  kMate70Spaces,
  std::size(kMate70Spaces)
};

struct VerifiedBuild {
  std::string_view ark;
  std::string_view napi;
  const LegacyHeapAbi &abi;
};

constexpr VerifiedBuild kVerifiedBuilds[] = {
  {
    "0c10ca1f290a450c19e957291d44cbf4",
    "76bc1ed675edcc5f429a976d6c9b955d",
    kMate70Heap
  }
};

struct ModuleIdentity {
  Address base;
  std::string_view buildId;
};

bool MatchesNote(Address address, size_t size, std::string_view buildId) {
  constexpr char digits[] = "0123456789abcdef";
  if (size == 0 || size * 2 != buildId.size()) return false;
  const auto *bytes = reinterpret_cast<const uint8_t *>(address);
  for (size_t i = 0; i < size; i++) {
    if (buildId[i * 2] != digits[bytes[i] >> 4] || buildId[i * 2 + 1] != digits[bytes[i] & 15])
      return false;
  }
  return true;
}

int CheckBuildId(dl_phdr_info *info, size_t, void *data) {
  const auto &module = *static_cast<const ModuleIdentity *>(data);
  if (info->dlpi_addr != module.base) return 0;
  for (size_t i = 0; i < info->dlpi_phnum; i++) {
    const auto &segment = info->dlpi_phdr[i];
    if (segment.p_type != PT_NOTE || segment.p_filesz < sizeof(ElfW(Nhdr))) continue;
    const Address start = info->dlpi_addr + segment.p_vaddr;
    size_t offset = 0;
    while (segment.p_filesz - offset >= sizeof(ElfW(Nhdr))) {
      const auto note = Load<ElfW(Nhdr)>(start, offset);
      offset += sizeof(ElfW(Nhdr));
      const size_t nameSize = (size_t(note.n_namesz) + 3) & ~size_t(3);
      const size_t dataSize = (size_t(note.n_descsz) + 3) & ~size_t(3);
      if (nameSize > segment.p_filesz - offset || dataSize > segment.p_filesz - offset - nameSize)
        break;
      if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
          std::memcmp(reinterpret_cast<const void *>(start + offset), "GNU", 4) == 0 &&
          MatchesNote(start + offset + nameSize, note.n_descsz, module.buildId))
        return 1;
      offset += nameSize + dataSize;
    }
  }
  return 0;
}

bool MatchesBuild(Address base, std::string_view buildId) {
  ModuleIdentity module {base, buildId};
  return dl_iterate_phdr(CheckBuildId, &module) == 1;
}

Address ModuleBase(const void *symbol) {
  Dl_info library {};
  return symbol != nullptr && dladdr(symbol, &library) != 0
      ? reinterpret_cast<Address>(library.dli_fbase) : 0;
}

std::optional<Runtime> ResolveLoadedRuntime(void *ark) {
  void *newHandle = dlsym(ark, "_ZN5panda10ecmascript15EcmaHandleScope9NewHandleEPNS0_8JSThreadEm");
  void *hasCommonRuntime = dlsym(ark, "_ZN6common11BaseRuntime18HasBeenInitializedEv");
  void *newObject = dlsym(ark, "_ZN5panda9ObjectRef3NewEPKNS_10ecmascript6EcmaVME");
  void *enterDebuggerManaged = dlsym(ark,
      "_ZN5panda10ecmascript7tooling11DebuggerApi20DebuggerManagedScopeC2EPKNS0_6EcmaVME");
  void *exitDebuggerManaged = dlsym(ark,
      "_ZN5panda10ecmascript7tooling11DebuggerApi20DebuggerManagedScopeD2Ev");
  void *getLocalExportVariables = dlsym(ark,
      "_ZN5panda10ecmascript7tooling11DebuggerApi23GetLocalExportVariablesEPKNS0_6EcmaVMERNS_5LocalINS_9ObjectRefEEERKNS0_8JSHandleINS0_13JSTaggedValueEEEb");
  void *getIndirectExportVariables = dlsym(ark,
      "_ZN5panda10ecmascript7tooling11DebuggerApi26GetIndirectExportVariablesEPKNS0_6EcmaVMERNS_5LocalINS_9ObjectRefEEERKNS0_8JSHandleINS0_13JSTaggedValueEEE");
  void *getVm = dlsym(RTLD_DEFAULT, "_ZNK15ArkNativeEngine9GetEcmaVmEv");
  void *toNapiValue = dlsym(RTLD_DEFAULT,
      "_ZN15ArkNativeEngine19ArkValueToNapiValueEP10napi_env__N5panda5LocalINS2_10JSValueRefEEE");

  const Address arkBase = ModuleBase(newHandle);
  const Address napiBase = ModuleBase(getVm);
  if (arkBase == 0 || napiBase == 0 || ModuleBase(hasCommonRuntime) != arkBase ||
      ModuleBase(toNapiValue) != napiBase) return std::nullopt;

  for (const auto &build : kVerifiedBuilds) {
    if (MatchesBuild(arkBase, build.ark) && MatchesBuild(napiBase, build.napi)) {
      return Runtime{
        build.abi,
        arkBase,
        reinterpret_cast<decltype(Runtime::getVm)>(getVm),
        reinterpret_cast<decltype(Runtime::newHandle)>(newHandle),
        reinterpret_cast<decltype(Runtime::toNapiValue)>(toNapiValue),
        reinterpret_cast<decltype(Runtime::hasCommonRuntime)>(hasCommonRuntime),
        reinterpret_cast<decltype(Runtime::newObject)>(newObject),
        reinterpret_cast<decltype(Runtime::enterDebuggerManaged)>(enterDebuggerManaged),
        reinterpret_cast<decltype(Runtime::exitDebuggerManaged)>(exitDebuggerManaged),
        reinterpret_cast<decltype(Runtime::getLocalExportVariables)>(getLocalExportVariables),
        reinterpret_cast<decltype(Runtime::getIndirectExportVariables)>(getIndirectExportVariables)
      };
    }
  }
  return std::nullopt;
}

std::optional<Runtime> LoadRuntime() {
  void *ark = dlopen(kRuntimePath, RTLD_NOW | RTLD_NOLOAD);
  if (ark == nullptr) return std::nullopt;
  auto runtime = ResolveLoadedRuntime(ark);
  dlclose(ark);
  return runtime;
}
}
#endif

const Runtime *ResolveLegacyHeapRuntime() {
#if defined(__aarch64__) && defined(__OHOS__)
  static const auto runtime = LoadRuntime();
  if (runtime && !runtime->hasCommonRuntime()) return &*runtime;
#endif
  return nullptr;
}

}  // namespace ark_compat
