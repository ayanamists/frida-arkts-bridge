#include "stock_heap.h"

#include <napi/native_api.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr size_t kMaxBytes = 65536;
constexpr size_t kMaxRequests = 128;
constexpr size_t kMaxSessions = 32;
constexpr size_t kMaxMethods = 256;
constexpr size_t kMaxHeapTypes = 64;
constexpr uint32_t kMaxLiveObjects = 4096;
constexpr size_t kMaxCallbacks = 256;

struct Error { std::string code; std::string message; };
struct Method {
  std::string id, root, name, kind, result;
  std::vector<std::string> parameters;
};
struct Root { napi_ref receiver; std::string kind; };
struct DiscoveredMethod {
  uint32_t session, ticket;
  std::shared_ptr<bool> delivered;
  napi_ref receiver, function;
};
struct HeapType {
  std::string name, module, file;
  napi_ref prototype, constructor;
};
struct LiveObject {
  uint32_t session, ticket;
  std::shared_ptr<bool> delivered;
  napi_ref receiver;
};
struct Request {
  uint32_t session, id, origin;
  std::string input, output;
  bool ready = false;
  std::shared_ptr<bool> delivered;
  uint32_t callbackDelivery = 0;
  bool callbackRegistration = false;
};
struct CallbackToken { uint32_t session, id; };
struct CallbackRegistration {
  napi_ref function;
  uint32_t ticket;
  std::shared_ptr<bool> delivered;
};
struct CallbackCall {
  CallbackToken callback;
  napi_deferred deferred;
  napi_ref arguments;
  uint32_t ticket = 0;
  std::shared_ptr<bool> delivered;
};
struct Snapshot { uint32_t session; int fd; uint32_t size; };
struct ScopedFd {
  int value;
  explicit ScopedFd(int value) : value(value) {}
  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;
  ~ScopedFd() { if (value >= 0) close(value); }
  int release() { const int fd = value; value = -1; return fd; }
};
struct State {
  // Only transport state is shared. NAPI references and method metadata are
  // accessed exclusively by the registering ArkTS environment's thread.
  std::mutex mutex;
  napi_env env = nullptr;
  napi_threadsafe_function queue = nullptr;
  uint32_t owner = 0, next_session = 1, next_request = 1;
  bool ready = false;
  std::set<uint32_t> sessions;
  std::map<uint32_t, std::shared_ptr<Request>> requests;
  std::map<std::string, Root> roots;
  std::map<std::string, Method> methods;
  napi_ref snapshotter = nullptr;
  uint32_t next_snapshot = 1;
  std::map<uint32_t, Snapshot> snapshots;
  uint32_t next_discovery = 1;
  std::map<std::string, DiscoveredMethod> discovered;
  std::vector<HeapType> heapTypes;
  uint32_t nextLiveObject = 1;
  std::map<uint32_t, LiveObject> liveObjects;
  std::map<std::pair<uint32_t, uint32_t>, CallbackRegistration> callbacks;
  uint32_t nextCallbackCall = 1;
  std::map<uint32_t, CallbackCall> callbackCalls;
};
State state;

uint32_t Tid() { return static_cast<uint32_t>(syscall(SYS_gettid)); }
void Check(napi_status status) {
  if (status != napi_ok) throw Error{"NAPI_ERROR", "NAPI operation failed: " + std::to_string(status)};
}
napi_value String(napi_env env, const std::string &value) {
  napi_value result;
  Check(napi_create_string_utf8(env, value.data(), value.size(), &result));
  return result;
}
std::string Text(napi_env env, napi_value value) {
  size_t size;
  Check(napi_get_value_string_utf8(env, value, nullptr, 0, &size));
  if (size > kMaxBytes) throw Error{"SIZE_LIMIT", "String exceeds the bridge limit"};
  std::string result(size + 1, '\0');
  Check(napi_get_value_string_utf8(env, value, result.data(), result.size(), &size));
  result.resize(size);
  return result;
}
napi_value Object(napi_env env) {
  napi_value result;
  Check(napi_create_object(env, &result));
  return result;
}
napi_value Get(napi_env env, napi_value value, const char *name) {
  napi_value result;
  Check(napi_get_named_property(env, value, name, &result));
  return result;
}
void Set(napi_env env, napi_value object, const char *name, napi_value value) {
  Check(napi_set_named_property(env, object, name, value));
}
void SetText(napi_env env, napi_value object, const char *name, const std::string &value) {
  Set(env, object, name, String(env, value));
}
void SetNumber(napi_env env, napi_value object, const char *name, uint32_t value) {
  napi_value number;
  Check(napi_create_uint32(env, value, &number));
  Set(env, object, name, number);
}
void SetBool(napi_env env, napi_value object, const char *name, bool value) {
  napi_value boolean;
  Check(napi_get_boolean(env, value, &boolean));
  Set(env, object, name, boolean);
}
napi_value Json(napi_env env, const char *operation, napi_value input) {
  napi_value global, result;
  Check(napi_get_global(env, &global));
  napi_value json = Get(env, global, "JSON");
  Check(napi_call_function(env, json, Get(env, json, operation), 1, &input, &result));
  return result;
}
napi_value Element(napi_env env, napi_value array, uint32_t index) {
  napi_value value;
  Check(napi_get_element(env, array, index, &value));
  return value;
}
uint32_t ArraySize(napi_env env, napi_value value) {
  bool array;
  Check(napi_is_array(env, value, &array));
  if (!array) throw Error{"ARGUMENT_MISMATCH", "Expected an array"};
  uint32_t size;
  Check(napi_get_array_length(env, value, &size));
  return size;
}
bool Matches(napi_env env, napi_value value, const std::string &type) {
  napi_valuetype actual;
  Check(napi_typeof(env, value, &actual));
  if (type == "number" && actual == napi_number) {
    double number;
    Check(napi_get_value_double(env, value, &number));
    return std::isfinite(number) && !(number == 0 && std::signbit(number));
  }
  return (type == "string" && actual == napi_string) ||
      (type == "boolean" && actual == napi_boolean) ||
      (type == "null" && actual == napi_null) ||
      (type == "void" && actual == napi_undefined);
}
bool SupportedType(const std::string &type, bool result) {
  return type == "number" || type == "string" || type == "boolean" ||
      type == "null" || (result && type == "void");
}
void ClearException(napi_env env) {
  bool pending = false;
  napi_is_exception_pending(env, &pending);
  if (pending) {
    napi_value exception;
    napi_get_and_clear_last_exception(env, &exception);
  }
}
std::string ExceptionMessage(napi_env env) {
  napi_value exception;
  Check(napi_get_and_clear_last_exception(env, &exception));
  napi_value text;
  Check(napi_coerce_to_string(env, exception, &text));
  return Text(env, text);
}
napi_valuetype TypeOf(napi_env env, napi_value value) {
  napi_valuetype type;
  Check(napi_typeof(env, value, &type));
  return type;
}
std::string SelectorField(napi_env env, napi_value selector, const char *key, bool required) {
  napi_value value = Get(env, selector, key);
  if (!required && TypeOf(env, value) == napi_undefined) return {};
  if (TypeOf(env, value) != napi_string)
    throw Error{"ARGUMENT_MISMATCH", std::string("Expected a string for type selector ") + key};
  std::string field = Text(env, value);
  if (field.empty() || field.size() > 1024 || field.find('\0') != std::string::npos)
    throw Error{"ARGUMENT_MISMATCH", std::string("Invalid type selector ") + key};
  return field;
}
bool IsScalar(napi_env env, napi_value value) {
  return Matches(env, value, "number") || Matches(env, value, "string") ||
      Matches(env, value, "boolean") || Matches(env, value, "null");
}
template <typename Visit>
bool WalkPropertyDescriptors(napi_env env, napi_value owner, bool ownOnly, Visit visit) {
  napi_value global; Check(napi_get_global(env, &global));
  napi_value objectCtor = Get(env, global, "Object"), functionCtor = Get(env, global, "Function");
  napi_value objectProto = Get(env, objectCtor, "prototype"), functionProto = Get(env, functionCtor, "prototype");
  napi_value getDescriptor = Get(env, objectCtor, "getOwnPropertyDescriptor");
  for (uint32_t depth = 0; depth < 8; depth++) {
    const auto type = TypeOf(env, owner);
    if (type != napi_object && type != napi_function) return false;
    bool stop; Check(napi_strict_equals(env, owner, objectProto, &stop)); if (stop) return false;
    Check(napi_strict_equals(env, owner, functionProto, &stop)); if (stop) return false;
    napi_value names;
    Check(napi_get_all_property_names(env, owner, napi_key_own_only, napi_key_skip_symbols,
        napi_key_numbers_to_strings, &names));
    const uint32_t count = ArraySize(env, names);
    if (count > 1024) throw Error{"SIZE_LIMIT", "Too many properties on one object"};
    for (uint32_t i = 0; i < count; i++) {
      napi_value key = Element(env, names, i);
      auto describe = [&] {
        // Reading a property descriptor leaves ordinary accessors unevaluated.
        napi_value args[] = {owner, key}, descriptor;
        Check(napi_call_function(env, objectCtor, getDescriptor, 2, args, &descriptor));
        return descriptor;
      };
      if (!visit(Text(env, key), depth, describe)) return true;
    }
    if (ownOnly) return false;
    napi_value next; Check(napi_get_prototype(env, owner, &next)); owner = next;
  }
  return true;
}
napi_value DescriptorValue(napi_env env, napi_value descriptor) {
  bool dataProperty;
  Check(napi_has_own_property(env, descriptor, String(env, "value"), &dataProperty));
  return dataProperty ? Get(env, descriptor, "value") : nullptr;
}
const char *PropertyValueType(napi_env env, napi_value value, napi_valuetype type) {
  switch (type) {
    case napi_undefined: return "undefined";
    case napi_null: return "null";
    case napi_boolean: return "boolean";
    case napi_number: return "number";
    case napi_string: return "string";
    case napi_symbol: return "symbol";
    case napi_bigint: return "bigint";
    case napi_object: {
      bool array;
      Check(napi_is_array(env, value, &array));
      return array ? "array" : "object";
    }
    default: return "other";
  }
}
napi_value InspectLiveObject(napi_env env, napi_value receiver) {
  constexpr uint32_t maxMembers = 64;
  constexpr size_t maxStringBytes = 256;
  // Allow room for worst-case JSON escaping and the member metadata.
  size_t textBudget = 8192;
  napi_value members; Check(napi_create_array(env, &members));
  uint32_t index = 0;
  const bool truncated = WalkPropertyDescriptors(env, receiver, false,
      [&](const std::string &name, uint32_t depth, const auto &describe) {
    if (depth != 0 && name == "constructor") return true;
    if (index == maxMembers || name.size() > textBudget) return false;
    const napi_value descriptor = describe();
    if (TypeOf(env, descriptor) == napi_undefined) return true;
    textBudget -= name.size();
    napi_value member = Object(env);
    SetText(env, member, "name", name);
    SetNumber(env, member, "declaringDepth", depth);
    const napi_value value = DescriptorValue(env, descriptor);
    if (value == nullptr) {
      SetText(env, member, "kind", "accessor");
      SetBool(env, member, "getter", TypeOf(env, Get(env, descriptor, "get")) == napi_function);
      SetBool(env, member, "setter", TypeOf(env, Get(env, descriptor, "set")) == napi_function);
    } else {
      const auto type = TypeOf(env, value);
      if (type == napi_function) {
        SetText(env, member, "kind", "method");
      } else {
        SetText(env, member, "kind", "data");
        SetText(env, member, "valueType", PropertyValueType(env, value, type));
        if (type == napi_string) {
          size_t bytes;
          Check(napi_get_value_string_utf8(env, value, nullptr, 0, &bytes));
          if (bytes <= maxStringBytes && bytes <= textBudget) {
            Set(env, member, "value", value);
            textBudget -= bytes;
          } else {
            SetBool(env, member, "valueOmitted", true);
          }
        } else if (type == napi_null || type == napi_boolean ||
            (type == napi_number && Matches(env, value, "number"))) {
          Set(env, member, "value", value);
        }
      }
    }
    Check(napi_set_element(env, members, index++, member));
    return true;
  });
  napi_value result = Object(env);
  Set(env, result, "members", members);
  SetBool(env, result, "truncated", truncated);
  return result;
}
void CheckCall(napi_env env, napi_status status) {
  bool pending; Check(napi_is_exception_pending(env, &pending));
  if (pending) throw Error{"ARKTS_EXCEPTION", ExceptionMessage(env)};
  Check(status);
}
napi_value ResolveObject(napi_env env, napi_value token, uint32_t session) {
  uint32_t id;
  Check(napi_get_value_uint32(env, token, &id));
  auto found = state.liveObjects.find(id);
  if (found == state.liveObjects.end() || found->second.session != session)
    throw Error{"OBJECT_HANDLE_INVALID", "Live object is released or belongs to another session"};
  napi_value receiver;
  Check(napi_get_reference_value(env, found->second.receiver, &receiver));
  return receiver;
}
napi_value ResolveCallback(napi_env env, napi_value token, uint32_t session) {
  uint32_t id; Check(napi_get_value_uint32(env, token, &id));
  auto found = state.callbacks.find({session, id});
  if (found == state.callbacks.end()) throw Error{"CALLBACK_CLOSED", "Callback has been released"};
  napi_value function;
  Check(napi_get_reference_value(env, found->second.function, &function));
  return function;
}
uint32_t RetainObject(napi_env env, napi_value value, Request &request) {
  if (state.liveObjects.size() == kMaxLiveObjects || state.nextLiveObject == 0)
    throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
  if (!request.delivered) request.delivered = std::make_shared<bool>(false);
  const uint32_t id = state.nextLiveObject++;
  auto entry = state.liveObjects.emplace(id,
      LiveObject{request.session, request.id, request.delivered, nullptr}).first;
  const napi_status status = napi_create_reference(env, value, 1, &entry->second.receiver);
  if (status != napi_ok) {
    state.liveObjects.erase(entry);
    Check(status);
  }
  return id;
}
napi_value EncodeValue(napi_env env, napi_value value, Request &request, bool voidAsNull = false) {
  if (IsScalar(env, value)) return value;
  const auto type = TypeOf(env, value);
  if (type == napi_undefined && voidAsNull) {
    napi_value result; Check(napi_get_null(env, &result)); return result;
  }
  napi_value result = Object(env);
  if (type == napi_undefined) {
    SetText(env, result, "$arkts", "undefined");
    return result;
  }
  if (type != napi_object && type != napi_function)
    throw Error{"UNSUPPORTED_RETURN_TYPE", "Unsupported ArkTS value for the bridge"};
  bool array = false, promise = false;
  if (type == napi_object) {
    Check(napi_is_array(env, value, &array));
    if (!array) Check(napi_is_promise(env, value, &promise));
  }
  SetText(env, result, "$arkts", "reference");
  SetText(env, result, "kind", type == napi_function ? "function" : array ? "array" : promise ? "promise" : "object");
  SetNumber(env, result, "id", RetainObject(env, value, request));
  return result;
}
napi_value DecodeValue(napi_env env, napi_value value, uint32_t session, uint32_t depth = 0) {
  if (IsScalar(env, value)) return value;
  if (depth == 16 || TypeOf(env, value) != napi_object)
    throw Error{"ARGUMENT_MISMATCH", "Unsupported bridge argument or nesting depth"};
  const std::string kind = Text(env, Get(env, value, "$arkts"));
  if (kind == "reference") return ResolveObject(env, Get(env, value, "id"), session);
  if (kind == "callback") return ResolveCallback(env, Get(env, value, "id"), session);
  if (kind == "undefined") {
    napi_value result; Check(napi_get_undefined(env, &result)); return result;
  }
  if (kind != "array" && kind != "record")
    throw Error{"ARGUMENT_MISMATCH", "Unknown bridge value kind"};
  napi_value items = Get(env, value, "items"), result;
  const uint32_t count = ArraySize(env, items);
  if (count > 1024) throw Error{"SIZE_LIMIT", "Argument has too many properties or elements"};
  if (kind == "array") {
    Check(napi_create_array_with_length(env, count, &result));
    for (uint32_t i = 0; i < count; i++)
      Check(napi_set_element(env, result, i, DecodeValue(env, Element(env, items, i), session, depth + 1)));
  } else {
    result = Object(env);
    for (uint32_t i = 0; i < count; i++) {
      napi_value item = Element(env, items, i);
      if (ArraySize(env, item) != 2 || TypeOf(env, Element(env, item, 0)) != napi_string)
        throw Error{"ARGUMENT_MISMATCH", "Invalid record entry"};
      napi_property_descriptor property {};
      property.name = Element(env, item, 0);
      property.value = DecodeValue(env, Element(env, item, 1), session, depth + 1);
      property.attributes = static_cast<napi_property_attributes>(napi_writable | napi_enumerable | napi_configurable);
      Check(napi_define_properties(env, result, 1, &property));
    }
  }
  return result;
}
std::vector<napi_value> CallArguments(napi_env env, napi_value arguments, uint32_t session) {
  const uint32_t count = ArraySize(env, arguments);
  if (count > 16) throw Error{"ARGUMENT_MISMATCH", "At most 16 arguments are supported"};
  std::vector<napi_value> values;
  values.reserve(count);
  for (uint32_t i = 0; i < count; i++)
    values.push_back(DecodeValue(env, Element(env, arguments, i), session));
  return values;
}
template <typename Respond>
void FinishRequest(napi_env env, Request &request, Respond respond);

std::shared_ptr<Request> PendingRequest(uint32_t id) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto pending = state.requests.find(id);
  if (pending == state.requests.end() || pending->second->ready) return {};
  return pending->second;
}
template <bool Rejected>
napi_value PromiseSettled(napi_env env, napi_callback_info info) {
  size_t count = 1;
  napi_value value;
  void *data = nullptr;
  if (napi_get_cb_info(env, info, &count, &value, nullptr, &data) != napi_ok) return nullptr;
  if (count == 0 && napi_get_undefined(env, &value) != napi_ok) return nullptr;
  const auto request = PendingRequest(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(data)));
  if (!request) return nullptr;
  FinishRequest(env, *request, [&] {
    if constexpr (Rejected) {
      std::string reason = "ArkTS Promise rejected";
      try {
        napi_value text;
        Check(napi_coerce_to_string(env, value, &text));
        reason = Text(env, text);
      } catch (const Error &) {
        ClearException(env);
      }
      throw Error{"ARKTS_REJECTION", reason};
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
  Check(napi_create_function(env, "fridaResolve", NAPI_AUTO_LENGTH, PromiseSettled<false>, data, &handlers[0]));
  Check(napi_create_function(env, "fridaReject", NAPI_AUTO_LENGTH, PromiseSettled<true>, data, &handlers[1]));
  CheckCall(env, napi_call_function(env, promise, then, 2, handlers, &chained));
  return nullptr;
}
bool ShouldWait(napi_env env, napi_value input) {
  napi_value option = Get(env, input, "awaitResult");
  if (TypeOf(env, option) == napi_undefined) return true;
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
    bool promise; Check(napi_is_promise(env, result, &promise));
    if (promise) return WaitPromise(env, result, request);
  }
  return EncodeValue(env, result, request, true);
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
bool GetLiveHeapQuery(napi_env env, napi_value &tools, napi_value &query) {
  try {
    napi_value global, capability;
    Check(napi_get_global(env, &global));
    tools = Get(env, global, "ArkTools");
    if (TypeOf(env, tools) != napi_object) return false;
    query = Get(env, tools, "queryLiveObjects");
    if (TypeOf(env, query) != napi_function) return false;
    Check(napi_call_function(env, tools, query, 0, nullptr, &capability));
    if (TypeOf(env, capability) != napi_boolean) return false;
    bool enabled;
    Check(napi_get_value_bool(env, capability, &enabled));
    return enabled;
  } catch (const Error &) {
    ClearException(env);
    return false;
  }
}
const HeapType &ResolveHeapType(napi_env env, napi_value selector) {
  const auto name = SelectorField(env, selector, "name", true);
  const auto module = SelectorField(env, selector, "module", false);
  const auto file = SelectorField(env, selector, "file", false);
  const HeapType *selected = nullptr;
  for (const auto &type : state.heapTypes) {
    if (type.name != name || (!module.empty() && type.module != module) ||
        (!file.empty() && type.file != file)) continue;
    if (selected != nullptr)
      throw Error{"AMBIGUOUS_HEAP_TYPE", "Multiple classes match the selector. Specify module or file"};
    selected = &type;
  }
  if (selected == nullptr) throw Error{"HEAP_TYPE_NOT_FOUND", "No registered class matches the selector"};
  return *selected;
}
napi_value ChooseLiveObjects(napi_env env, napi_value selector, Request &request) {
  napi_value tools, query;
  const bool hasStock = HasStockHeapQuery();
  if (!hasStock && !GetLiveHeapQuery(env, tools, query))
    throw Error{"LIVE_HEAP_CHOOSE_UNSUPPORTED", "The Ark VM has no enabled live heap query"};

  const auto &selected = ResolveHeapType(env, selector);
  const uint32_t available = kMaxLiveObjects - state.liveObjects.size();
  if (available == 0) throw Error{"SIZE_LIMIT", "Release live object handles before querying again"};
  napi_value prototype, matches, result;
  Check(napi_get_reference_value(env, selected.prototype, &prototype));
  if (!hasStock) {
    napi_value args[] = {prototype, nullptr};
    Check(napi_create_uint32(env, available, &args[1]));
    const napi_status status = napi_call_function(env, tools, query, 2, args, &matches);
    bool pending; Check(napi_is_exception_pending(env, &pending));
    if (pending) throw Error{"LIVE_HEAP_QUERY_FAILED", ExceptionMessage(env)};
    Check(status);
  } else {
    switch (QueryStockHeap(env, prototype, available, matches)) {
      case StockHeapResult::Success: break;
      case StockHeapResult::Unavailable:
        throw Error{"LIVE_HEAP_CHOOSE_UNSUPPORTED", "Stock VM heap query is not available"};
      case StockHeapResult::LimitExceeded:
        throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
      case StockHeapResult::InvalidPrototype:
        throw Error{"LIVE_HEAP_QUERY_FAILED", "Expected a class prototype in the selected VM"};
      case StockHeapResult::NapiError:
        throw Error{"NAPI_ERROR", "Unable to return selected objects"};
    }
  }

  const uint32_t count = ArraySize(env, matches);
  if (count > available || (count != 0 && (state.nextLiveObject == 0 ||
      uint64_t(state.nextLiveObject) + count - 1 > std::numeric_limits<uint32_t>::max())))
    throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
  Check(napi_create_array_with_length(env, count, &result));
  for (uint32_t i = 0; i < count; i++) {
    napi_value receiver = Element(env, matches, i), token;
    if (TypeOf(env, receiver) != napi_object)
      throw Error{"LIVE_HEAP_QUERY_FAILED", "The Ark VM returned a non-object match"};
    Check(napi_create_uint32(env, RetainObject(env, receiver, request), &token));
    Check(napi_set_element(env, result, i, token));
  }
  return result;
}
void ReapLiveObjects(napi_env env, uint32_t discardedTicket = 0) {
  for (auto i = state.liveObjects.begin(); i != state.liveObjects.end(); ) {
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
using CallbackCallEntry = std::map<uint32_t, CallbackCall>::iterator;
CallbackCallEntry FinishCallbackCall(napi_env env, CallbackCallEntry entry, bool reject, napi_value value) {
  const auto &call = entry->second;
  Check(reject ? napi_reject_deferred(env, call.deferred, value) : napi_resolve_deferred(env, call.deferred, value));
  if (call.arguments != nullptr) napi_delete_reference(env, call.arguments);
  return state.callbackCalls.erase(entry);
}
napi_value CallbackError(napi_env env, const char *code, const std::string &message) {
  napi_value error;
  Check(napi_create_error(env, String(env, code), String(env, message), &error));
  return error;
}
void RejectCallbackDelivery(napi_env env, uint32_t id) {
  auto call = state.callbackCalls.find(id);
  if (call == state.callbackCalls.end()) return;
  FinishCallbackCall(env, call, true, CallbackError(env, "CALLBACK_UNDELIVERED", "Callback could not be delivered"));
}
void ReapCallbacks(napi_env env, const std::set<uint32_t> &sessions, uint32_t discardedTicket = 0) {
  for (auto i = state.callbacks.begin(); i != state.callbacks.end(); ) {
    const auto &callback = i->second;
    bool keep;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      keep = sessions.count(i->first.first) != 0 && callback.ticket != discardedTicket &&
          (*callback.delivered || state.requests.count(callback.ticket) != 0);
    }
    if (keep) { ++i; continue; }
    napi_delete_reference(env, callback.function);
    i = state.callbacks.erase(i);
  }
  for (auto i = state.callbackCalls.begin(); i != state.callbackCalls.end(); ) {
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
    size_t count = 17;
    napi_value values[17];
    void *data = nullptr;
    Check(napi_get_cb_info(env, info, &count, values, nullptr, &data));
    if (count > 16) throw Error{"ARGUMENT_MISMATCH", "At most 16 callback arguments are supported"};
    const auto token = *static_cast<const CallbackToken *>(data);
    bool active;
    { std::lock_guard<std::mutex> lock(state.mutex); active = state.sessions.count(token.session) != 0; }
    if (!active || state.callbacks.count({token.session, token.id}) == 0)
      throw Error{"CALLBACK_CLOSED", "Gadget callback has been released"};
    if (state.callbackCalls.size() >= kMaxRequests || state.nextCallbackCall == 0)
      throw Error{"SIZE_LIMIT", "Too many pending Gadget callbacks"};

    napi_value arguments, promise;
    Check(napi_create_array_with_length(env, count, &arguments));
    for (uint32_t i = 0; i < count; i++) Check(napi_set_element(env, arguments, i, values[i]));
    const uint32_t id = state.nextCallbackCall++;
    auto call = state.callbackCalls.emplace(id, CallbackCall{token, nullptr, nullptr, 0, {}}).first;
    try {
      Check(napi_create_reference(env, arguments, 1, &call->second.arguments));
      Check(napi_create_promise(env, &call->second.deferred, &promise));
    } catch (...) {
      if (call->second.arguments != nullptr) napi_delete_reference(env, call->second.arguments);
      state.callbackCalls.erase(call);
      throw;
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
void DeleteCallbackToken(napi_env, void *data, void *) {
  delete static_cast<CallbackToken *>(data);
}
napi_value ExecuteCallback(napi_env env, const std::string &operation, napi_value input, Request &request) {
  napi_value result;
  if (operation == "callback.take") {
    for (auto &entry : state.callbackCalls) {
      auto &call = entry.second;
      if (call.callback.session != request.session || call.ticket != 0) continue;
      if (!request.delivered) request.delivered = std::make_shared<bool>(false);
      call.delivered = request.delivered;
      call.ticket = request.id;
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
  uint32_t id; Check(napi_get_value_uint32(env, Get(env, input, "id"), &id));
  if (operation == "callback.register") {
    if (state.callbacks.size() >= kMaxCallbacks)
      throw Error{"SIZE_LIMIT", "Too many Gadget callbacks"};
    if (!request.delivered) request.delivered = std::make_shared<bool>(false);
    auto registration = state.callbacks.emplace(std::make_pair(request.session, id),
        CallbackRegistration{nullptr, request.id, request.delivered});
    if (!registration.second) throw Error{"INVALID_REGISTRATION", "Duplicate Gadget callback"};
    try {
      auto token = std::make_unique<CallbackToken>(CallbackToken{request.session, id});
      napi_value function;
      Check(napi_create_function(env, "fridaCallback", NAPI_AUTO_LENGTH, InvokeScriptCallback, token.get(), &function));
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
    if (registration == state.callbacks.end()) throw Error{"CALLBACK_CLOSED", "Callback has been released"};
    Check(napi_delete_reference(env, registration->second.function));
    state.callbacks.erase(registration);
    std::set<uint32_t> sessions;
    { std::lock_guard<std::mutex> lock(state.mutex); sessions = state.sessions; }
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
void ReapDiscovered(napi_env env, uint32_t discardedTicket = 0) {
  for (auto i = state.discovered.begin(); i != state.discovered.end(); ) {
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
    } else ++i;
  }
}
void ReapResources(napi_env env) {
  ReapLiveObjects(env);
  ReapDiscovered(env);
  std::set<uint32_t> sessions;
  { std::lock_guard<std::mutex> lock(state.mutex); sessions = state.sessions; }
  ReapCallbacks(env, sessions);
  for (auto i = state.snapshots.begin(); i != state.snapshots.end(); ) {
    if (sessions.count(i->second.session) == 0) { close(i->second.fd); i = state.snapshots.erase(i); }
    else ++i;
  }
}

napi_value DiscoverMethods(napi_env env, napi_value receiver, const std::string &root,
    const std::string &kind, Request &request) {
  napi_value methods; Check(napi_create_array(env, &methods));
  uint32_t index = 0, skipped = 0;
  std::map<std::string, DiscoveredMethod> staged;
  try {
    const bool truncated = WalkPropertyDescriptors(env, receiver, kind == "global",
        [&](const std::string &name, uint32_t depth, const auto &describe) {
      if (name == "constructor" || name == "caller" || name == "arguments") return true;
      napi_value function = DescriptorValue(env, describe());
      if (function == nullptr) { skipped++; return true; }
      if (TypeOf(env, function) != napi_function) return true;
      if (index == 64 || state.discovered.size() + staged.size() >= 256 || state.next_discovery == 0)
        return false;
      const std::string id = "discovered:" + std::to_string(request.session) + ":" + std::to_string(state.next_discovery++);
      if (!request.delivered) request.delivered = std::make_shared<bool>(false);
      auto &handle = staged.emplace(id,
          DiscoveredMethod{request.session, request.id, request.delivered, nullptr, nullptr}).first->second;
      Check(napi_create_reference(env, receiver, 1, &handle.receiver));
      Check(napi_create_reference(env, function, 1, &handle.function));
      napi_value method = Object(env), unknown; Check(napi_get_null(env, &unknown));
      SetText(env, method, "id", id); SetText(env, method, "name", name); SetText(env, method, "root", root);
      SetText(env, method, "kind", kind); SetText(env, method, "source", "runtime-property-descriptor");
      SetNumber(env, method, "declaringDepth", depth);
      Set(env, method, "parameters", unknown); Set(env, method, "returnType", unknown);
      Check(napi_set_element(env, methods, index++, method));
      return true;
    });
    napi_value result = Object(env);
    Set(env, result, "methods", methods); SetBool(env, result, "truncated", truncated);
    SetNumber(env, result, "skippedAccessors", skipped);
    SetText(env, result, "coverage", kind == "global" ? "napi-global-own-properties" : "root-and-prototype-properties");
    if (Text(env, Json(env, "stringify", result)).size() > kMaxBytes - 1024)
      throw Error{"SIZE_LIMIT", "Discovery metadata exceeds the transport limit"};
    state.discovered.merge(staged);
    return result;
  } catch (...) {
    ClearException(env);
    for (const auto &method : staged) {
      if (method.second.receiver != nullptr) napi_delete_reference(env, method.second.receiver);
      if (method.second.function != nullptr) napi_delete_reference(env, method.second.function);
    }
    throw;
  }
}
napi_value ExecuteObject(napi_env env, const std::string &operation, napi_value input, Request &request) {
  napi_value token = Get(env, input, "object");
  napi_value receiver = ResolveObject(env, token, request.session);
  if (operation == "heap.object.inspect") return InspectLiveObject(env, receiver);
  if (operation == "heap.object.discover") {
    uint32_t id; Check(napi_get_value_uint32(env, token, &id));
    const auto kind = TypeOf(env, receiver) == napi_function ? "static" : "instance";
    return DiscoverMethods(env, receiver, "object:" + std::to_string(id), kind, request);
  }
  if (operation == "heap.object.release") {
    uint32_t id; Check(napi_get_value_uint32(env, token, &id));
    auto found = state.liveObjects.find(id);
    Check(napi_delete_reference(env, found->second.receiver));
    state.liveObjects.erase(found);
    napi_value result; Check(napi_get_boolean(env, true, &result)); return result;
  }
  if (operation == "heap.object.same") {
    napi_value other = ResolveObject(env, Get(env, input, "other"), request.session);
    bool equal; Check(napi_strict_equals(env, receiver, other, &equal));
    napi_value result; Check(napi_get_boolean(env, equal, &result)); return result;
  }
  if (operation == "heap.object.wait") {
    bool promise; Check(napi_is_promise(env, receiver, &promise));
    if (!promise) throw Error{"ARGUMENT_MISMATCH", "Expected an ArkTS Promise"};
    return WaitPromise(env, receiver, request);
  }
  if (operation == "heap.object.get" || operation == "heap.object.set") {
    napi_value key = Get(env, input, "property");
    if (TypeOf(env, key) != napi_string) throw Error{"ARGUMENT_MISMATCH", "Expected a property name"};
    if (operation == "heap.object.set") {
      napi_value value = DecodeValue(env, Get(env, input, "value"), request.session);
      CheckCall(env, napi_set_property(env, receiver, key, value));
      napi_value result; Check(napi_get_boolean(env, true, &result)); return result;
    }
    napi_value value;
    CheckCall(env, napi_get_property(env, receiver, key, &value));
    return EncodeValue(env, value, request);
  }
  if (operation == "heap.object.items") {
    const uint32_t size = ArraySize(env, receiver);
    uint32_t offset, limit;
    Check(napi_get_value_uint32(env, Get(env, input, "offset"), &offset));
    Check(napi_get_value_uint32(env, Get(env, input, "limit"), &limit));
    if (offset > size || limit > 256) throw Error{"ARGUMENT_MISMATCH", "Invalid array slice"};
    const uint32_t count = std::min(size - offset, limit);
    napi_value result; Check(napi_create_array_with_length(env, count, &result));
    for (uint32_t i = 0; i < count; i++) {
      napi_value value;
      CheckCall(env, napi_get_element(env, receiver, offset + i, &value));
      Check(napi_set_element(env, result, i, EncodeValue(env, value, request)));
    }
    return result;
  }
  if (operation == "heap.object.construct" || operation == "heap.object.call") {
    if (TypeOf(env, receiver) != napi_function) throw Error{"METHOD_NOT_FOUND", "Expected an ArkTS function"};
    napi_value arguments = Get(env, input, "arguments");
    if (operation == "heap.object.call") {
      napi_value undefined; Check(napi_get_undefined(env, &undefined));
      return InvokeValue(env, undefined, receiver, arguments, request, ShouldWait(env, input));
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
    return InvokeValue(env, receiver, function, Get(env, input, "arguments"), request, ShouldWait(env, input));
  }
  throw Error{"UNSUPPORTED_OPERATION", "Unknown live object operation"};
}
napi_value Execute(napi_env env, napi_value request, Request &transport) {
  const uint32_t session = transport.session;
  const std::string operation = Text(env, Get(env, request, "operation"));
  if (operation == "roots") {
    napi_value result; Check(napi_create_array_with_length(env, state.roots.size() + 1, &result));
    uint32_t index = 0;
    for (const auto &item : state.roots) {
      napi_value root = Object(env);
      SetText(env, root, "name", item.first); SetText(env, root, "kind", item.second.kind);
      SetText(env, root, "source", "app-root-registration");
      Check(napi_set_element(env, result, index++, root));
    }
    napi_value global = Object(env);
    SetText(env, global, "name", "$global"); SetText(env, global, "kind", "global");
    SetText(env, global, "source", "napi-global");
    Check(napi_set_element(env, result, index, global));
    return result;
  }
  if (operation == "discover") {
    const std::string root = Text(env, Get(env, request, "root"));
    napi_value receiver;
    std::string kind = "global";
    if (root == "$global") {
      Check(napi_get_global(env, &receiver));
    } else {
      auto found = state.roots.find(root);
      if (found == state.roots.end()) throw Error{"ROOT_NOT_FOUND", "Unknown discovery root"};
      Check(napi_get_reference_value(env, found->second.receiver, &receiver));
      kind = found->second.kind;
    }
    return DiscoverMethods(env, receiver, root, kind, transport);
  }
  if (operation == "invoke.discovered") {
    const std::string id = Text(env, Get(env, request, "method"));
    auto found = state.discovered.find(id);
    if (found == state.discovered.end() || found->second.session != session)
      throw Error{"METHOD_HANDLE_INVALID", "Discovered method is released or belongs to another session"};
    napi_value receiver, function;
    Check(napi_get_reference_value(env, found->second.receiver, &receiver));
    Check(napi_get_reference_value(env, found->second.function, &function));
    return InvokeValue(env, receiver, function, Get(env, request, "arguments"), transport, ShouldWait(env, request));
  }
  if (operation == "discovery.release") {
    const std::string id = Text(env, Get(env, request, "method"));
    auto found = state.discovered.find(id);
    if (found == state.discovered.end() || found->second.session != session)
      throw Error{"METHOD_HANDLE_INVALID", "Discovered method is released or belongs to another session"};
    napi_delete_reference(env, found->second.receiver); napi_delete_reference(env, found->second.function);
    state.discovered.erase(found);
    napi_value result; Check(napi_get_boolean(env, true, &result)); return result;
  }
  if (operation == "heap.capture") {
    if (state.snapshotter == nullptr) throw Error{"HEAP_UNAVAILABLE", "Register a runtime heap snapshot provider first"};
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
    if (pending) throw Error{"HEAP_CAPTURE_FAILED", ExceptionMessage(env)};
    Check(status);
    const std::string path = Text(env, path_value);
    const std::string suffix = "/" + name + ".heapsnapshot";
    if (path.empty() || path[0] != '/' || path.find('\0') != std::string::npos ||
        path.size() < suffix.size() || path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0)
      throw Error{"HEAP_CAPTURE_FAILED", "Provider did not return the requested snapshot file"};
    ScopedFd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (fd.value < 0) throw Error{"HEAP_CAPTURE_FAILED", "Cannot open runtime snapshot: " + path};
    struct stat file;
    if (fstat(fd.value, &file) != 0 || !S_ISREG(file.st_mode) || file.st_uid != getuid())
      throw Error{"HEAP_CAPTURE_FAILED", "Snapshot is not an App-owned regular file"};
    if (file.st_size <= 0 || file.st_size > 32 * 1024 * 1024) {
      unlink(path.c_str());
      throw Error{"SIZE_LIMIT", "Snapshot must be an App-owned regular file between 1 byte and 32 MiB"};
    }
    if (unlink(path.c_str()) != 0) throw Error{"HEAP_CAPTURE_FAILED", "Cannot unlink private heap snapshot"};
    napi_value result = Object(env);
    SetNumber(env, result, "id", id);
    SetNumber(env, result, "byteSize", file.st_size);
    SetText(env, result, "source", "runtime-heap-snapshot-provider");
    SetBool(env, result, "liveObjectHandles", false);
    state.snapshots.emplace(id, Snapshot{session, fd.value, static_cast<uint32_t>(file.st_size)});
    fd.release();
    return result;
  }
  if (operation == "heap.read" || operation == "heap.release") {
    uint32_t id;
    Check(napi_get_value_uint32(env, Get(env, request, "snapshot"), &id));
    auto found = state.snapshots.find(id);
    if (found == state.snapshots.end() || found->second.session != session)
      throw Error{"SNAPSHOT_INVALID", "Heap snapshot is released or belongs to another session"};
    if (operation == "heap.release") {
      close(found->second.fd); state.snapshots.erase(found);
      napi_value result; Check(napi_get_boolean(env, true, &result)); return result;
    }
    uint32_t offset;
    Check(napi_get_value_uint32(env, Get(env, request, "offset"), &offset));
    if (offset > found->second.size) throw Error{"ARGUMENT_MISMATCH", "Snapshot offset is out of range"};
    std::string chunk(std::min<uint32_t>(16384, found->second.size - offset), '\0');
    const ssize_t n = pread(found->second.fd, chunk.data(), chunk.size(), offset);
    if (n < 0) throw Error{"HEAP_READ_FAILED", "Cannot read private runtime snapshot"};
    chunk.resize(n);
    // Never split a UTF-8 code point between JSON transport messages.
    if (offset + chunk.size() < found->second.size) {
      unsigned char next;
      while (!chunk.empty() && pread(found->second.fd, &next, 1, offset + chunk.size()) == 1 && (next & 0xc0) == 0x80)
        chunk.pop_back();
    }
    napi_value result = Object(env);
    SetText(env, result, "data", chunk);
    SetNumber(env, result, "nextOffset", offset + chunk.size());
    return result;
  }
  if (operation == "heap.choose")
    return ChooseLiveObjects(env, Get(env, request, "selector"), transport);
  if (operation == "heap.types") {
    napi_value types;
    Check(napi_create_array_with_length(env, state.heapTypes.size(), &types));
    uint32_t index = 0;
    for (const auto &type : state.heapTypes) {
      napi_value info = Object(env);
      SetText(env, info, "name", type.name);
      SetText(env, info, "module", type.module);
      SetText(env, info, "file", type.file);
      Check(napi_set_element(env, types, index++, info));
    }
    return types;
  }
  if (operation == "heap.type.use") {
    const auto &type = ResolveHeapType(env, Get(env, request, "selector"));
    napi_value constructor;
    Check(napi_get_reference_value(env, type.constructor, &constructor));
    return EncodeValue(env, constructor, transport);
  }
  if (operation.compare(0, 12, "heap.object.") == 0)
    return ExecuteObject(env, operation, request, transport);
  if (operation.compare(0, 9, "callback.") == 0)
    return ExecuteCallback(env, operation, request, transport);
  if (operation == "methods") {
    napi_value list;
    Check(napi_create_array_with_length(env, state.methods.size(), &list));
    uint32_t index = 0;
    for (const auto &item : state.methods)
      Check(napi_set_element(env, list, index++, MethodInfo(env, item.second)));
    return list;
  }
  if (operation == "capabilities") {
    napi_value info = Object(env);
    SetText(env, info, "version", "0.2.0");
    SetText(env, info, "coverage", "registered-methods-and-root-property-discovery");
    SetText(env, info, "transport", "precompiled-napi-threadsafe-function");
    SetBool(env, info, "observation", false);
    SetBool(env, info, "objectInteraction", true);
    SetBool(env, info, "typeCatalog", true);
    SetBool(env, info, "asynchronousResults", true);
    SetBool(env, info, "callbacks", true);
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
  if (operation != "invoke") throw Error{"UNSUPPORTED_OPERATION", "Unknown bridge operation"};
  const std::string id = Text(env, Get(env, request, "method"));
  auto found = state.methods.find(id);
  if (found == state.methods.end()) throw Error{"METHOD_NOT_FOUND", "No registered method has identity " + id};
  const Method &method = found->second;
  napi_value arguments = Get(env, request, "arguments");
  const uint32_t count = ArraySize(env, arguments);
  if (count != method.parameters.size()) throw Error{"ARGUMENT_MISMATCH", "Incorrect argument count for " + id};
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
  const napi_status status = napi_call_function(env, receiver, function, values.size(), values.data(), &result);
  bool pending;
  Check(napi_is_exception_pending(env, &pending));
  if (pending) throw Error{"ARKTS_EXCEPTION", ExceptionMessage(env)};
  Check(status);
  if (!Matches(env, result, method.result))
    throw Error{"RETURN_TYPE_MISMATCH", "Return value does not match " + method.result};
  if (method.result == "void") Check(napi_get_null(env, &result));
  return result;
}
template <typename Respond>
void FinishRequest(napi_env env, Request &request, Respond respond) {
  std::string output;
  bool succeeded = false;
  try {
    napi_value response = Object(env);
    try {
      if (Tid() != state.owner) throw Error{"WRONG_THREAD", "NAPI callback left the registering thread"};
      napi_value result = respond();
      if (result == nullptr) return;
      Set(env, response, "result", result);
      SetBool(env, response, "ok", true);
      succeeded = true;
    } catch (const Error &error) {
      ClearException(env);
      SetBool(env, response, "ok", false);
      napi_value detail = Object(env);
      SetText(env, detail, "code", error.code);
      SetText(env, detail, "message", error.message);
      Set(env, response, "error", detail);
    }
    SetNumber(env, response, "registrationThread", state.owner);
    SetNumber(env, response, "executionThread", Tid());
    SetNumber(env, response, "originThread", request.origin);
    output = Text(env, Json(env, "stringify", response));
  } catch (const Error &error) {
    succeeded = false;
    ClearException(env);
    output = error.code == "SIZE_LIMIT"
        ? "{\"ok\":false,\"error\":{\"code\":\"SIZE_LIMIT\",\"message\":\"Response exceeds the bridge limit\"}}"
        : "{\"ok\":false,\"error\":{\"code\":\"NAPI_ERROR\",\"message\":\"Unable to encode bridge response\"}}";
  } catch (...) {
    succeeded = false;
    ClearException(env);
    output = "{\"ok\":false,\"error\":{\"code\":\"NAPI_ERROR\",\"message\":\"Unexpected native bridge failure\"}}";
  }
  if (output.size() > kMaxBytes) {
    succeeded = false;
    output = "{\"ok\":false,\"error\":{\"code\":\"SIZE_LIMIT\",\"message\":\"Response exceeds the bridge limit\"}}";
  }
  auto reap = [&](uint32_t discard) {
    if (!request.delivered) return;
    ReapLiveObjects(env, discard);
    ReapDiscovered(env, discard);
    if (request.callbackRegistration) {
      try {
        std::set<uint32_t> sessions;
        { std::lock_guard<std::mutex> lock(state.mutex); sessions = state.sessions; }
        ReapCallbacks(env, sessions, discard);
      } catch (const Error &) {
        ClearException(env);
      }
    }
  };
  if (!succeeded) reap(request.id);
  if (!succeeded && request.callbackDelivery != 0) {
    try { RejectCallbackDelivery(env, request.callbackDelivery); }
    catch (const Error &) { ClearException(env); }
  }
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    request.output = std::move(output);
    request.ready = true;
  }
  if (succeeded) reap(0);
}
void Dispatch(napi_env env, napi_value, void *, void *data) {
  std::unique_ptr<std::shared_ptr<Request>> holder(static_cast<std::shared_ptr<Request> *>(data));
  if (env == nullptr) return;
  const auto &request = *holder;
  try { ReapResources(env); }
  catch (const Error &) { ClearException(env); }
  if (!PendingRequest(request->id)) return;
  FinishRequest(env, *request, [&] {
    napi_value input;
    try { input = Json(env, "parse", String(env, request->input)); }
    catch (const Error &) { ClearException(env); throw Error{"INVALID_REQUEST", "Request must be valid JSON"}; }
    return Execute(env, input, *request);
  });
}
void Cleanup(void *) {
  napi_threadsafe_function queue;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.ready = false;
    state.sessions.clear();
    state.requests.clear();
    queue = state.queue;
    state.queue = nullptr;
  }
  for (const auto &root : state.roots) napi_delete_reference(state.env, root.second.receiver);
  state.roots.clear();
  state.methods.clear();
  for (const auto &method : state.discovered) {
    napi_delete_reference(state.env, method.second.receiver);
    napi_delete_reference(state.env, method.second.function);
  }
  state.discovered.clear();
  for (const auto &item : state.liveObjects) napi_delete_reference(state.env, item.second.receiver);
  state.liveObjects.clear();
  for (const auto &entry : state.callbacks) napi_delete_reference(state.env, entry.second.function);
  state.callbacks.clear();
  napi_value undefined;
  const bool canReject = napi_get_undefined(state.env, &undefined) == napi_ok;
  for (const auto &entry : state.callbackCalls) {
    if (entry.second.arguments != nullptr) napi_delete_reference(state.env, entry.second.arguments);
    if (canReject) napi_reject_deferred(state.env, entry.second.deferred, undefined);
  }
  state.callbackCalls.clear();
  for (const auto &type : state.heapTypes) {
    napi_delete_reference(state.env, type.prototype);
    napi_delete_reference(state.env, type.constructor);
  }
  state.heapTypes.clear();
  if (state.snapshotter != nullptr) napi_delete_reference(state.env, state.snapshotter);
  state.snapshotter = nullptr;
  for (const auto &snapshot : state.snapshots) close(snapshot.second.fd);
  state.snapshots.clear();
  if (queue != nullptr) napi_release_threadsafe_function(queue, napi_tsfn_abort);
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
    if (argc != 4) throw Error{"INVALID_REGISTRATION", "Expected root name, receiver, kind and method metadata"};
    Initialize(env);
    const std::string root = Text(env, argv[0]), kind = Text(env, argv[2]);
    if (root.empty() || root.size() > 128 || root.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
      throw Error{"INVALID_REGISTRATION", "Invalid root identity"};
    if (state.roots.count(root) != 0) throw Error{"INVALID_REGISTRATION", "Root identity is already registered"};
    napi_valuetype type;
    Check(napi_typeof(env, argv[1], &type));
    if (!((kind == "static" && type == napi_function) || (kind == "instance" && type == napi_object)))
      throw Error{"INVALID_REGISTRATION", "Expected a class for static methods or an object for instance methods"};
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
      if (method.name.empty() || method.name.size() > 128 || method.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_$") != std::string::npos)
        throw Error{"INVALID_REGISTRATION", "Invalid method name"};
      napi_value function = Get(env, argv[1], method.name.c_str());
      Check(napi_typeof(env, function, &type));
      if (type != napi_function) throw Error{"INVALID_REGISTRATION", "Registered property is not a function"};
      if (!SupportedType(method.result, true)) throw Error{"UNSUPPORTED_TYPE", "Unsupported return type"};
      napi_value parameters = Get(env, descriptor, "parameters");
      uint32_t n = ArraySize(env, parameters);
      if (n > 16) throw Error{"INVALID_REGISTRATION", "Too many parameters"};
      method.id = root + "::" + method.name + "(";
      for (uint32_t j = 0; j < n; j++) {
        const std::string parameter = Text(env, Element(env, parameters, j));
        if (!SupportedType(parameter, false)) throw Error{"UNSUPPORTED_TYPE", "Unsupported parameter type"};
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
    HeapType type{
      SelectorField(env, argv[0], "name", true),
      SelectorField(env, argv[0], "module", true),
      SelectorField(env, argv[0], "file", true),
      nullptr, nullptr
    };
    if (state.heapTypes.size() >= kMaxHeapTypes) throw Error{"SIZE_LIMIT", "Too many registered heap types"};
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
napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor descriptor = {"registerRoot", nullptr, RegisterRoot, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &descriptor);
  napi_property_descriptor heap = {"registerHeapSnapshotter", nullptr,
    [](napi_env env, napi_callback_info info) -> napi_value {
      try {
        size_t argc = 1; napi_value argv[1];
        Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
        if (argc != 1) throw Error{"INVALID_REGISTRATION", "Expected a snapshot provider"};
        Initialize(env);
        napi_valuetype type; Check(napi_typeof(env, argv[0], &type));
        if (type != napi_function || state.snapshotter != nullptr)
          throw Error{"INVALID_REGISTRATION", "Snapshot provider must be a function and may only be registered once"};
        Check(napi_create_reference(env, argv[0], 1, &state.snapshotter));
        napi_value result; Check(napi_get_undefined(env, &result)); return result;
      } catch (const Error &error) {
        ClearException(env); napi_throw_error(env, error.code.c_str(), error.message.c_str()); return nullptr;
      }
    }, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &heap);
  napi_property_descriptor discoveryRoot = {"registerDiscoveryRoot", nullptr,
    [](napi_env env, napi_callback_info info) -> napi_value {
      try {
        size_t argc = 3; napi_value argv[3];
        Check(napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr));
        if (argc != 3) throw Error{"INVALID_REGISTRATION", "Expected a name, receiver and kind"};
        Initialize(env);
        const std::string name = Text(env, argv[0]), kind = Text(env, argv[2]);
        if (name.empty() || name.size() > 128 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos || state.roots.count(name) != 0)
          throw Error{"INVALID_REGISTRATION", "Invalid or duplicate discovery root"};
        if (state.roots.size() >= 64) throw Error{"SIZE_LIMIT", "Too many registered roots"};
        napi_valuetype type; Check(napi_typeof(env, argv[1], &type));
        if (!((kind == "static" && type == napi_function) || (kind == "instance" && type == napi_object)))
          throw Error{"INVALID_REGISTRATION", "Invalid discovery root receiver"};
        napi_ref ref; Check(napi_create_reference(env, argv[1], 1, &ref));
        state.roots.emplace(name, Root{ref, kind});
        napi_value result; Check(napi_get_undefined(env, &result)); return result;
      } catch (const Error &error) {
        ClearException(env); napi_throw_error(env, error.code.c_str(), error.message.c_str()); return nullptr;
      }
    }, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &discoveryRoot);
  napi_property_descriptor heapType = {"registerHeapType", nullptr, RegisterHeapType, nullptr,
    nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &heapType);
  return exports;
}
napi_module module = {1, 0, nullptr, Init, "arktsbridge", nullptr, {0}};
__attribute__((constructor)) void Register() { napi_module_register(&module); }
}

#define BRIDGE_EXPORT extern "C" __attribute__((visibility("default")))

BRIDGE_EXPORT uint32_t frida_arkts_bridge_open() {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.size() >= kMaxSessions || state.next_session == 0) return 0;
  const uint32_t id = state.next_session++;
  state.sessions.insert(id);
  return id;
}
BRIDGE_EXPORT uint32_t frida_arkts_bridge_submit(uint32_t session, const char *input) {
  if (input == nullptr) return 0;
  const size_t length = strnlen(input, kMaxBytes + 1);
  if (length > kMaxBytes) return 0;
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0 || state.requests.size() >= kMaxRequests || state.next_request == 0) return 0;
  auto request = std::make_shared<Request>();
  request->id = state.next_request++;
  request->session = session;
  request->origin = Tid();
  request->input.assign(input, length);
  auto data = std::make_unique<std::shared_ptr<Request>>(request);
  const napi_status status = napi_call_threadsafe_function(state.queue, data.get(), napi_tsfn_nonblocking);
  if (status != napi_ok) return 0;
  data.release();
  state.requests.emplace(request->id, request);
  return request->id;
}
BRIDGE_EXPORT int32_t frida_arkts_bridge_read(uint32_t session, uint32_t ticket, char *output, uint32_t capacity) {
  std::lock_guard<std::mutex> lock(state.mutex);
  const auto found = state.requests.find(ticket);
  if (state.sessions.count(session) == 0 || found == state.requests.end() || found->second->session != session) return -1;
  const auto &request = found->second;
  if (!request->ready) return 0;
  const uint32_t size = request->output.size() + 1;
  if (output != nullptr && capacity >= size) {
    std::memcpy(output, request->output.c_str(), size);
    if (request->delivered) *request->delivered = true;
  }
  return static_cast<int32_t>(size);
}
// Called with the transport lock held. Dispatch reaps VM-owned references
// on the owner thread, including after release of an unread response.
void QueueResourceReap() {
  if (state.ready && state.queue != nullptr) {
    auto data = std::make_unique<std::shared_ptr<Request>>(std::make_shared<Request>());
    if (napi_call_threadsafe_function(state.queue, data.get(), napi_tsfn_nonblocking) == napi_ok) data.release();
  }
}
BRIDGE_EXPORT uint32_t frida_arkts_bridge_release(uint32_t session, uint32_t ticket) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto found = state.requests.find(ticket);
  if (found == state.requests.end() || found->second->session != session) return 0;
  const auto &request = found->second;
  const bool abandoned = request->ready && request->delivered && !*request->delivered;
  state.requests.erase(found);
  if (abandoned) QueueResourceReap();
  return 1;
}
BRIDGE_EXPORT uint32_t frida_arkts_bridge_close(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  const uint32_t removed = state.sessions.erase(session);
  for (auto i = state.requests.begin(); i != state.requests.end(); ) {
    if (i->second->session == session) i = state.requests.erase(i);
    else ++i;
  }
  QueueResourceReap();
  return removed;
}
