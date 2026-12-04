#include "bridge_state.h"
#include "byte_views.h"
#include "callbacks.h"
#include "object_inspection.h"
#include "runtime_discovery.h"
#include "stock_heap.h"
#include "value_codec.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <napi/native_api.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace arkts {
namespace {
struct ScopedFd {
  int value;

  explicit ScopedFd(int value) : value(value) {}

  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;

  ~ScopedFd() {
    if (value >= 0)
      close(value);
  }

  int release() {
    const int fd = value;
    value = -1;
    return fd;
  }
};

template <typename Respond> void FinishRequest(napi_env env, Request &request, Respond respond);

std::shared_ptr<Request> PendingRequest(uint32_t id) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto pending = state.requests.find(id);
  if (pending == state.requests.end() || pending->second->ready)
    return {};
  return pending->second;
}

template <bool Rejected> napi_value PromiseSettled(napi_env env, napi_callback_info info) {
  size_t count = 1;
  napi_value value;
  void *data = nullptr;
  if (napi_get_cb_info(env, info, &count, &value, nullptr, &data) != napi_ok)
    return nullptr;
  if (count == 0 && napi_get_undefined(env, &value) != napi_ok)
    return nullptr;
  const auto request = PendingRequest(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(data)));
  if (!request)
    return nullptr;
  FinishRequest(env, *request, [&] {
    if constexpr (Rejected) {
      throw CaptureArkException(env, value, "ARKTS_REJECTION", "ArkTS Promise rejected");
    }
    return EncodeValue(env, value, *request);
  });
  return nullptr;
}

napi_value WaitPromise(napi_env env, napi_value promise, Request &request) {
  napi_value global;
  Check(napi_get_global(env, &global));
  const napi_value then = Get(env, Get(env, Get(env, global, "Promise"), "prototype"), "then");
  // The data is a request ID. Cancelled tickets leave no native state in a
  // reaction that might run after the Gadget session closes.
  auto data = reinterpret_cast<void *>(static_cast<uintptr_t>(request.id));
  napi_value handlers[2], chained;
  Check(
      napi_create_function(env, "fridaResolve", NAPI_AUTO_LENGTH, PromiseSettled<false>, data, &handlers[0]));
  Check(napi_create_function(env, "fridaReject", NAPI_AUTO_LENGTH, PromiseSettled<true>, data, &handlers[1]));
  CheckCall(env, napi_call_function(env, promise, then, 2, handlers, &chained));
  return nullptr;
}

bool ShouldWait(napi_env env, napi_value input) {
  napi_value option = Get(env, input, "awaitResult");
  if (TypeOf(env, option) == napi_undefined)
    return true;
  bool wait;
  Check(napi_get_value_bool(env, option, &wait));
  return wait;
}

napi_value InvokeValue(napi_env env, napi_value receiver, napi_value function, napi_value arguments,
                       Request &request, bool wait) {
  auto values = CallArguments(env, arguments, request.session);
  napi_value result;
  CheckCall(env, napi_call_function(env, receiver, function, values.size(), values.data(), &result));
  if (wait && TypeOf(env, result) == napi_object) {
    bool promise;
    Check(napi_is_promise(env, result, &promise));
    if (promise)
      return WaitPromise(env, result, request);
  }
  return EncodeValue(env, result, request, false);
}

napi_value MethodInfo(napi_env env, const Method &method) {
  napi_value info = Object(env), parameters;
  SetText(env, info, "id", method.id);
  SetText(env, info, "root", method.root);
  SetText(env, info, "name", method.name);
  SetText(env, info, "kind", method.kind);
  SetText(env, info, "returnType", method.result);
  SetText(env, info, "source", "app-registration");
  Check(napi_create_array_with_length(env, method.parameters.size(), &parameters));
  for (uint32_t i = 0; i < method.parameters.size(); i++)
    Check(napi_set_element(env, parameters, i, String(env, method.parameters[i])));
  Set(env, info, "parameters", parameters);
  return info;
}

// An explicitly enabled runtime can also provide the live query itself.
void ReapLiveObjects(napi_env env, uint32_t discardedTicket = 0) {
  std::vector<std::pair<uint32_t, uint32_t>> explicitReaps;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    explicitReaps.swap(state.pendingObjectReaps);
  }
  for (const auto &entry : explicitReaps) {
    auto found = state.liveObjects.find(entry.second);
    if (found != state.liveObjects.end() && found->second.session == entry.first) {
      napi_delete_reference(env, found->second.receiver);
      state.liveObjects.erase(found);
    }
  }
  for (auto i = state.liveObjects.begin(); i != state.liveObjects.end();) {
    const auto &object = i->second;
    bool keep;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      keep = state.sessions.count(object.session) != 0 && object.ticket != discardedTicket &&
             (*object.delivered || state.requests.count(object.ticket) != 0);
    }
    if (keep) {
      ++i;
    } else {
      napi_delete_reference(env, object.receiver);
      i = state.liveObjects.erase(i);
    }
  }
}

void ReapDiscovered(napi_env env, uint32_t discardedTicket = 0) {
  for (auto i = state.discovered.begin(); i != state.discovered.end();) {
    const auto &method = i->second;
    bool keep;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      keep = state.sessions.count(method.session) != 0 && method.ticket != discardedTicket &&
             (*method.delivered || state.requests.count(method.ticket) != 0);
    }
    if (!keep) {
      napi_delete_reference(env, method.receiver);
      napi_delete_reference(env, method.function);
      i = state.discovered.erase(i);
    } else
      ++i;
  }
}

void ReapResources(napi_env env) {
  ReapLiveObjects(env);
  ReapDiscovered(env);
  std::set<uint32_t> sessions;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    sessions = state.sessions;
  }
  ReapCallbacks(env, sessions);
  for (auto i = state.snapshots.begin(); i != state.snapshots.end();) {
    if (sessions.count(i->second.session) == 0) {
      close(i->second.fd);
      i = state.snapshots.erase(i);
    } else
      ++i;
  }
}

napi_value DiscoverMethods(napi_env env, napi_value receiver, const std::string &root,
                           const std::string &kind, Request &request) {
  napi_value methods;
  Check(napi_create_array(env, &methods));
  uint32_t index = 0, skipped = 0;
  std::map<std::string, DiscoveredMethod> staged;
  try {
    const bool truncated = WalkPropertyDescriptors(
        env, receiver, kind == "global", [&](const std::string &name, uint32_t depth, const auto &describe) {
          if (name == "constructor" || name == "caller" || name == "arguments")
            return true;
          napi_value function = DescriptorValue(env, describe());
          if (function == nullptr) {
            skipped++;
            return true;
          }
          if (TypeOf(env, function) != napi_function)
            return true;
          if (index == 256 || state.discovered.size() + staged.size() >= 1024 || state.next_discovery == 0)
            return false;
          const std::string id =
              "discovered:" + std::to_string(request.session) + ":" + std::to_string(state.next_discovery++);
          if (!request.delivered)
            request.delivered = std::make_shared<bool>(false);
          auto &handle = staged
                             .emplace(id, DiscoveredMethod{request.session, request.id, request.delivered,
                                                           nullptr, nullptr})
                             .first->second;
          Check(napi_create_reference(env, receiver, 1, &handle.receiver));
          Check(napi_create_reference(env, function, 1, &handle.function));
          napi_value method = Object(env), unknown;
          Check(napi_get_null(env, &unknown));
          SetText(env, method, "id", id);
          SetText(env, method, "name", name);
          SetText(env, method, "root", root);
          SetText(env, method, "kind", kind);
          SetText(env, method, "source", "runtime-property-descriptor");
          SetNumber(env, method, "declaringDepth", depth);
          Set(env, method, "parameters", unknown);
          Set(env, method, "returnType", unknown);
          Check(napi_set_element(env, methods, index++, method));
          return true;
        });
    napi_value result = Object(env);
    Set(env, result, "methods", methods);
    SetBool(env, result, "truncated", truncated);
    SetNumber(env, result, "skippedAccessors", skipped);
    SetText(env, result, "coverage",
            kind == "global" ? "napi-global-own-properties" : "root-and-prototype-properties");
    if (Text(env, Json(env, "stringify", result)).size() > kMaxBytes - 1024)
      throw Error{"SIZE_LIMIT", "Discovery metadata exceeds the transport limit"};
    state.discovered.merge(staged);
    return result;
  } catch (...) {
    ClearException(env);
    for (const auto &method : staged) {
      if (method.second.receiver != nullptr)
        napi_delete_reference(env, method.second.receiver);
      if (method.second.function != nullptr)
        napi_delete_reference(env, method.second.function);
    }
    throw;
  }
}

napi_value ExecuteObject(napi_env env, const std::string &operation, napi_value input, Request &request) {
  if (operation == "heap.object.releaseMany") {
    napi_value list = Get(env, input, "objects");
    const uint32_t count = ArraySize(env, list);
    if (count > kMaxLiveObjects)
      throw Error{"SIZE_LIMIT", "Too many object IDs to release"};
    uint32_t released = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t id = 0;
      Check(napi_get_value_uint32(env, Element(env, list, i), &id));
      auto found = state.liveObjects.find(id);
      if (found != state.liveObjects.end() && found->second.session == request.session) {
        napi_delete_reference(env, found->second.receiver);
        state.liveObjects.erase(found);
        released++;
      }
    }
    napi_value result;
    Check(napi_create_uint32(env, released, &result));
    return result;
  }
  napi_value token = Get(env, input, "object");
  napi_value receiver = ResolveObject(env, token, request.session);
  if (operation == "heap.object.inspect")
    return InspectLiveObject(env, receiver, input);
  if (operation == "heap.object.dump") {
    const uint32_t maxDepth = OptionalUint32(env, input, "depth", 2, 8);
    const uint32_t maxKeys = OptionalUint32(env, input, "maxKeys", 64, 512);
    const uint32_t maxItems = OptionalUint32(env, input, "maxItems", 64, 512);
    const size_t maxStringBytes = OptionalUint32(env, input, "maxStringBytes", 1024, 65536);
    size_t textBudget = 512 * 1024;
    std::vector<napi_value> visiting;
    return DumpValue(env, receiver, maxDepth, maxKeys, maxItems, maxStringBytes, textBudget, visiting, 0);
  }
  if (operation == "heap.object.discover") {
    uint32_t id;
    Check(napi_get_value_uint32(env, token, &id));
    const auto kind = TypeOf(env, receiver) == napi_function ? "static" : "instance";
    return DiscoverMethods(env, receiver, "object:" + std::to_string(id), kind, request);
  }
  if (operation == "heap.object.release") {
    uint32_t id;
    Check(napi_get_value_uint32(env, token, &id));
    auto found = state.liveObjects.find(id);
    Check(napi_delete_reference(env, found->second.receiver));
    state.liveObjects.erase(found);
    napi_value result;
    Check(napi_get_boolean(env, true, &result));
    return result;
  }
  if (operation == "heap.object.same") {
    napi_value other = ResolveObject(env, Get(env, input, "other"), request.session);
    bool equal;
    Check(napi_strict_equals(env, receiver, other, &equal));
    napi_value result;
    Check(napi_get_boolean(env, equal, &result));
    return result;
  }
  if (operation == "heap.object.instanceOf") {
    napi_value ctor = nullptr;
    napi_value otherToken = Get(env, input, "other");
    if (TypeOf(env, otherToken) != napi_undefined) {
      ctor = ResolveObject(env, otherToken, request.session);
    } else {
      const auto type = ResolveType(env, Get(env, input, "selector"));
      ctor = type.constructor;
    }
    if (TypeOf(env, ctor) != napi_function)
      throw Error{"ARGUMENT_MISMATCH", "Expected a class constructor for instanceOf"};
    bool matched = false;
    CheckCall(env, napi_instanceof(env, receiver, ctor, &matched));
    napi_value result;
    Check(napi_get_boolean(env, matched, &result));
    return result;
  }
  if (operation == "heap.object.toString") {
    napi_value text;
    CheckCall(env, napi_coerce_to_string(env, receiver, &text));
    return String(env, Text(env, text));
  }
  if (operation == "heap.object.wait") {
    bool promise;
    Check(napi_is_promise(env, receiver, &promise));
    if (!promise)
      throw Error{"ARGUMENT_MISMATCH", "Expected an ArkTS Promise"};
    return WaitPromise(env, receiver, request);
  }
  if (operation == "heap.object.has" || operation == "heap.object.delete") {
    napi_value key = Get(env, input, "property");
    if (TypeOf(env, key) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a property name"};
    bool ok = false;
    if (operation == "heap.object.has") {
      const bool ownOnly = OptionalBool(env, input, "ownOnly", false);
      CheckCall(env, ownOnly ? napi_has_own_property(env, receiver, key, &ok)
                             : napi_has_property(env, receiver, key, &ok));
    } else {
      CheckCall(env, napi_delete_property(env, receiver, key, &ok));
    }
    napi_value result;
    Check(napi_get_boolean(env, ok, &result));
    return result;
  }
  if (operation == "heap.object.keys") {
    const bool enumerableOnly = OptionalBool(env, input, "enumerableOnly", false);
    const napi_key_filter filter = static_cast<napi_key_filter>(
        napi_key_skip_symbols | (enumerableOnly ? napi_key_enumerable : napi_key_all_properties));
    napi_value names;
    Check(napi_get_all_property_names(env, receiver, napi_key_own_only, filter, napi_key_numbers_to_strings,
                                      &names));
    if (ArraySize(env, names) > 8192)
      throw Error{"SIZE_LIMIT", "Object has too many own keys"};
    return names;
  }
  if (operation == "heap.object.get" || operation == "heap.object.set") {
    napi_value key = Get(env, input, "property");
    if (TypeOf(env, key) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a property name"};
    if (operation == "heap.object.set") {
      napi_value value = DecodeValue(env, Get(env, input, "value"), request.session);
      CheckCall(env, napi_set_property(env, receiver, key, value));
      napi_value result;
      Check(napi_get_boolean(env, true, &result));
      return result;
    }
    napi_value value;
    CheckCall(env, napi_get_property(env, receiver, key, &value));
    return EncodeValue(env, value, request);
  }
  if (operation == "heap.object.bytes" || operation == "heap.object.writeBytes") {
    uint8_t *raw = nullptr;
    size_t byteLength = 0;
    std::string viewName;
    if (!SafeBytesInfo(env, receiver, raw, byteLength, viewName))
      throw Error{"ARGUMENT_MISMATCH", "Expected an ArrayBuffer, TypedArray, or DataView"};
    const uint32_t offset = OptionalUint32(env, input, "offset", 0, 0xffffffffu);
    if (offset > byteLength)
      throw Error{"ARGUMENT_MISMATCH", "Byte offset out of range"};
    if (operation == "heap.object.writeBytes") {
      const auto bytes = DecodeBase64(Text(env, Get(env, input, "base64")));
      if (bytes.size() > byteLength - offset)
        throw Error{"ARGUMENT_MISMATCH", "Write exceeds buffer length"};
      if (!bytes.empty() && raw != nullptr)
        std::memcpy(raw + offset, bytes.data(), bytes.size());
      napi_value result;
      Check(napi_create_uint32(env, static_cast<uint32_t>(bytes.size()), &result));
      return result;
    }
    const uint32_t maxChunk = 1024 * 1024;
    const uint32_t remaining = static_cast<uint32_t>(std::min<size_t>(byteLength - offset, maxChunk));
    const uint32_t length = OptionalUint32(env, input, "length", remaining, maxChunk);
    if (length > byteLength - offset)
      throw Error{"ARGUMENT_MISMATCH", "Byte slice length out of range"};
    napi_value result = Object(env);
    SetText(env, result, "view", viewName);
    SetNumber(env, result, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLength, 0xffffffffu)));
    SetNumber(env, result, "offset", offset);
    SetNumber(env, result, "length", length);
    SetText(env, result, "base64",
            (length > 0 && raw != nullptr) ? EncodeBase64(raw + offset, length) : std::string{});
    return result;
  }
  if (operation == "heap.object.items") {
    const uint32_t size = ArraySize(env, receiver);
    uint32_t offset, limit;
    Check(napi_get_value_uint32(env, Get(env, input, "offset"), &offset));
    Check(napi_get_value_uint32(env, Get(env, input, "limit"), &limit));
    if (offset > size || limit > 4096)
      throw Error{"ARGUMENT_MISMATCH", "Invalid array slice"};
    const uint32_t count = std::min(size - offset, limit);
    napi_value result;
    Check(napi_create_array_with_length(env, count, &result));
    for (uint32_t i = 0; i < count; i++) {
      napi_value value;
      CheckCall(env, napi_get_element(env, receiver, offset + i, &value));
      Check(napi_set_element(env, result, i, EncodeValue(env, value, request)));
    }
    return result;
  }
  if (operation == "heap.object.construct" || operation == "heap.object.call") {
    if (TypeOf(env, receiver) != napi_function)
      throw Error{"METHOD_NOT_FOUND", "Expected an ArkTS function"};
    napi_value arguments = Get(env, input, "arguments");
    if (operation == "heap.object.call") {
      napi_value thisArg;
      napi_value thisInput = Get(env, input, "thisArg");
      if (TypeOf(env, thisInput) != napi_undefined)
        thisArg = DecodeValue(env, thisInput, request.session);
      else
        Check(napi_get_undefined(env, &thisArg));
      return InvokeValue(env, thisArg, receiver, arguments, request, ShouldWait(env, input));
    }
    auto values = CallArguments(env, arguments, request.session);
    napi_value result;
    CheckCall(env, napi_new_instance(env, receiver, values.size(), values.data(), &result));
    return EncodeValue(env, result, request);
  }
  if (operation == "heap.object.invoke") {
    napi_value name = Get(env, input, "method"), function;
    if (TypeOf(env, name) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a method name"};
    CheckCall(env, napi_get_property(env, receiver, name, &function));
    if (TypeOf(env, function) != napi_function)
      throw Error{"METHOD_NOT_FOUND", "No callable property matches the method name"};
    return InvokeValue(env, receiver, function, Get(env, input, "arguments"), request,
                       ShouldWait(env, input));
  }
  if (operation == "heap.object.invokeSuper") {
    napi_value name = Get(env, input, "method");
    if (TypeOf(env, name) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a method name"};
    const uint32_t explicitDepth = OptionalUint32(env, input, "depth", 0, 32);
    const uint32_t startDepth =
        explicitDepth > 0 ? explicitDepth : (TypeOf(env, receiver) == napi_function ? 1 : 2);
    napi_value current = receiver;
    for (uint32_t d = 0; d < startDepth; d++) {
      napi_value next;
      Check(napi_get_prototype(env, current, &next));
      const auto nextType = TypeOf(env, next);
      if (nextType != napi_object && nextType != napi_function)
        throw Error{"METHOD_NOT_FOUND", "No superclass prototype at the requested depth"};
      current = next;
    }
    napi_value function = nullptr;
    if (explicitDepth > 0) {
      napi_value global;
      Check(napi_get_global(env, &global));
      napi_value objectCtor = Get(env, global, "Object");
      napi_value getDesc = Get(env, objectCtor, "getOwnPropertyDescriptor");
      napi_value args[2] = {current, name}, desc;
      Check(napi_call_function(env, objectCtor, getDesc, 2, args, &desc));
      if (TypeOf(env, desc) == napi_object)
        function = DescriptorValue(env, desc);
    } else {
      CheckCall(env, napi_get_property(env, current, name, &function));
    }
    if (function == nullptr || TypeOf(env, function) != napi_function)
      throw Error{"METHOD_NOT_FOUND", "No callable superclass method matches the name"};
    return InvokeValue(env, receiver, function, Get(env, input, "arguments"), request,
                       ShouldWait(env, input));
  }
  throw Error{"UNSUPPORTED_OPERATION", "Unknown live object operation"};
}

napi_value ListRoots(napi_env env) {
  napi_value result;
  Check(napi_create_array_with_length(env, state.roots.size() + 1, &result));
  uint32_t index = 0;
  for (const auto &item : state.roots) {
    napi_value root = Object(env);
    SetText(env, root, "name", item.first);
    SetText(env, root, "kind", item.second.kind);
    SetText(env, root, "source", "app-root-registration");
    Check(napi_set_element(env, result, index++, root));
  }
  napi_value global = Object(env);
  SetText(env, global, "name", "$global");
  SetText(env, global, "kind", "global");
  SetText(env, global, "source", "napi-global");
  Check(napi_set_element(env, result, index, global));
  return result;
}

napi_value DiscoverRootMethods(napi_env env, napi_value request, Request &transport) {
  const std::string root = Text(env, Get(env, request, "root"));
  napi_value receiver;
  std::string kind = "global";
  if (root == "$global") {
    Check(napi_get_global(env, &receiver));
  } else {
    auto found = state.roots.find(root);
    if (found == state.roots.end())
      throw Error{"ROOT_NOT_FOUND", "Unknown discovery root"};
    Check(napi_get_reference_value(env, found->second.receiver, &receiver));
    kind = found->second.kind;
  }
  return DiscoverMethods(env, receiver, root, kind, transport);
}

napi_value InvokeDiscoveredMethod(napi_env env, napi_value request, Request &transport, uint32_t session) {
  const std::string id = Text(env, Get(env, request, "method"));
  auto found = state.discovered.find(id);
  if (found == state.discovered.end() || found->second.session != session)
    throw Error{"METHOD_HANDLE_INVALID", "Discovered method is released or belongs to another session"};
  napi_value receiver, function;
  Check(napi_get_reference_value(env, found->second.receiver, &receiver));
  Check(napi_get_reference_value(env, found->second.function, &function));
  return InvokeValue(env, receiver, function, Get(env, request, "arguments"), transport,
                     ShouldWait(env, request));
}

napi_value ReleaseDiscoveredMethod(napi_env env, napi_value request, uint32_t session) {
  const std::string id = Text(env, Get(env, request, "method"));
  auto found = state.discovered.find(id);
  if (found == state.discovered.end() || found->second.session != session)
    throw Error{"METHOD_HANDLE_INVALID", "Discovered method is released or belongs to another session"};
  napi_delete_reference(env, found->second.receiver);
  napi_delete_reference(env, found->second.function);
  state.discovered.erase(found);
  napi_value result;
  Check(napi_get_boolean(env, true, &result));
  return result;
}

napi_value CaptureHeapSnapshot(napi_env env, uint32_t session) {
  if (state.snapshotter == nullptr)
    throw Error{"HEAP_UNAVAILABLE", "Register a runtime heap snapshot provider first"};
  if (state.snapshots.size() >= 4 || state.next_snapshot == 0)
    throw Error{"SIZE_LIMIT", "Release earlier heap snapshots before capturing another"};
  const uint32_t id = state.next_snapshot++;
  const std::string name = "frida-arkts-heap-" + std::to_string(getpid()) + "-" + std::to_string(id);
  napi_value callback, global, path_value, arg = String(env, name);
  Check(napi_get_reference_value(env, state.snapshotter, &callback));
  Check(napi_get_global(env, &global));
  napi_status status = napi_call_function(env, global, callback, 1, &arg, &path_value);
  bool pending;
  Check(napi_is_exception_pending(env, &pending));
  if (pending)
    throw Error{"HEAP_CAPTURE_FAILED", ExceptionMessage(env)};
  Check(status);
  const std::string path = Text(env, path_value);
  const std::string suffix = "/" + name + ".heapsnapshot";
  if (path.empty() || path[0] != '/' || path.find('\0') != std::string::npos || path.size() < suffix.size() ||
      path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0)
    throw Error{"HEAP_CAPTURE_FAILED", "Provider did not return the requested snapshot file"};
  ScopedFd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.value < 0)
    throw Error{"HEAP_CAPTURE_FAILED", "Cannot open runtime snapshot: " + path};
  struct stat file;
  if (fstat(fd.value, &file) != 0 || !S_ISREG(file.st_mode) || file.st_uid != getuid())
    throw Error{"HEAP_CAPTURE_FAILED", "Snapshot is not an App-owned regular file"};
  if (file.st_size <= 0 || file.st_size > 32 * 1024 * 1024) {
    unlink(path.c_str());
    throw Error{"SIZE_LIMIT", "Snapshot must be an App-owned regular file between 1 byte and 32 MiB"};
  }
  if (unlink(path.c_str()) != 0)
    throw Error{"HEAP_CAPTURE_FAILED", "Cannot unlink private heap snapshot"};
  napi_value result = Object(env);
  SetNumber(env, result, "id", id);
  SetNumber(env, result, "byteSize", file.st_size);
  SetText(env, result, "source", "runtime-heap-snapshot-provider");
  SetBool(env, result, "liveObjectHandles", false);
  state.snapshots.emplace(id, Snapshot{session, fd.value, static_cast<uint32_t>(file.st_size)});
  fd.release();
  return result;
}

napi_value ReadOrReleaseHeapSnapshot(napi_env env, napi_value request, uint32_t session,
                                     const std::string &operation) {
  uint32_t id;
  Check(napi_get_value_uint32(env, Get(env, request, "snapshot"), &id));
  auto found = state.snapshots.find(id);
  if (found == state.snapshots.end() || found->second.session != session)
    throw Error{"SNAPSHOT_INVALID", "Heap snapshot is released or belongs to another session"};
  if (operation == "heap.release") {
    close(found->second.fd);
    state.snapshots.erase(found);
    napi_value result;
    Check(napi_get_boolean(env, true, &result));
    return result;
  }
  uint32_t offset;
  Check(napi_get_value_uint32(env, Get(env, request, "offset"), &offset));
  if (offset > found->second.size)
    throw Error{"ARGUMENT_MISMATCH", "Snapshot offset is out of range"};
  std::string chunk(std::min<uint32_t>(16384, found->second.size - offset), '\0');
  const ssize_t n = pread(found->second.fd, chunk.data(), chunk.size(), offset);
  if (n < 0)
    throw Error{"HEAP_READ_FAILED", "Cannot read private runtime snapshot"};
  chunk.resize(n);
  // Never split a UTF-8 code point between JSON transport messages.
  if (offset + chunk.size() < found->second.size) {
    unsigned char next;
    while (!chunk.empty() && pread(found->second.fd, &next, 1, offset + chunk.size()) == 1 &&
           (next & 0xc0) == 0x80)
      chunk.pop_back();
  }
  napi_value result = Object(env);
  SetText(env, result, "data", chunk);
  SetNumber(env, result, "nextOffset", offset + chunk.size());
  return result;
}

napi_value ListMethods(napi_env env) {
  napi_value list;
  Check(napi_create_array_with_length(env, state.methods.size(), &list));
  uint32_t index = 0;
  for (const auto &item : state.methods)
    Check(napi_set_element(env, list, index++, MethodInfo(env, item.second)));
  return list;
}

napi_value GetCapabilities(napi_env env) {
  napi_value info = Object(env);
  SetText(env, info, "version", "0.4.0");
  SetText(env, info, "coverage", "registered-methods-and-root-property-discovery");
  SetText(env, info, "transport", "precompiled-napi-threadsafe-function");
  SetBool(env, info, "observation", false);
  SetBool(env, info, "objectInteraction", true);
  SetBool(env, info, "typeCatalog", true);
  SetBool(env, info, "runtimeClassDiscovery", HasStockHeapQuery());
  SetBool(env, info, "runtimeModuleDiscovery", HasStockHeapQuery());
  SetBool(env, info, "runtimeModuleExports", HasStockModuleExports());
  SetBool(env, info, "asynchronousResults", true);
  SetBool(env, info, "callbacks", true);
  SetBool(env, info, "subclassChoose", HasStockHeapQuery());
  SetBool(env, info, "binaryMarshaling", true);
  SetBool(env, info, "structuredErrors", true);
  SetNumber(env, info, "registeredCallbacks", state.callbacks.size());
  SetNumber(env, info, "pendingCallbacks", state.callbackCalls.size());
  SetBool(env, info, "nonPublicDiscovery", true);
  SetText(env, info, "discoveryCoverage", "registered-roots-and-napi-global-properties");
  SetBool(env, info, "privateSlotDiscovery", false);
  SetBool(env, info, "heapSnapshots", state.snapshotter != nullptr);
  SetText(env, info, "heapScope", "snapshot-provider-environment");
  napi_value tools, query;
  SetBool(env, info, "liveHeapChoose", HasStockHeapQuery() || GetLiveHeapQuery(env, tools, query));
  SetNumber(env, info, "registeredHeapTypes", state.heapTypes.size());
  SetNumber(env, info, "liveObjectHandles", state.liveObjects.size());
  SetNumber(env, info, "activeSnapshots", state.snapshots.size());
  SetNumber(env, info, "discoveredMethodHandles", state.discovered.size());
  SetNumber(env, info, "maxRequestBytes", kMaxBytes);
  SetNumber(env, info, "maxPendingRequests", kMaxRequests);
  // Transport counts are useful to verify session disposal after script unload.
  std::lock_guard<std::mutex> lock(state.mutex);
  SetNumber(env, info, "activeSessions", state.sessions.size());
  SetNumber(env, info, "pendingRequests", state.requests.size());
  return info;
}

napi_value Execute(napi_env env, napi_value request, Request &transport) {
  const uint32_t session = transport.session;
  const std::string operation = Text(env, Get(env, request, "operation"));
  if (operation == "roots")
    return ListRoots(env);
  if (operation == "discover")
    return DiscoverRootMethods(env, request, transport);
  if (operation == "invoke.discovered")
    return InvokeDiscoveredMethod(env, request, transport, session);
  if (operation == "discovery.release")
    return ReleaseDiscoveredMethod(env, request, session);
  if (operation == "heap.capture")
    return CaptureHeapSnapshot(env, session);
  if (operation == "heap.read" || operation == "heap.release")
    return ReadOrReleaseHeapSnapshot(env, request, session, operation);
  if (operation == "global.get") {
    napi_value global;
    Check(napi_get_global(env, &global));
    return EncodeReference(env, global, transport);
  }
  if (operation == "heap.choose")
    return ChooseLiveObjects(env, request, transport);
  if (operation == "heap.types")
    return ListHeapTypes(env, request);
  if (operation == "heap.type.use") {
    const auto type = ResolveType(env, Get(env, request, "selector"));
    return EncodeValue(env, type.constructor, transport);
  }
  if (operation == "vm.modules")
    return ListVmModules(env);
  if (operation == "vm.module.exports")
    return GetVmModuleExports(env, request, transport);
  if (operation.compare(0, 12, "heap.object.") == 0)
    return ExecuteObject(env, operation, request, transport);
  if (operation.compare(0, 9, "callback.") == 0)
    return ExecuteCallback(env, operation, request, transport);
  if (operation == "methods")
    return ListMethods(env);
  if (operation == "capabilities")
    return GetCapabilities(env);
  if (operation != "invoke")
    throw Error{"UNSUPPORTED_OPERATION", "Unknown bridge operation"};
  const std::string id = Text(env, Get(env, request, "method"));
  auto found = state.methods.find(id);
  if (found == state.methods.end())
    throw Error{"METHOD_NOT_FOUND", "No registered method has identity " + id};
  const Method &method = found->second;
  napi_value arguments = Get(env, request, "arguments");
  const uint32_t count = ArraySize(env, arguments);
  if (count != method.parameters.size())
    throw Error{"ARGUMENT_MISMATCH", "Incorrect argument count for " + id};
  std::vector<napi_value> values;
  for (uint32_t i = 0; i < count; i++) {
    napi_value value = Element(env, arguments, i);
    if (!Matches(env, value, method.parameters[i]))
      throw Error{"ARGUMENT_MISMATCH", "Argument " + std::to_string(i) + " must be " + method.parameters[i]};
    values.push_back(value);
  }
  napi_value receiver, result;
  Check(napi_get_reference_value(env, state.roots.at(method.root).receiver, &receiver));
  napi_value function = Get(env, receiver, method.name.c_str());
  const napi_status status =
      napi_call_function(env, receiver, function, values.size(), values.data(), &result);
  bool pending;
  Check(napi_is_exception_pending(env, &pending));
  if (pending) {
    napi_value exception;
    Check(napi_get_and_clear_last_exception(env, &exception));
    throw CaptureArkException(env, exception, "ARKTS_EXCEPTION", "ArkTS threw an exception");
  }
  Check(status);
  if (!Matches(env, result, method.result))
    throw Error{"RETURN_TYPE_MISMATCH", "Return value does not match " + method.result};
  if (method.result == "void")
    Check(napi_get_null(env, &result));
  return result;
}

template <typename Respond> void FinishRequest(napi_env env, Request &request, Respond respond) {
  std::string output;
  bool succeeded = false;
  try {
    napi_value response = Object(env);
    try {
      if (Tid() != state.owner)
        throw Error{"WRONG_THREAD", "NAPI callback left the registering thread"};
      napi_value result = respond();
      if (result == nullptr)
        return;
      Set(env, response, "result", result);
      SetBool(env, response, "ok", true);
      succeeded = true;
    } catch (const Error &error) {
      ClearException(env);
      SetBool(env, response, "ok", false);
      napi_value detail = Object(env);
      SetText(env, detail, "code", error.code);
      SetText(env, detail, "message", error.message);
      if (!error.arktsName.empty())
        SetText(env, detail, "arktsName", error.arktsName);
      if (!error.arktsCode.empty())
        SetText(env, detail, "arktsCode", error.arktsCode);
      if (!error.arktsStack.empty())
        SetText(env, detail, "arktsStack", error.arktsStack);
      Set(env, response, "error", detail);
    }
    SetNumber(env, response, "registrationThread", state.owner);
    SetNumber(env, response, "executionThread", Tid());
    SetNumber(env, response, "originThread", request.origin);
    output = Text(env, Json(env, "stringify", response));
  } catch (const Error &error) {
    succeeded = false;
    ClearException(env);
    output = error.code == "SIZE_LIMIT" ? "{\"ok\":false,\"error\":{\"code\":\"SIZE_LIMIT\",\"message\":"
                                          "\"Response exceeds the bridge limit\"}}"
                                        : "{\"ok\":false,\"error\":{\"code\":\"NAPI_ERROR\",\"message\":"
                                          "\"Unable to encode bridge response\"}}";
  } catch (...) {
    succeeded = false;
    ClearException(env);
    output =
        "{\"ok\":false,\"error\":{\"code\":\"NAPI_ERROR\",\"message\":\"Unexpected native bridge failure\"}}";
  }
  if (output.size() > kMaxBytes) {
    succeeded = false;
    output = "{\"ok\":false,\"error\":{\"code\":\"SIZE_LIMIT\",\"message\":\"Response exceeds the bridge "
             "limit\"}}";
  }
  auto reap = [&](uint32_t discard) {
    if (!request.delivered)
      return;
    ReapLiveObjects(env, discard);
    ReapDiscovered(env, discard);
    if (request.callbackRegistration) {
      try {
        std::set<uint32_t> sessions;
        {
          std::lock_guard<std::mutex> lock(state.mutex);
          sessions = state.sessions;
        }
        ReapCallbacks(env, sessions, discard);
      } catch (const Error &) {
        ClearException(env);
      }
    }
  };
  if (!succeeded)
    reap(request.id);
  if (!succeeded && request.callbackDelivery != 0) {
    try {
      RejectCallbackDelivery(env, request.callbackDelivery);
    } catch (const Error &) {
      ClearException(env);
    }
  }
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    request.output = std::move(output);
    request.ready = true;
  }
  if (succeeded)
    reap(0);
}

} // namespace

void Dispatch(napi_env env, napi_value, void *, void *data) {
  std::unique_ptr<std::shared_ptr<Request>> holder(static_cast<std::shared_ptr<Request> *>(data));
  if (env == nullptr)
    return;
  const auto &request = *holder;
  try {
    ReapResources(env);
  } catch (const Error &) {
    ClearException(env);
  }
  if (!PendingRequest(request->id))
    return;
  FinishRequest(env, *request, [&] {
    napi_value input;
    try {
      input = Json(env, "parse", String(env, request->input));
    } catch (const Error &) {
      ClearException(env);
      throw Error{"INVALID_REQUEST", "Request must be valid JSON"};
    }
    return Execute(env, input, *request);
  });
}

} // namespace arkts
