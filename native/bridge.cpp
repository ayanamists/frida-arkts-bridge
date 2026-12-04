#include "bridge_state.h"
#include "napi_values.h"
#include <iterator>
#include <unistd.h>

namespace arkts {
namespace {
void Cleanup(void *) {
  napi_threadsafe_function queue;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.ready = false;
    state.sessions.clear();
    state.requests.clear();
    state.pendingCallbackCounts.clear();
    state.pendingObjectReaps.clear();
    queue = state.queue;
    state.queue = nullptr;
  }
  for (const auto &root : state.roots)
    napi_delete_reference(state.env, root.second.receiver);
  state.roots.clear();
  state.methods.clear();
  for (const auto &method : state.discovered) {
    napi_delete_reference(state.env, method.second.receiver);
    napi_delete_reference(state.env, method.second.function);
  }
  state.discovered.clear();
  for (const auto &item : state.liveObjects)
    napi_delete_reference(state.env, item.second.receiver);
  state.liveObjects.clear();
  for (const auto &entry : state.callbacks)
    napi_delete_reference(state.env, entry.second.function);
  state.callbacks.clear();
  napi_value undefined;
  const bool canReject = napi_get_undefined(state.env, &undefined) == napi_ok;
  for (const auto &entry : state.callbackCalls) {
    if (entry.second.arguments != nullptr)
      napi_delete_reference(state.env, entry.second.arguments);
    if (canReject)
      napi_reject_deferred(state.env, entry.second.deferred, undefined);
  }
  state.callbackCalls.clear();
  for (const auto &type : state.heapTypes) {
    napi_delete_reference(state.env, type.prototype);
    napi_delete_reference(state.env, type.constructor);
  }
  state.heapTypes.clear();
  if (state.snapshotter != nullptr)
    napi_delete_reference(state.env, state.snapshotter);
  state.snapshotter = nullptr;
  for (const auto &snapshot : state.snapshots)
    close(snapshot.second.fd);
  state.snapshots.clear();
  if (queue != nullptr)
    napi_release_threadsafe_function(queue, napi_tsfn_abort);
}

void Initialize(napi_env env) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.env != nullptr) {
    if (state.env != env || state.owner != Tid())
      throw Error{"WRONG_ENVIRONMENT", "Only one registering ArkTS environment is currently supported"};
    return;
  }
  napi_threadsafe_function queue;
  Check(napi_create_threadsafe_function(env, nullptr, nullptr, String(env, "frida-arkts-bridge"),
                                        kMaxRequests, 1, nullptr, nullptr, nullptr, Dispatch, &queue));
  Check(napi_unref_threadsafe_function(env, queue));
  Check(napi_add_env_cleanup_hook(env, Cleanup, nullptr));
  state.env = env;
  state.owner = Tid();
  state.queue = queue;
  state.ready = true;
}

napi_value RegisterRoot(napi_env env, napi_callback_info info) {
  try {
    size_t argc = 4;
    napi_value argv[4];
    Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (argc != 4)
      throw Error{"INVALID_REGISTRATION", "Expected root name, receiver, kind and method metadata"};
    Initialize(env);
    const std::string root = Text(env, argv[0]), kind = Text(env, argv[2]);
    if (root.empty() || root.size() > 128 ||
        root.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
            std::string::npos)
      throw Error{"INVALID_REGISTRATION", "Invalid root identity"};
    if (state.roots.count(root) != 0)
      throw Error{"INVALID_REGISTRATION", "Root identity is already registered"};
    napi_valuetype type;
    Check(napi_typeof(env, argv[1], &type));
    if (!((kind == "static" && type == napi_function) || (kind == "instance" && type == napi_object)))
      throw Error{"INVALID_REGISTRATION",
                  "Expected a class for static methods or an object for instance methods"};
    uint32_t count = ArraySize(env, argv[3]);
    if (count == 0 || state.methods.size() + count > kMaxMethods)
      throw Error{"INVALID_REGISTRATION", "Invalid method count"};
    std::map<std::string, Method> methods;
    for (uint32_t i = 0; i < count; i++) {
      napi_value descriptor = Element(env, argv[3], i);
      Method method;
      method.root = root;
      method.kind = kind;
      method.name = Text(env, Get(env, descriptor, "name"));
      method.result = Text(env, Get(env, descriptor, "returnType"));
      if (method.name.empty() || method.name.size() > 128 ||
          method.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$") !=
              std::string::npos)
        throw Error{"INVALID_REGISTRATION", "Invalid method name"};
      napi_value function = Get(env, argv[1], method.name.c_str());
      Check(napi_typeof(env, function, &type));
      if (type != napi_function)
        throw Error{"INVALID_REGISTRATION", "Registered property is not a function"};
      if (!SupportedType(method.result, true))
        throw Error{"UNSUPPORTED_TYPE", "Unsupported return type"};
      napi_value parameters = Get(env, descriptor, "parameters");
      uint32_t n = ArraySize(env, parameters);
      if (n > 16)
        throw Error{"INVALID_REGISTRATION", "Too many parameters"};
      method.id = root + "::" + method.name + "(";
      for (uint32_t j = 0; j < n; j++) {
        const std::string parameter = Text(env, Element(env, parameters, j));
        if (!SupportedType(parameter, false))
          throw Error{"UNSUPPORTED_TYPE", "Unsupported parameter type"};
        method.parameters.push_back(parameter);
        method.id += (j == 0 ? "" : ",") + parameter;
      }
      method.id += ")";
      if (!methods.emplace(method.id, method).second)
        throw Error{"INVALID_REGISTRATION", "Duplicate method identity"};
    }
    napi_ref receiver;
    Check(napi_create_reference(env, argv[1], 1, &receiver));
    state.roots.emplace(root, Root{receiver, kind});
    state.methods.insert(methods.begin(), methods.end());
    napi_value result;
    Check(napi_get_undefined(env, &result));
    return result;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  }
}

napi_value RegisterHeapType(napi_env env, napi_callback_info info) {
  try {
    size_t argc = 2;
    napi_value argv[2];
    Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (argc != 2 || TypeOf(env, argv[0]) != napi_object || TypeOf(env, argv[1]) != napi_function)
      throw Error{"INVALID_REGISTRATION", "Expected a type descriptor and its class constructor"};
    Initialize(env);
    HeapType type{SelectorField(env, argv[0], "name", true), SelectorField(env, argv[0], "module", true),
                  SelectorField(env, argv[0], "file", true), nullptr, nullptr};
    if (state.heapTypes.size() >= kMaxHeapTypes)
      throw Error{"SIZE_LIMIT", "Too many registered heap types"};
    for (const auto &item : state.heapTypes)
      if (item.name == type.name && item.module == type.module && item.file == type.file)
        throw Error{"INVALID_REGISTRATION", "Heap type identity is already registered"};
    napi_value prototype = Get(env, argv[1], "prototype");
    if (TypeOf(env, prototype) != napi_object)
      throw Error{"INVALID_REGISTRATION", "The constructor does not have an object prototype"};
    napi_value result;
    Check(napi_get_undefined(env, &result));
    state.heapTypes.reserve(state.heapTypes.size() + 1);
    Check(napi_create_reference(env, prototype, 1, &type.prototype));
    const napi_status status = napi_create_reference(env, argv[1], 1, &type.constructor);
    if (status != napi_ok) {
      napi_delete_reference(env, type.prototype);
      Check(status);
    }
    state.heapTypes.push_back(std::move(type));
    return result;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  }
}

napi_value Attach(napi_env env, napi_callback_info) {
  try {
    Initialize(env);
    napi_value result;
    Check(napi_get_undefined(env, &result));
    return result;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  }
}

napi_value RegisterHeapSnapshotter(napi_env env, napi_callback_info info) {
  try {
    size_t argc = 1;
    napi_value argv[1];
    Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (argc != 1)
      throw Error{"INVALID_REGISTRATION", "Expected a snapshot provider"};
    Initialize(env);
    napi_valuetype type;
    Check(napi_typeof(env, argv[0], &type));
    if (type != napi_function || state.snapshotter != nullptr)
      throw Error{"INVALID_REGISTRATION",
                  "Snapshot provider must be a function and may only be registered once"};
    Check(napi_create_reference(env, argv[0], 1, &state.snapshotter));
    napi_value result;
    Check(napi_get_undefined(env, &result));
    return result;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  }
}

napi_value RegisterDiscoveryRoot(napi_env env, napi_callback_info info) {
  try {
    size_t argc = 3;
    napi_value argv[3];
    Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
    if (argc != 3)
      throw Error{"INVALID_REGISTRATION", "Expected a name, receiver and kind"};
    Initialize(env);
    const std::string name = Text(env, argv[0]), kind = Text(env, argv[2]);
    if (name.empty() || name.size() > 128 ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
            std::string::npos ||
        state.roots.count(name) != 0)
      throw Error{"INVALID_REGISTRATION", "Invalid or duplicate discovery root"};
    if (state.roots.size() >= 64)
      throw Error{"SIZE_LIMIT", "Too many registered roots"};
    napi_valuetype type;
    Check(napi_typeof(env, argv[1], &type));
    if (!((kind == "static" && type == napi_function) || (kind == "instance" && type == napi_object)))
      throw Error{"INVALID_REGISTRATION", "Invalid discovery root receiver"};
    napi_ref ref;
    Check(napi_create_reference(env, argv[1], 1, &ref));
    state.roots.emplace(name, Root{ref, kind});
    napi_value result;
    Check(napi_get_undefined(env, &result));
    return result;
  } catch (const Error &error) {
    ClearException(env);
    napi_throw_error(env, error.code.c_str(), error.message.c_str());
    return nullptr;
  }
}

napi_value Init(napi_env env, napi_value exports) {
  const napi_property_descriptor methods[] = {
      {"attach", nullptr, Attach, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"registerRoot", nullptr, RegisterRoot, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"registerHeapSnapshotter", nullptr, RegisterHeapSnapshotter, nullptr, nullptr, nullptr, napi_default,
       nullptr},
      {"registerDiscoveryRoot", nullptr, RegisterDiscoveryRoot, nullptr, nullptr, nullptr, napi_default,
       nullptr},
      {"registerHeapType", nullptr, RegisterHeapType, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  if (napi_define_properties(env, exports, std::size(methods), methods) != napi_ok)
    return nullptr;
  return exports;
}

napi_module module = {1, 0, nullptr, Init, "arktsbridge", nullptr, {0}};

__attribute__((constructor)) void Register() { napi_module_register(&module); }
} // namespace

} // namespace arkts
