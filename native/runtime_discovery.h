#pragma once
#include "bridge_state.h"

namespace arkts {
struct ResolvedType {
  napi_value constructor = nullptr;
  napi_value prototype = nullptr;
};

bool GetLiveHeapQuery(napi_env env, napi_value &tools, napi_value &query);
ResolvedType ResolveType(napi_env env, napi_value selector);
napi_value ChooseLiveObjects(napi_env env, napi_value input, Request &request);
napi_value ListHeapTypes(napi_env env, napi_value request);
napi_value ListVmModules(napi_env env);
napi_value GetVmModuleExports(napi_env env, napi_value request, Request &transport);
} // namespace arkts
