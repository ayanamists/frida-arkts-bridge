#pragma once

#include <napi/native_api.h>

enum class StockHeapResult {
  Success,
  Unavailable,
  InvalidPrototype,
  LimitExceeded,
  NapiError
};

bool HasStockHeapQuery();
StockHeapResult QueryStockHeap(napi_env env, napi_value prototype, uint32_t limit, bool includeSubclasses,
    bool capOnly, napi_value &matches);
