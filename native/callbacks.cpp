#include "callbacks.h"
#include "napi_values.h"
#include "value_codec.h"

namespace arkts {
void DecrementPendingCallbackCount(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto it = state.pendingCallbackCounts.find(session);
  if (it != state.pendingCallbackCounts.end() && it->second > 0) {
    if (--it->second == 0)
      state.pendingCallbackCounts.erase(it);
  }
}

using CallbackCallEntry = std::map<uint32_t, CallbackCall>::iterator;

CallbackCallEntry FinishCallbackCall(napi_env env, CallbackCallEntry entry, bool reject, napi_value value) {
  const auto &call = entry->second;
  if (call.ticket == 0)
    DecrementPendingCallbackCount(call.callback.session);
  Check(reject ? napi_reject_deferred(env, call.deferred, value)
               : napi_resolve_deferred(env, call.deferred, value));
  if (call.arguments != nullptr)
    napi_delete_reference(env, call.arguments);
  return state.callbackCalls.erase(entry);
}

napi_value CallbackError(napi_env env, const char *code, const std::string &message) {
  napi_value error;
  Check(napi_create_error(env, String(env, code), String(env, message), &error));
  return error;
}

void RejectCallbackDelivery(napi_env env, uint32_t id) {
  auto call = state.callbackCalls.find(id);
  if (call == state.callbackCalls.end())
    return;
  FinishCallbackCall(env, call, true,
                     CallbackError(env, "CALLBACK_UNDELIVERED", "Callback could not be delivered"));
}

void ReapCallbacks(napi_env env, const std::set<uint32_t> &sessions, uint32_t discardedTicket) {
  for (auto i = state.callbacks.begin(); i != state.callbacks.end();) {
    const auto &callback = i->second;
    bool keep;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      keep = sessions.count(i->first.first) != 0 && callback.ticket != discardedTicket &&
             (*callback.delivered || state.requests.count(callback.ticket) != 0);
    }
    if (keep) {
      ++i;
      continue;
    }
    napi_delete_reference(env, callback.function);
    i = state.callbacks.erase(i);
  }
  for (auto i = state.callbackCalls.begin(); i != state.callbackCalls.end();) {
    const auto &call = i->second;
    const bool closed = state.callbacks.count({call.callback.session, call.callback.id}) == 0;
    bool lost = false;
    if (call.delivered) {
      std::lock_guard<std::mutex> lock(state.mutex);
      lost = !*call.delivered && state.requests.count(call.ticket) == 0;
    }
    if (closed || lost) {
      const char *code = closed ? "CALLBACK_CLOSED" : "CALLBACK_UNDELIVERED";
      i = FinishCallbackCall(env, i, true, CallbackError(env, code, "Gadget callback is unavailable"));
    } else {
      ++i;
    }
  }
}

napi_value InvokeScriptCallback(napi_env env, napi_callback_info info) {
  try {
    size_t count = 33;
    napi_value values[33];
    void *data = nullptr;
    Check(napi_get_cb_info(env, info, &count, values, nullptr, &data));
    if (count > 32)
      throw Error{"ARGUMENT_MISMATCH", "At most 32 callback arguments are supported"};
    const auto token = *static_cast<const CallbackToken *>(data);
    bool active;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      active = state.sessions.count(token.session) != 0;
    }
    if (!active || state.callbacks.count({token.session, token.id}) == 0)
      throw Error{"CALLBACK_CLOSED", "Gadget callback has been released"};
    if (state.callbackCalls.size() >= kMaxRequests || state.nextCallbackCall == 0)
      throw Error{"SIZE_LIMIT", "Too many pending Gadget callbacks"};

    napi_value arguments, promise;
    Check(napi_create_array_with_length(env, count, &arguments));
    for (uint32_t i = 0; i < count; i++)
      Check(napi_set_element(env, arguments, i, values[i]));
    const uint32_t id = state.nextCallbackCall++;
    auto call = state.callbackCalls.emplace(id, CallbackCall{token, nullptr, nullptr, 0, {}}).first;
    try {
      Check(napi_create_reference(env, arguments, 1, &call->second.arguments));
      Check(napi_create_promise(env, &call->second.deferred, &promise));
    } catch (...) {
      if (call->second.arguments != nullptr)
        napi_delete_reference(env, call->second.arguments);
      state.callbackCalls.erase(call);
      throw;
    }
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      state.pendingCallbackCounts[token.session]++;
    }
    return promise;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  } catch (...) {
    napi_throw_error(env, "NAPI_ERROR", "Could not queue Gadget callback");
    return nullptr;
  }
}

void DeleteCallbackToken(napi_env, void *data, void *) { delete static_cast<CallbackToken *>(data); }

napi_value ExecuteCallback(napi_env env, const std::string &operation, napi_value input, Request &request) {
  napi_value result;
  if (operation == "callback.take") {
    for (auto &entry : state.callbackCalls) {
      auto &call = entry.second;
      if (call.callback.session != request.session || call.ticket != 0)
        continue;
      if (!request.delivered)
        request.delivered = std::make_shared<bool>(false);
      call.delivered = request.delivered;
      call.ticket = request.id;
      DecrementPendingCallbackCount(call.callback.session);
      request.callbackDelivery = entry.first;
      napi_value arguments, wire;
      Check(napi_get_reference_value(env, call.arguments, &arguments));
      const uint32_t count = ArraySize(env, arguments);
      Check(napi_create_array_with_length(env, count, &wire));
      for (uint32_t i = 0; i < count; i++)
        Check(napi_set_element(env, wire, i, EncodeValue(env, Element(env, arguments, i), request)));
      Check(napi_delete_reference(env, call.arguments));
      call.arguments = nullptr;
      result = Object(env);
      SetNumber(env, result, "id", entry.first);
      SetNumber(env, result, "callback", call.callback.id);
      Set(env, result, "arguments", wire);
      return result;
    }
    Check(napi_get_null(env, &result));
    return result;
  }
  uint32_t id;
  Check(napi_get_value_uint32(env, Get(env, input, "id"), &id));
  if (operation == "callback.register") {
    if (state.callbacks.size() >= kMaxCallbacks)
      throw Error{"SIZE_LIMIT", "Too many Gadget callbacks"};
    if (!request.delivered)
      request.delivered = std::make_shared<bool>(false);
    auto registration = state.callbacks.emplace(std::make_pair(request.session, id),
                                                CallbackRegistration{nullptr, request.id, request.delivered});
    if (!registration.second)
      throw Error{"INVALID_REGISTRATION", "Duplicate Gadget callback"};
    try {
      auto token = std::make_unique<CallbackToken>(CallbackToken{request.session, id});
      napi_value function;
      Check(napi_create_function(env, "fridaCallback", NAPI_AUTO_LENGTH, InvokeScriptCallback, token.get(),
                                 &function));
      Check(napi_add_finalizer(env, function, token.get(), DeleteCallbackToken, nullptr, nullptr));
      token.release();
      Check(napi_create_reference(env, function, 1, &registration.first->second.function));
    } catch (...) {
      state.callbacks.erase(registration.first);
      throw;
    }
    request.callbackRegistration = true;
  } else if (operation == "callback.release") {
    auto registration = state.callbacks.find({request.session, id});
    if (registration == state.callbacks.end())
      throw Error{"CALLBACK_CLOSED", "Callback has been released"};
    Check(napi_delete_reference(env, registration->second.function));
    state.callbacks.erase(registration);
    std::set<uint32_t> sessions;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      sessions = state.sessions;
    }
    ReapCallbacks(env, sessions);
  } else if (operation == "callback.resolve" || operation == "callback.reject") {
    auto call = state.callbackCalls.find(id);
    if (call == state.callbackCalls.end() || call->second.callback.session != request.session)
      throw Error{"CALLBACK_CLOSED", "Callback invocation is no longer pending"};
    if (operation == "callback.resolve") {
      FinishCallbackCall(env, call, false, DecodeValue(env, Get(env, input, "value"), request.session));
    } else {
      const auto message = Text(env, Get(env, input, "message"));
      FinishCallbackCall(env, call, true, CallbackError(env, "CALLBACK_REJECTED", message));
    }
  } else {
    throw Error{"UNSUPPORTED_OPERATION", "Unknown callback operation"};
  }
  Check(napi_get_boolean(env, true, &result));
  return result;
}

} // namespace arkts
