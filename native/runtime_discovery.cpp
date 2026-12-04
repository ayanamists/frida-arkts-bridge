#include "runtime_discovery.h"
#include "napi_values.h"
#include "stock_heap.h"
#include "value_codec.h"
#include <algorithm>
#include <limits>
#include <unordered_map>

namespace arkts {
bool GetLiveHeapQuery(napi_env env, napi_value &tools, napi_value &query) {
  try {
    napi_value global, capability;
    Check(napi_get_global(env, &global));
    tools = Get(env, global, "ArkTools");
    if (TypeOf(env, tools) != napi_object)
      return false;
    query = Get(env, tools, "queryLiveObjects");
    if (TypeOf(env, query) != napi_function)
      return false;
    Check(napi_call_function(env, tools, query, 0, nullptr, &capability));
    if (TypeOf(env, capability) != napi_boolean)
      return false;
    bool enabled;
    Check(napi_get_value_bool(env, capability, &enabled));
    return enabled;
  } catch (const Error &) {
    ClearException(env);
    return false;
  }
}

struct ScopedHandleScope {
  napi_env env;
  napi_handle_scope scope = nullptr;

  explicit ScopedHandleScope(napi_env e) : env(e) { Check(napi_open_handle_scope(env, &scope)); }

  ~ScopedHandleScope() {
    if (scope != nullptr)
      napi_close_handle_scope(env, scope);
  }

  ScopedHandleScope(const ScopedHandleScope &) = delete;
  ScopedHandleScope &operator=(const ScopedHandleScope &) = delete;
};

struct MergedClass {
  std::string name;
  std::string module;
  std::string file;
  std::string recordName;
  bool registered = false;
  bool runtime = false;
  napi_value constructor = nullptr;
  napi_value prototype = nullptr;
};

std::string StripArkExt(const std::string &path) {
  if (path.size() > 4 && path.compare(path.size() - 4, 4, ".ets") == 0)
    return path.substr(0, path.size() - 4);
  if (path.size() > 3 &&
      (path.compare(path.size() - 3, 3, ".ts") == 0 || path.compare(path.size() - 3, 3, ".js") == 0))
    return path.substr(0, path.size() - 3);
  return path;
}

bool FileMatches(const std::string &candidate, const std::string &wanted) {
  if (candidate == wanted)
    return true;
  if (candidate.empty() || wanted.empty())
    return false;
  return StripArkExt(candidate) == StripArkExt(wanted);
}

std::vector<MergedClass> CollectMergedClasses(napi_env env, bool includeRegistered, bool includeRuntime) {
  std::vector<MergedClass> out;
  std::unordered_map<std::string, std::vector<size_t>> byName;
  if (includeRegistered) {
    out.reserve(state.heapTypes.size());
    for (const auto &type : state.heapTypes) {
      napi_value ctor = nullptr, proto = nullptr;
      Check(napi_get_reference_value(env, type.constructor, &ctor));
      Check(napi_get_reference_value(env, type.prototype, &proto));
      byName[type.name].push_back(out.size());
      out.push_back(MergedClass{type.name, type.module, type.file, {}, true, false, ctor, proto});
    }
  }
  if (includeRuntime && HasStockHeapQuery()) {
    std::vector<StockClassEntry> runtimeClasses;
    if (DiscoverStockClasses(env, 8192, runtimeClasses) == StockHeapResult::Success) {
      for (auto &rc : runtimeClasses) {
        bool merged = false;
        auto it = byName.find(rc.name);
        if (it != byName.end()) {
          for (size_t idx : it->second) {
            bool same = false;
            if (napi_strict_equals(env, out[idx].constructor, rc.constructor, &same) == napi_ok && same) {
              out[idx].runtime = true;
              if (out[idx].recordName.empty() && !rc.recordName.empty())
                out[idx].recordName = rc.recordName;
              if (out[idx].module.empty() && !rc.module.empty())
                out[idx].module = rc.module;
              if (out[idx].file.empty() && !rc.file.empty())
                out[idx].file = rc.file;
              merged = true;
              break;
            }
          }
        }
        if (!merged) {
          byName[rc.name].push_back(out.size());
          out.push_back(MergedClass{std::move(rc.name), std::move(rc.module), std::move(rc.file),
                                    std::move(rc.recordName), false, true, rc.constructor, rc.prototype});
        }
      }
    }
  }
  return out;
}

ResolvedType ResolveType(napi_env env, napi_value selector) {
  const auto name = SelectorField(env, selector, "name", true);
  const auto module = SelectorField(env, selector, "module", false);
  const auto file = SelectorField(env, selector, "file", false);
  const auto recordName = SelectorField(env, selector, "recordName", false);
  const auto classes = CollectMergedClasses(env, true, true);
  const MergedClass *selected = nullptr;
  for (const auto &type : classes) {
    if (type.name != name)
      continue;
    if (!module.empty() && type.module != module)
      continue;
    if (!file.empty() && !FileMatches(type.file, file))
      continue;
    if (!recordName.empty() && type.recordName != recordName)
      continue;
    if (selected != nullptr)
      throw Error{"AMBIGUOUS_HEAP_TYPE",
                  "Multiple classes match the selector. Specify module, file, or recordName"};
    selected = &type;
  }
  if (selected == nullptr)
    throw Error{"HEAP_TYPE_NOT_FOUND", "No loaded or registered class matches the selector"};
  return ResolvedType{selected->constructor, selected->prototype};
}

std::string ResolveModuleRecordName(napi_env env, napi_value selector) {
  if (!HasStockHeapQuery())
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Stock VM runtime module discovery is not available"};
  std::vector<StockModuleEntry> modules;
  const auto status = DiscoverStockModules(env, 4096, modules);
  if (status != StockHeapResult::Success)
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Unable to enumerate loaded VM modules"};
  const auto query = SelectorField(env, selector, "query", false);
  const auto recordName = SelectorField(env, selector, "recordName", false);
  const auto module = SelectorField(env, selector, "module", false);
  const auto file = SelectorField(env, selector, "file", false);
  if (query.empty() && recordName.empty() && module.empty() && file.empty())
    throw Error{"ARGUMENT_MISMATCH", "Expected a module query, recordName, module, or file selector"};

  if (!query.empty()) {
    // 1. Exact recordName match
    for (const auto &m : modules) {
      if (m.recordName == query)
        return m.recordName;
    }
    // 2. Exact file match (extension-insensitive)
    std::vector<const StockModuleEntry *> exactFile;
    for (const auto &m : modules) {
      if (FileMatches(m.file, query))
        exactFile.push_back(&m);
    }
    if (exactFile.size() == 1)
      return exactFile[0]->recordName;
    if (exactFile.size() > 1)
      throw Error{"AMBIGUOUS_MODULE",
                  "Multiple loaded modules match the selector. Specify module or recordName"};
    // 3. Path-segment suffix match (e.g. "TaskStore" or "model/TaskStore")
    const std::string stripped = StripArkExt(query);
    const std::string suffix = "/" + stripped;
    std::vector<const StockModuleEntry *> suffixMatches;
    for (const auto &m : modules) {
      const std::string cand = StripArkExt(m.file);
      if (cand == stripped || (cand.size() > suffix.size() &&
                               cand.compare(cand.size() - suffix.size(), suffix.size(), suffix) == 0)) {
        suffixMatches.push_back(&m);
      }
    }
    if (suffixMatches.size() == 1)
      return suffixMatches[0]->recordName;
    if (suffixMatches.size() > 1)
      throw Error{"AMBIGUOUS_MODULE",
                  "Multiple loaded modules match '" + query + "'. Specify file or recordName"};
    throw Error{"MODULE_NOT_FOUND", "No loaded module matches '" + query + "'"};
  }

  const StockModuleEntry *selected = nullptr;
  for (const auto &m : modules) {
    if (!recordName.empty() && m.recordName != recordName)
      continue;
    if (!module.empty() && m.module != module)
      continue;
    if (!file.empty() && !FileMatches(m.file, file))
      continue;
    if (selected != nullptr)
      throw Error{"AMBIGUOUS_MODULE", "Multiple loaded modules match the selector. Specify recordName"};
    selected = &m;
  }
  if (selected == nullptr)
    throw Error{"MODULE_NOT_FOUND", "No loaded module matches the selector"};
  return selected->recordName;
}

napi_value ChooseLiveObjects(napi_env env, napi_value input, Request &request) {
  napi_value tools, query;
  const bool hasStock = HasStockHeapQuery();
  if (!hasStock && !GetLiveHeapQuery(env, tools, query))
    throw Error{"LIVE_HEAP_CHOOSE_UNSUPPORTED", "The Ark VM has no enabled live heap query"};

  const auto selected = ResolveType(env, Get(env, input, "selector"));
  const bool includeSubclasses = OptionalBool(env, input, "subclasses", true);
  const uint32_t available = kMaxLiveObjects - static_cast<uint32_t>(state.liveObjects.size());
  if (available == 0)
    throw Error{"SIZE_LIMIT", "Release live object handles before querying again"};
  napi_value limitVal = Get(env, input, "limit");
  bool hasUserLimit = false;
  uint32_t queryLimit = available;
  if (TypeOf(env, limitVal) != napi_undefined) {
    uint32_t requested = 0;
    Check(napi_get_value_uint32(env, limitVal, &requested));
    if (requested == 0 || requested > kMaxLiveObjects)
      throw Error{"ARGUMENT_MISMATCH",
                  "Choose limit must be between 1 and " + std::to_string(kMaxLiveObjects)};
    hasUserLimit = true;
    queryLimit = std::min(available, requested);
  }
  napi_value prototype = selected.prototype;
  napi_value matches, result;
  if (!hasStock) {
    napi_value args[] = {prototype, nullptr};
    Check(napi_create_uint32(env, queryLimit, &args[1]));
    const napi_status status = napi_call_function(env, tools, query, 2, args, &matches);
    bool pending;
    Check(napi_is_exception_pending(env, &pending));
    if (pending)
      throw Error{"LIVE_HEAP_QUERY_FAILED", ExceptionMessage(env)};
    Check(status);
  } else {
    switch (QueryStockHeap(env, prototype, queryLimit, includeSubclasses, hasUserLimit, matches)) {
    case StockHeapResult::Success:
      break;
    case StockHeapResult::Unavailable:
      throw Error{"LIVE_HEAP_CHOOSE_UNSUPPORTED", "Stock VM heap query is not available"};
    case StockHeapResult::LimitExceeded:
      throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
    case StockHeapResult::InvalidPrototype:
    case StockHeapResult::NotFound:
      throw Error{"LIVE_HEAP_QUERY_FAILED", "Expected a class prototype in the selected VM"};
    case StockHeapResult::NapiError:
      throw Error{"NAPI_ERROR", "Unable to return selected objects"};
    }
  }

  const uint32_t count = ArraySize(env, matches);
  if (count > available ||
      (count != 0 && (state.nextLiveObject == 0 ||
                      uint64_t(state.nextLiveObject) + count - 1 > std::numeric_limits<uint32_t>::max())))
    throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
  Check(napi_create_array_with_length(env, count, &result));
  for (uint32_t i = 0; i < count; i++) {
    napi_value receiver = Element(env, matches, i);
    if (TypeOf(env, receiver) != napi_object)
      throw Error{"LIVE_HEAP_QUERY_FAILED", "The Ark VM returned a non-object match"};
    Check(napi_set_element(env, result, i, EncodeReference(env, receiver, request)));
  }
  return result;
}

napi_value ListHeapTypes(napi_env env, napi_value request) {
  std::string sourceFilter = "all";
  napi_value sourceVal = Get(env, request, "source");
  if (TypeOf(env, sourceVal) != napi_undefined) {
    if (TypeOf(env, sourceVal) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a string for heap.types source filter"};
    sourceFilter = Text(env, sourceVal);
    if (sourceFilter != "all" && sourceFilter != "runtime" && sourceFilter != "registered")
      throw Error{"ARGUMENT_MISMATCH", "source filter must be 'all', 'runtime', or 'registered'"};
  }

  struct ClassMeta {
    std::string name, module, file, recordName, source;
  };

  std::vector<ClassMeta> metas;
  {
    ScopedHandleScope innerScope(env);
    const bool wantRegistered = (sourceFilter != "runtime");
    const bool wantRuntime = (sourceFilter != "registered");
    const auto classes = CollectMergedClasses(env, wantRegistered, wantRuntime);
    metas.reserve(classes.size());
    for (const auto &type : classes) {
      if (sourceFilter == "runtime" && !type.runtime)
        continue;
      if (sourceFilter == "registered" && !type.registered)
        continue;
      const char *src =
          (sourceFilter == "runtime") ? "vm-runtime" : (type.registered ? "app-registration" : "vm-runtime");
      metas.push_back(ClassMeta{type.name, type.module, type.file, type.recordName, src});
    }
  }
  napi_value types;
  Check(napi_create_array_with_length(env, metas.size(), &types));
  uint32_t index = 0;
  for (const auto &type : metas) {
    napi_value info = Object(env);
    SetText(env, info, "name", type.name);
    if (!type.module.empty())
      SetText(env, info, "module", type.module);
    if (!type.file.empty())
      SetText(env, info, "file", type.file);
    if (!type.recordName.empty())
      SetText(env, info, "recordName", type.recordName);
    SetText(env, info, "source", type.source);
    Check(napi_set_element(env, types, index++, info));
  }
  return types;
}

napi_value ListVmModules(napi_env env) {
  if (!HasStockHeapQuery())
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Stock VM runtime module discovery is not available"};
  std::vector<StockModuleEntry> modules;
  const auto status = DiscoverStockModules(env, 4096, modules);
  if (status != StockHeapResult::Success)
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Unable to enumerate loaded VM modules"};
  napi_value list;
  Check(napi_create_array_with_length(env, modules.size(), &list));
  for (uint32_t i = 0; i < modules.size(); i++) {
    napi_value info = Object(env);
    SetText(env, info, "recordName", modules[i].recordName);
    if (!modules[i].module.empty())
      SetText(env, info, "module", modules[i].module);
    if (!modules[i].file.empty())
      SetText(env, info, "file", modules[i].file);
    Check(napi_set_element(env, list, i, info));
  }
  return list;
}

napi_value GetVmModuleExports(napi_env env, napi_value request, Request &transport) {
  if (!HasStockModuleExports())
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Stock VM module export inspection is not available"};
  const std::string targetRecord = ResolveModuleRecordName(env, Get(env, request, "selector"));
  napi_value exportsObj = nullptr;
  switch (ReadStockModuleExports(env, targetRecord, exportsObj)) {
  case StockHeapResult::Success:
    return EncodeReference(env, exportsObj, transport);
  case StockHeapResult::NotFound:
    throw Error{"MODULE_NOT_FOUND", "Loaded module disappeared before reading exports"};
  case StockHeapResult::Unavailable:
    throw Error{"RUNTIME_DISCOVERY_UNSUPPORTED", "Stock VM module export inspection is not available"};
  default:
    throw Error{"NAPI_ERROR", "Unable to read module exports"};
  }
}

} // namespace arkts
