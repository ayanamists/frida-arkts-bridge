#pragma once

#include <napi/native_api.h>
#include <cstdint>
#include <string>
#include <vector>

enum class StockHeapResult {
  Success,
  Unavailable,
  InvalidPrototype,
  NotFound,
  LimitExceeded,
  NapiError
};

struct StockClassEntry {
  std::string name;
  std::string module;
  std::string file;
  std::string recordName;
  napi_value constructor = nullptr;
  napi_value prototype = nullptr;
};

struct StockModuleEntry {
  std::string recordName;
  std::string module;
  std::string file;
};

bool HasStockHeapQuery();
bool HasStockModuleExports();
StockHeapResult QueryStockHeap(napi_env env, napi_value prototype, uint32_t limit, bool includeSubclasses,
    bool capOnly, napi_value &matches);
StockHeapResult DiscoverStockClasses(napi_env env, uint32_t limit, std::vector<StockClassEntry> &classes);
StockHeapResult DiscoverStockModules(napi_env env, uint32_t limit, std::vector<StockModuleEntry> &modules);
StockHeapResult ReadStockModuleExports(napi_env env, const std::string &recordName, napi_value &exportsOut);
