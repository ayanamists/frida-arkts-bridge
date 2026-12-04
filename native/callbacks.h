#pragma once
#include "bridge_state.h"

namespace arkts {
void RejectCallbackDelivery(napi_env env, uint32_t id);
void ReapCallbacks(napi_env env, const std::set<uint32_t> &sessions, uint32_t discardedTicket = 0);
napi_value ExecuteCallback(napi_env env, const std::string &operation, napi_value input, Request &request);
} // namespace arkts
