#pragma once
#include "bridge_state.h"

namespace arkts {
napi_value ResolveObject(napi_env env, napi_value token, uint32_t session);
napi_value EncodeReference(napi_env env, napi_value value, Request &request);
napi_value EncodeValue(napi_env env, napi_value value, Request &request, bool voidAsNull = false);
napi_value DecodeValue(napi_env env, napi_value value, uint32_t session, uint32_t depth = 0);
std::vector<napi_value> CallArguments(napi_env env, napi_value arguments, uint32_t session);
} // namespace arkts
