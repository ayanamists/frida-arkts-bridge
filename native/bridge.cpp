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
#include <unordered_map>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr size_t kMaxBytes = 4 * 1024 * 1024;
constexpr size_t kMaxRequests = 256;
constexpr size_t kMaxSessions = 64;
constexpr size_t kMaxMethods = 1024;
constexpr size_t kMaxHeapTypes = 4096;
constexpr uint32_t kMaxLiveObjects = 16384;
constexpr size_t kMaxCallbacks = 512;

struct Error {
  std::string code;
  std::string message;
  std::string arktsName{};
  std::string arktsCode{};
  std::string arktsStack{};
};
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
  // Protected by state.mutex so Gadget can check/queue without touching NAPI.
  std::map<uint32_t, uint32_t> pendingCallbackCounts;
  std::vector<std::pair<uint32_t, uint32_t>> pendingObjectReaps;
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
std::string SafeBoundedString(napi_env env, napi_value value, size_t maxBytes) {
  napi_valuetype type;
  if (napi_typeof(env, value, &type) != napi_ok || type != napi_string) return {};
  size_t size = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &size) != napi_ok) {
    ClearException(env);
    return {};
  }
  if (size == 0) return {};
  const size_t copy = std::min(size, maxBytes);
  std::string out(copy + 1, '\0');
  size_t written = 0;
  if (napi_get_value_string_utf8(env, value, out.data(), out.size(), &written) != napi_ok) {
    ClearException(env);
    return {};
  }
  out.resize(written);
  return out;
}
std::string SafeExceptionProp(napi_env env, napi_value obj, const char *key, size_t maxBytes, bool allowNumber) {
  napi_value prop;
  if (napi_get_named_property(env, obj, key, &prop) != napi_ok) {
    ClearException(env);
    return {};
  }
  bool pending = false;
  if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
    ClearException(env);
    return {};
  }
  napi_valuetype type;
  if (napi_typeof(env, prop, &type) != napi_ok) {
    ClearException(env);
    return {};
  }
  if (type == napi_string) return SafeBoundedString(env, prop, maxBytes);
  if (allowNumber && type == napi_number) {
    double number = 0;
    if (napi_get_value_double(env, prop, &number) == napi_ok && std::isfinite(number)) {
      if (std::floor(number) == number && number >= -9007199254740991.0 && number <= 9007199254740991.0)
        return std::to_string(static_cast<int64_t>(number));
      return std::to_string(number);
    }
  }
  return {};
}
Error CaptureArkException(napi_env env, napi_value exception, const char *bridgeCode, const char *fallbackMessage) {
  Error error{bridgeCode, fallbackMessage, {}, {}, {}};
  napi_value text;
  if (napi_coerce_to_string(env, exception, &text) == napi_ok) {
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
      ClearException(env);
    } else {
      const auto coerced = SafeBoundedString(env, text, 16384);
      if (!coerced.empty()) error.message = coerced;
    }
  } else {
    ClearException(env);
  }
  napi_valuetype type = napi_undefined;
  if (napi_typeof(env, exception, &type) == napi_ok && type == napi_object) {
    error.arktsName = SafeExceptionProp(env, exception, "name", 256, false);
    error.arktsCode = SafeExceptionProp(env, exception, "code", 256, true);
    error.arktsStack = SafeExceptionProp(env, exception, "stack", 8192, false);
  } else {
    ClearException(env);
  }
  return error;
}
std::string EncodeBase64(const uint8_t *data, size_t size) {
  static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  for (size_t i = 0; i < size; i += 3) {
    const uint32_t a = data[i];
    const uint32_t b = (i + 1 < size) ? data[i + 1] : 0;
    const uint32_t c = (i + 2 < size) ? data[i + 2] : 0;
    const uint32_t triple = (a << 16) | (b << 8) | c;
    out.push_back(kAlphabet[(triple >> 18) & 63]);
    out.push_back(kAlphabet[(triple >> 12) & 63]);
    out.push_back((i + 1 < size) ? kAlphabet[(triple >> 6) & 63] : '=');
    out.push_back((i + 2 < size) ? kAlphabet[triple & 63] : '=');
  }
  return out;
}
std::vector<uint8_t> DecodeBase64(const std::string &input) {
  if (input.size() % 4 != 0) throw Error{"ARGUMENT_MISMATCH", "Invalid Base64 length"};
  auto decodeChar = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  std::vector<uint8_t> out;
  out.reserve((input.size() / 4) * 3);
  for (size_t i = 0; i < input.size(); i += 4) {
    const int a = decodeChar(static_cast<unsigned char>(input[i]));
    const int b = decodeChar(static_cast<unsigned char>(input[i + 1]));
    const bool pad2 = input[i + 2] == '=';
    const bool pad3 = input[i + 3] == '=';
    if (a < 0 || b < 0 || (pad2 && !pad3) || ((pad2 || pad3) && i + 4 != input.size()))
      throw Error{"ARGUMENT_MISMATCH", "Invalid Base64 payload"};
    const int c = pad2 ? 0 : decodeChar(static_cast<unsigned char>(input[i + 2]));
    const int d = pad3 ? 0 : decodeChar(static_cast<unsigned char>(input[i + 3]));
    if (c < 0 || d < 0) throw Error{"ARGUMENT_MISMATCH", "Invalid Base64 payload"};
    const uint32_t triple = (uint32_t(a) << 18) | (uint32_t(b) << 12) | (uint32_t(c) << 6) | uint32_t(d);
    out.push_back(static_cast<uint8_t>((triple >> 16) & 0xff));
    if (!pad2) out.push_back(static_cast<uint8_t>((triple >> 8) & 0xff));
    if (!pad3) out.push_back(static_cast<uint8_t>(triple & 0xff));
  }
  return out;
}
size_t TypedArrayElementSize(napi_typedarray_type type) {
  switch (type) {
    case napi_int8_array:
    case napi_uint8_array:
    case napi_uint8_clamped_array: return 1;
    case napi_int16_array:
    case napi_uint16_array: return 2;
    case napi_int32_array:
    case napi_uint32_array:
    case napi_float32_array: return 4;
    case napi_float64_array:
    case napi_bigint64_array:
    case napi_biguint64_array: return 8;
  }
  return 1;
}
const char *TypedArrayViewName(napi_typedarray_type type) {
  switch (type) {
    case napi_int8_array: return "Int8Array";
    case napi_uint8_array: return "Uint8Array";
    case napi_uint8_clamped_array: return "Uint8ClampedArray";
    case napi_int16_array: return "Int16Array";
    case napi_uint16_array: return "Uint16Array";
    case napi_int32_array: return "Int32Array";
    case napi_uint32_array: return "Uint32Array";
    case napi_float32_array: return "Float32Array";
    case napi_float64_array: return "Float64Array";
    case napi_bigint64_array: return "BigInt64Array";
    case napi_biguint64_array: return "BigUint64Array";
  }
  return "TypedArray";
}
bool ParseTypedArrayView(const std::string &view, napi_typedarray_type &type) {
  if (view == "Int8Array") { type = napi_int8_array; return true; }
  if (view == "Uint8Array") { type = napi_uint8_array; return true; }
  if (view == "Uint8ClampedArray") { type = napi_uint8_clamped_array; return true; }
  if (view == "Int16Array") { type = napi_int16_array; return true; }
  if (view == "Uint16Array") { type = napi_uint16_array; return true; }
  if (view == "Int32Array") { type = napi_int32_array; return true; }
  if (view == "Uint32Array") { type = napi_uint32_array; return true; }
  if (view == "Float32Array") { type = napi_float32_array; return true; }
  if (view == "Float64Array") { type = napi_float64_array; return true; }
  if (view == "BigInt64Array") { type = napi_bigint64_array; return true; }
  if (view == "BigUint64Array") { type = napi_biguint64_array; return true; }
  return false;
}
bool SafeBytesInfo(napi_env env, napi_value value, uint8_t *&data, size_t &byteLength, std::string &viewName) {
  bool isAb = false;
  if (napi_is_arraybuffer(env, value, &isAb) == napi_ok && isAb) {
    void *raw = nullptr;
    if (napi_get_arraybuffer_info(env, value, &raw, &byteLength) == napi_ok) {
      data = static_cast<uint8_t *>(raw);
      viewName = "ArrayBuffer";
      return true;
    }
    ClearException(env);
    return false;
  }
  bool isTa = false;
  if (napi_is_typedarray(env, value, &isTa) == napi_ok && isTa) {
    napi_typedarray_type taType = napi_uint8_array;
    size_t length = 0, byteOffset = 0;
    void *raw = nullptr;
    napi_value ab = nullptr;
    if (napi_get_typedarray_info(env, value, &taType, &length, &raw, &ab, &byteOffset) == napi_ok) {
      data = static_cast<uint8_t *>(raw);
      byteLength = length * TypedArrayElementSize(taType);
      viewName = TypedArrayViewName(taType);
      return true;
    }
    ClearException(env);
    return false;
  }
  bool isDv = false;
  if (napi_is_dataview(env, value, &isDv) == napi_ok && isDv) {
    size_t byteOffset = 0;
    void *raw = nullptr;
    napi_value ab = nullptr;
    if (napi_get_dataview_info(env, value, &byteLength, &raw, &ab, &byteOffset) == napi_ok) {
      data = static_cast<uint8_t *>(raw);
      viewName = "DataView";
      return true;
    }
    ClearException(env);
    return false;
  }
  ClearException(env);
  return false;
}
napi_value SafeOwnDataProperty(napi_env env, napi_value target, const char *propName) {
  napi_value global, objectCtor, getDesc, key, desc;
  if (napi_get_global(env, &global) != napi_ok) { ClearException(env); return nullptr; }
  if (napi_get_named_property(env, global, "Object", &objectCtor) != napi_ok) { ClearException(env); return nullptr; }
  if (napi_get_named_property(env, objectCtor, "getOwnPropertyDescriptor", &getDesc) != napi_ok) { ClearException(env); return nullptr; }
  if (napi_create_string_utf8(env, propName, NAPI_AUTO_LENGTH, &key) != napi_ok) { ClearException(env); return nullptr; }
  napi_value args[] = {target, key};
  if (napi_call_function(env, objectCtor, getDesc, 2, args, &desc) != napi_ok) { ClearException(env); return nullptr; }
  napi_valuetype descType;
  if (napi_typeof(env, desc, &descType) != napi_ok || descType != napi_object) { ClearException(env); return nullptr; }
  napi_value valueKey;
  if (napi_create_string_utf8(env, "value", NAPI_AUTO_LENGTH, &valueKey) != napi_ok) { ClearException(env); return nullptr; }
  bool hasValue = false;
  if (napi_has_own_property(env, desc, valueKey, &hasValue) != napi_ok || !hasValue) { ClearException(env); return nullptr; }
  napi_value val;
  if (napi_get_named_property(env, desc, "value", &val) != napi_ok) { ClearException(env); return nullptr; }
  return val;
}
std::string SafeClassName(napi_env env, napi_value value, napi_valuetype type) {
  if (type == napi_function) {
    napi_value nameVal = SafeOwnDataProperty(env, value, "name");
    if (nameVal != nullptr) {
      const auto name = SafeBoundedString(env, nameVal, 256);
      if (!name.empty()) return name;
    }
    return "Function";
  }
  if (type == napi_object) {
    uint8_t *raw = nullptr;
    size_t byteLen = 0;
    std::string viewName;
    if (SafeBytesInfo(env, value, raw, byteLen, viewName)) return viewName;
    bool isArr = false;
    if (napi_is_array(env, value, &isArr) == napi_ok && isArr) return "Array";
    bool isPromise = false;
    if (napi_is_promise(env, value, &isPromise) == napi_ok && isPromise) return "Promise";
    bool isDate = false;
    if (napi_is_date(env, value, &isDate) == napi_ok && isDate) return "Date";
    napi_value proto;
    if (napi_get_prototype(env, value, &proto) == napi_ok) {
      napi_valuetype protoType;
      if (napi_typeof(env, proto, &protoType) == napi_ok && protoType == napi_object) {
        napi_value ctor = SafeOwnDataProperty(env, proto, "constructor");
        if (ctor != nullptr) {
          napi_valuetype ctorType;
          if (napi_typeof(env, ctor, &ctorType) == napi_ok && ctorType == napi_function) {
            napi_value nameVal = SafeOwnDataProperty(env, ctor, "name");
            if (nameVal != nullptr) {
              const auto name = SafeBoundedString(env, nameVal, 256);
              if (!name.empty()) return name;
            }
          }
        }
      }
    }
    ClearException(env);
  }
  return "Object";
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
bool WalkPropertyDescriptors(napi_env env, napi_value owner, bool ownOnly, Visit visit, uint32_t maxDepth = 16) {
  napi_value global; Check(napi_get_global(env, &global));
  napi_value objectCtor = Get(env, global, "Object"), functionCtor = Get(env, global, "Function");
  napi_value objectProto = Get(env, objectCtor, "prototype"), functionProto = Get(env, functionCtor, "prototype");
  napi_value getDescriptor = Get(env, objectCtor, "getOwnPropertyDescriptor");
  const uint32_t limitDepth = std::min<uint32_t>(std::max<uint32_t>(maxDepth, 1), 32);
  for (uint32_t depth = 0; depth < limitDepth; depth++) {
    const auto type = TypeOf(env, owner);
    if (type != napi_object && type != napi_function) return false;
    bool stop; Check(napi_strict_equals(env, owner, objectProto, &stop)); if (stop) return false;
    Check(napi_strict_equals(env, owner, functionProto, &stop)); if (stop) return false;
    napi_value names;
    Check(napi_get_all_property_names(env, owner, napi_key_own_only, napi_key_skip_symbols,
        napi_key_numbers_to_strings, &names));
    const uint32_t count = ArraySize(env, names);
    if (count > 4096) throw Error{"SIZE_LIMIT", "Too many properties on one object"};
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
      uint8_t *raw = nullptr;
      size_t byteLen = 0;
      std::string viewName;
      if (SafeBytesInfo(env, value, raw, byteLen, viewName)) return "bytes";
      bool array = false;
      Check(napi_is_array(env, value, &array));
      if (array) return "array";
      bool promise = false;
      Check(napi_is_promise(env, value, &promise));
      if (promise) return "promise";
      bool date = false;
      Check(napi_is_date(env, value, &date));
      return date ? "date" : "object";
    }
    default: return "other";
  }
}
uint32_t OptionalUint32(napi_env env, napi_value obj, const char *key, uint32_t fallback, uint32_t maxVal) {
  napi_value val = Get(env, obj, key);
  if (TypeOf(env, val) == napi_undefined) return fallback;
  uint32_t out = 0;
  Check(napi_get_value_uint32(env, val, &out));
  if (out > maxVal) throw Error{"ARGUMENT_MISMATCH", std::string("Option ") + key + " exceeds limit"};
  return out;
}
bool OptionalBool(napi_env env, napi_value obj, const char *key, bool fallback) {
  napi_value val = Get(env, obj, key);
  if (TypeOf(env, val) == napi_undefined) return fallback;
  bool out = false;
  Check(napi_get_value_bool(env, val, &out));
  return out;
}
napi_value InspectLiveObject(napi_env env, napi_value receiver, napi_value input) {
  const bool ownOnly = OptionalBool(env, input, "ownOnly", false);
  const uint32_t offset = OptionalUint32(env, input, "offset", 0, 16384);
  const uint32_t maxMembers = OptionalUint32(env, input, "limit", 256, 2048);
  const size_t maxStringBytes = OptionalUint32(env, input, "maxStringBytes", 256, 65536);
  const uint32_t maxDepth = OptionalUint32(env, input, "maxDepth", 16, 32);
  size_t textBudget = 262144;
  napi_value members; Check(napi_create_array(env, &members));
  uint32_t seen = 0, index = 0;
  const bool truncated = WalkPropertyDescriptors(env, receiver, ownOnly,
      [&](const std::string &name, uint32_t depth, const auto &describe) {
    if (depth != 0 && name == "constructor") return true;
    if (seen++ < offset) return true;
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
        } else if (type == napi_bigint) {
          napi_value text;
          if (napi_coerce_to_string(env, value, &text) == napi_ok) {
            const auto str = SafeBoundedString(env, text, maxStringBytes);
            if (!str.empty() && str.size() <= textBudget) {
              SetText(env, member, "value", str + "n");
              textBudget -= str.size();
            }
          } else {
            ClearException(env);
          }
        } else if (type == napi_null || type == napi_boolean ||
            (type == napi_number && Matches(env, value, "number"))) {
          Set(env, member, "value", value);
        }
      }
    }
    Check(napi_set_element(env, members, index++, member));
    return true;
  }, maxDepth);
  napi_value result = Object(env);
  SetText(env, result, "className", SafeClassName(env, receiver, TypeOf(env, receiver)));
  Set(env, result, "members", members);
  SetBool(env, result, "truncated", truncated);
  return result;
}
napi_value DumpValue(napi_env env, napi_value value, uint32_t maxDepth, uint32_t maxKeys, uint32_t maxItems,
    size_t maxStringBytes, size_t &textBudget, std::vector<napi_value> &visiting, uint32_t depth) {
  const auto type = TypeOf(env, value);
  if (type == napi_null || type == napi_boolean) return value;
  if (type == napi_undefined) return String(env, "[undefined]");
  if (type == napi_number) {
    double d = 0;
    Check(napi_get_value_double(env, value, &d));
    if (std::isnan(d)) return String(env, "[NaN]");
    if (std::isinf(d)) return String(env, d < 0 ? "[-Infinity]" : "[Infinity]");
    if (d == 0 && std::signbit(d)) return String(env, "[-0]");
    return value;
  }
  if (type == napi_string) {
    size_t bytes = 0;
    Check(napi_get_value_string_utf8(env, value, nullptr, 0, &bytes));
    if (bytes <= maxStringBytes && bytes <= textBudget) {
      textBudget -= bytes;
      return value;
    }
    const size_t keep = std::min<size_t>(std::min(maxStringBytes, textBudget), 256);
    const auto prefix = SafeBoundedString(env, value, keep);
    textBudget -= std::min(textBudget, prefix.size());
    return String(env, prefix + "...[truncated:" + std::to_string(bytes) + "]");
  }
  if (type == napi_bigint) {
    napi_value text;
    if (napi_coerce_to_string(env, value, &text) == napi_ok) {
      const auto str = SafeBoundedString(env, text, maxStringBytes);
      return String(env, str + "n");
    }
    ClearException(env);
    return String(env, "[BigInt]");
  }
  if (type == napi_symbol) return String(env, "[Symbol]");
  if (type == napi_function) return String(env, "[Function:" + SafeClassName(env, value, type) + "]");
  if (type != napi_object) return String(env, "[Other]");

  for (napi_value seen : visiting) {
    bool eq = false;
    if (napi_strict_equals(env, seen, value, &eq) == napi_ok && eq) return String(env, "[Circular]");
  }
  uint8_t *raw = nullptr;
  size_t byteLen = 0;
  std::string viewName;
  if (SafeBytesInfo(env, value, raw, byteLen, viewName)) {
    napi_value info = Object(env);
    SetText(env, info, "$type", viewName);
    SetNumber(env, info, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLen, 0xffffffffu)));
    const size_t preview = std::min<size_t>(byteLen, 32);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(preview * 2);
    for (size_t i = 0; i < preview; i++) {
      hex.push_back(kHex[raw[i] >> 4]);
      hex.push_back(kHex[raw[i] & 15]);
    }
    SetText(env, info, "previewHex", hex);
    return info;
  }
  bool isDate = false;
  if (napi_is_date(env, value, &isDate) == napi_ok && isDate) {
    double ms = 0;
    if (napi_get_date_value(env, value, &ms) == napi_ok && std::isfinite(ms)) {
      napi_value out = Object(env), num;
      SetText(env, out, "$type", "Date");
      Check(napi_create_double(env, ms, &num));
      Set(env, out, "ms", num);
      return out;
    }
    return String(env, "[Invalid Date]");
  }
  bool isPromise = false;
  if (napi_is_promise(env, value, &isPromise) == napi_ok && isPromise) return String(env, "[Promise]");
  bool isArray = false;
  Check(napi_is_array(env, value, &isArray));
  if (depth >= maxDepth) {
    if (isArray) return String(env, "[Array(" + std::to_string(ArraySize(env, value)) + ")]");
    return String(env, "[" + SafeClassName(env, value, type) + "]");
  }
  visiting.push_back(value);
  struct PopGuard {
    std::vector<napi_value> &v;
    ~PopGuard() { v.pop_back(); }
  } guard{visiting};
  if (isArray) {
    const uint32_t len = ArraySize(env, value);
    const uint32_t count = std::min(len, maxItems);
    napi_value out;
    Check(napi_create_array_with_length(env, count, &out));
    for (uint32_t i = 0; i < count; i++) {
      napi_value elem;
      Check(napi_get_element(env, value, i, &elem));
      Check(napi_set_element(env, out, i,
          DumpValue(env, elem, maxDepth, maxKeys, maxItems, maxStringBytes, textBudget, visiting, depth + 1)));
    }
    return out;
  }
  napi_value out = Object(env);
  uint32_t count = 0;
  WalkPropertyDescriptors(env, value, true, [&](const std::string &name, uint32_t, const auto &describe) {
    if (count >= maxKeys || name.size() > textBudget) return false;
    const napi_value descriptor = describe();
    if (TypeOf(env, descriptor) == napi_undefined) return true;
    textBudget -= name.size();
    const napi_value propVal = DescriptorValue(env, descriptor);
    napi_value encoded = nullptr;
    if (propVal == nullptr) {
      const bool g = TypeOf(env, Get(env, descriptor, "get")) == napi_function;
      const bool s = TypeOf(env, Get(env, descriptor, "set")) == napi_function;
      encoded = String(env, std::string("[Accessor:") + (g ? "get" : "") + (g && s ? "/" : "") + (s ? "set" : "") + "]");
    } else {
      encoded = DumpValue(env, propVal, maxDepth, maxKeys, maxItems, maxStringBytes, textBudget, visiting, depth + 1);
    }
    napi_property_descriptor prop {};
    prop.name = String(env, name);
    prop.value = encoded;
    prop.attributes = static_cast<napi_property_attributes>(napi_writable | napi_enumerable | napi_configurable);
    Check(napi_define_properties(env, out, 1, &prop));
    count++;
    return true;
  }, 1);
  return out;
}
void CheckCall(napi_env env, napi_status status) {
  bool pending; Check(napi_is_exception_pending(env, &pending));
  if (pending) {
    napi_value exception;
    Check(napi_get_and_clear_last_exception(env, &exception));
    throw CaptureArkException(env, exception, "ARKTS_EXCEPTION", "ArkTS threw an exception");
  }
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
napi_value EncodeReference(napi_env env, napi_value value, Request &request) {
  const auto type = TypeOf(env, value);
  napi_value result = Object(env);
  bool array = false, promise = false, bytes = false;
  uint8_t *raw = nullptr;
  size_t byteLen = 0;
  std::string viewName;
  if (type == napi_object) {
    bytes = SafeBytesInfo(env, value, raw, byteLen, viewName);
    if (!bytes) {
      Check(napi_is_array(env, value, &array));
      if (!array) Check(napi_is_promise(env, value, &promise));
    }
  }
  SetText(env, result, "$arkts", "reference");
  SetText(env, result, "kind",
      type == napi_function ? "function" : bytes ? "bytes" : array ? "array" : promise ? "promise" : "object");
  SetText(env, result, "className", bytes ? viewName : SafeClassName(env, value, type));
  if (bytes) SetNumber(env, result, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLen, 0xffffffffu)));
  SetNumber(env, result, "id", RetainObject(env, value, request));
  return result;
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
  if (type == napi_number) {
    double d = 0;
    Check(napi_get_value_double(env, value, &d));
    SetText(env, result, "$arkts", "number");
    if (std::isnan(d)) SetText(env, result, "value", "NaN");
    else if (std::isinf(d)) SetText(env, result, "value", d < 0 ? "-Infinity" : "Infinity");
    else SetText(env, result, "value", "-0");
    return result;
  }
  if (type == napi_bigint) {
    napi_value text;
    Check(napi_coerce_to_string(env, value, &text));
    SetText(env, result, "$arkts", "bigint");
    SetText(env, result, "value", Text(env, text));
    return result;
  }
  if (type != napi_object && type != napi_function)
    throw Error{"UNSUPPORTED_RETURN_TYPE", "Unsupported ArkTS value for the bridge"};
  return EncodeReference(env, value, request);
}
napi_value DecodeValue(napi_env env, napi_value value, uint32_t session, uint32_t depth = 0) {
  if (IsScalar(env, value)) return value;
  if (depth == 32 || TypeOf(env, value) != napi_object)
    throw Error{"ARGUMENT_MISMATCH", "Unsupported bridge argument or nesting depth"};
  const std::string kind = Text(env, Get(env, value, "$arkts"));
  if (kind == "reference") return ResolveObject(env, Get(env, value, "id"), session);
  if (kind == "callback") return ResolveCallback(env, Get(env, value, "id"), session);
  if (kind == "undefined") {
    napi_value result; Check(napi_get_undefined(env, &result)); return result;
  }
  if (kind == "number") {
    const std::string special = Text(env, Get(env, value, "value"));
    double d = 0;
    if (special == "NaN") d = std::numeric_limits<double>::quiet_NaN();
    else if (special == "Infinity") d = std::numeric_limits<double>::infinity();
    else if (special == "-Infinity") d = -std::numeric_limits<double>::infinity();
    else if (special == "-0") d = -0.0;
    else throw Error{"ARGUMENT_MISMATCH", "Invalid special number encoding"};
    napi_value result; Check(napi_create_double(env, d, &result)); return result;
  }
  if (kind == "bigint") {
    const std::string digits = Text(env, Get(env, value, "value"));
    if (digits.empty() || digits.size() > 4096) throw Error{"ARGUMENT_MISMATCH", "Invalid BigInt value"};
    size_t start = (digits[0] == '-') ? 1 : 0;
    if (start == digits.size() || digits.find_first_not_of("0123456789", start) != std::string::npos)
      throw Error{"ARGUMENT_MISMATCH", "Invalid BigInt digits"};
    napi_value global, bigIntCtor, arg = String(env, digits), result;
    Check(napi_get_global(env, &global));
    bigIntCtor = Get(env, global, "BigInt");
    CheckCall(env, napi_call_function(env, global, bigIntCtor, 1, &arg, &result));
    return result;
  }
  if (kind == "bytes") {
    const std::string b64 = Text(env, Get(env, value, "base64"));
    const std::string view = Text(env, Get(env, value, "view"));
    const auto bytes = DecodeBase64(b64);
    void *raw = nullptr;
    napi_value ab = nullptr;
    Check(napi_create_arraybuffer(env, bytes.size(), &raw, &ab));
    if (!bytes.empty() && raw != nullptr) std::memcpy(raw, bytes.data(), bytes.size());
    if (view == "ArrayBuffer") return ab;
    if (view == "DataView") {
      napi_value dv;
      Check(napi_create_dataview(env, bytes.size(), ab, 0, &dv));
      return dv;
    }
    napi_typedarray_type taType = napi_uint8_array;
    if (!ParseTypedArrayView(view, taType)) throw Error{"ARGUMENT_MISMATCH", "Unknown TypedArray view: " + view};
    const size_t elemSize = TypedArrayElementSize(taType);
    if (bytes.size() % elemSize != 0) throw Error{"ARGUMENT_MISMATCH", "Byte length is misaligned for " + view};
    napi_value ta;
    Check(napi_create_typedarray(env, taType, bytes.size() / elemSize, ab, 0, &ta));
    return ta;
  }
  if (kind == "date") {
    napi_value msVal = Get(env, value, "ms");
    double ms = std::numeric_limits<double>::quiet_NaN();
    if (TypeOf(env, msVal) == napi_number) Check(napi_get_value_double(env, msVal, &ms));
    napi_value result;
    Check(napi_create_date(env, ms, &result));
    return result;
  }
  if (kind == "regexp") {
    napi_value global, regexCtor, result;
    Check(napi_get_global(env, &global));
    regexCtor = Get(env, global, "RegExp");
    napi_value args[2] = {String(env, Text(env, Get(env, value, "source"))),
                          String(env, Text(env, Get(env, value, "flags")))};
    CheckCall(env, napi_new_instance(env, regexCtor, 2, args, &result));
    return result;
  }
  if (kind != "array" && kind != "record")
    throw Error{"ARGUMENT_MISMATCH", "Unknown bridge value kind"};
  napi_value items = Get(env, value, "items"), result;
  const uint32_t count = ArraySize(env, items);
  if (count > 8192) throw Error{"SIZE_LIMIT", "Argument has too many properties or elements"};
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
  if (count > 32) throw Error{"ARGUMENT_MISMATCH", "At most 32 arguments are supported"};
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
struct ScopedHandleScope {
  napi_env env;
  napi_handle_scope scope = nullptr;
  explicit ScopedHandleScope(napi_env e) : env(e) { Check(napi_open_handle_scope(env, &scope)); }
  ~ScopedHandleScope() { if (scope != nullptr) napi_close_handle_scope(env, scope); }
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
struct ResolvedType {
  napi_value constructor = nullptr;
  napi_value prototype = nullptr;
};
std::string StripArkExt(const std::string &path) {
  if (path.size() > 4 && path.compare(path.size() - 4, 4, ".ets") == 0)
    return path.substr(0, path.size() - 4);
  if (path.size() > 3 && (path.compare(path.size() - 3, 3, ".ts") == 0 ||
      path.compare(path.size() - 3, 3, ".js") == 0))
    return path.substr(0, path.size() - 3);
  return path;
}
bool FileMatches(const std::string &candidate, const std::string &wanted) {
  if (candidate == wanted) return true;
  if (candidate.empty() || wanted.empty()) return false;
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
              if (out[idx].recordName.empty() && !rc.recordName.empty()) out[idx].recordName = rc.recordName;
              if (out[idx].module.empty() && !rc.module.empty()) out[idx].module = rc.module;
              if (out[idx].file.empty() && !rc.file.empty()) out[idx].file = rc.file;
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
    if (type.name != name) continue;
    if (!module.empty() && type.module != module) continue;
    if (!file.empty() && !FileMatches(type.file, file)) continue;
    if (!recordName.empty() && type.recordName != recordName) continue;
    if (selected != nullptr)
      throw Error{"AMBIGUOUS_HEAP_TYPE", "Multiple classes match the selector. Specify module, file, or recordName"};
    selected = &type;
  }
  if (selected == nullptr) throw Error{"HEAP_TYPE_NOT_FOUND", "No loaded or registered class matches the selector"};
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
      if (m.recordName == query) return m.recordName;
    }
    // 2. Exact file match (extension-insensitive)
    std::vector<const StockModuleEntry *> exactFile;
    for (const auto &m : modules) {
      if (FileMatches(m.file, query)) exactFile.push_back(&m);
    }
    if (exactFile.size() == 1) return exactFile[0]->recordName;
    if (exactFile.size() > 1)
      throw Error{"AMBIGUOUS_MODULE", "Multiple loaded modules match the selector. Specify module or recordName"};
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
    if (suffixMatches.size() == 1) return suffixMatches[0]->recordName;
    if (suffixMatches.size() > 1)
      throw Error{"AMBIGUOUS_MODULE", "Multiple loaded modules match '" + query + "'. Specify file or recordName"};
    throw Error{"MODULE_NOT_FOUND", "No loaded module matches '" + query + "'"};
  }

  const StockModuleEntry *selected = nullptr;
  for (const auto &m : modules) {
    if (!recordName.empty() && m.recordName != recordName) continue;
    if (!module.empty() && m.module != module) continue;
    if (!file.empty() && !FileMatches(m.file, file)) continue;
    if (selected != nullptr)
      throw Error{"AMBIGUOUS_MODULE", "Multiple loaded modules match the selector. Specify recordName"};
    selected = &m;
  }
  if (selected == nullptr) throw Error{"MODULE_NOT_FOUND", "No loaded module matches the selector"};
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
  if (available == 0) throw Error{"SIZE_LIMIT", "Release live object handles before querying again"};
  napi_value limitVal = Get(env, input, "limit");
  bool hasUserLimit = false;
  uint32_t queryLimit = available;
  if (TypeOf(env, limitVal) != napi_undefined) {
    uint32_t requested = 0;
    Check(napi_get_value_uint32(env, limitVal, &requested));
    if (requested == 0 || requested > kMaxLiveObjects)
      throw Error{"ARGUMENT_MISMATCH", "Choose limit must be between 1 and " + std::to_string(kMaxLiveObjects)};
    hasUserLimit = true;
    queryLimit = std::min(available, requested);
  }
  napi_value prototype = selected.prototype;
  napi_value matches, result;
  if (!hasStock) {
    napi_value args[] = {prototype, nullptr};
    Check(napi_create_uint32(env, queryLimit, &args[1]));
    const napi_status status = napi_call_function(env, tools, query, 2, args, &matches);
    bool pending; Check(napi_is_exception_pending(env, &pending));
    if (pending) throw Error{"LIVE_HEAP_QUERY_FAILED", ExceptionMessage(env)};
    Check(status);
  } else {
    switch (QueryStockHeap(env, prototype, queryLimit, includeSubclasses, hasUserLimit, matches)) {
      case StockHeapResult::Success: break;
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
  if (count > available || (count != 0 && (state.nextLiveObject == 0 ||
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
void DecrementPendingCallbackCount(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto it = state.pendingCallbackCounts.find(session);
  if (it != state.pendingCallbackCounts.end() && it->second > 0) {
    if (--it->second == 0) state.pendingCallbackCounts.erase(it);
  }
}
using CallbackCallEntry = std::map<uint32_t, CallbackCall>::iterator;
CallbackCallEntry FinishCallbackCall(napi_env env, CallbackCallEntry entry, bool reject, napi_value value) {
  const auto &call = entry->second;
  if (call.ticket == 0) DecrementPendingCallbackCount(call.callback.session);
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
    size_t count = 33;
    napi_value values[33];
    void *data = nullptr;
    Check(napi_get_cb_info(env, info, &count, values, nullptr, &data));
    if (count > 32) throw Error{"ARGUMENT_MISMATCH", "At most 32 callback arguments are supported"};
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
      if (index == 256 || state.discovered.size() + staged.size() >= 1024 || state.next_discovery == 0)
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
  if (operation == "heap.object.releaseMany") {
    napi_value list = Get(env, input, "objects");
    const uint32_t count = ArraySize(env, list);
    if (count > kMaxLiveObjects) throw Error{"SIZE_LIMIT", "Too many object IDs to release"};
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
  if (operation == "heap.object.inspect") return InspectLiveObject(env, receiver, input);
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
    napi_value result; Check(napi_get_boolean(env, matched, &result)); return result;
  }
  if (operation == "heap.object.toString") {
    napi_value text;
    CheckCall(env, napi_coerce_to_string(env, receiver, &text));
    return String(env, Text(env, text));
  }
  if (operation == "heap.object.wait") {
    bool promise; Check(napi_is_promise(env, receiver, &promise));
    if (!promise) throw Error{"ARGUMENT_MISMATCH", "Expected an ArkTS Promise"};
    return WaitPromise(env, receiver, request);
  }
  if (operation == "heap.object.has" || operation == "heap.object.delete") {
    napi_value key = Get(env, input, "property");
    if (TypeOf(env, key) != napi_string) throw Error{"ARGUMENT_MISMATCH", "Expected a property name"};
    bool ok = false;
    if (operation == "heap.object.has") {
      const bool ownOnly = OptionalBool(env, input, "ownOnly", false);
      CheckCall(env, ownOnly ? napi_has_own_property(env, receiver, key, &ok)
                             : napi_has_property(env, receiver, key, &ok));
    } else {
      CheckCall(env, napi_delete_property(env, receiver, key, &ok));
    }
    napi_value result; Check(napi_get_boolean(env, ok, &result)); return result;
  }
  if (operation == "heap.object.keys") {
    const bool enumerableOnly = OptionalBool(env, input, "enumerableOnly", false);
    const napi_key_filter filter = static_cast<napi_key_filter>(
        napi_key_skip_symbols | (enumerableOnly ? napi_key_enumerable : napi_key_all_properties));
    napi_value names;
    Check(napi_get_all_property_names(env, receiver, napi_key_own_only, filter,
        napi_key_numbers_to_strings, &names));
    if (ArraySize(env, names) > 8192) throw Error{"SIZE_LIMIT", "Object has too many own keys"};
    return names;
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
  if (operation == "heap.object.bytes" || operation == "heap.object.writeBytes") {
    uint8_t *raw = nullptr;
    size_t byteLength = 0;
    std::string viewName;
    if (!SafeBytesInfo(env, receiver, raw, byteLength, viewName))
      throw Error{"ARGUMENT_MISMATCH", "Expected an ArrayBuffer, TypedArray, or DataView"};
    const uint32_t offset = OptionalUint32(env, input, "offset", 0, 0xffffffffu);
    if (offset > byteLength) throw Error{"ARGUMENT_MISMATCH", "Byte offset out of range"};
    if (operation == "heap.object.writeBytes") {
      const auto bytes = DecodeBase64(Text(env, Get(env, input, "base64")));
      if (bytes.size() > byteLength - offset) throw Error{"ARGUMENT_MISMATCH", "Write exceeds buffer length"};
      if (!bytes.empty() && raw != nullptr) std::memcpy(raw + offset, bytes.data(), bytes.size());
      napi_value result; Check(napi_create_uint32(env, static_cast<uint32_t>(bytes.size()), &result));
      return result;
    }
    const uint32_t maxChunk = 1024 * 1024;
    const uint32_t remaining = static_cast<uint32_t>(std::min<size_t>(byteLength - offset, maxChunk));
    const uint32_t length = OptionalUint32(env, input, "length", remaining, maxChunk);
    if (length > byteLength - offset) throw Error{"ARGUMENT_MISMATCH", "Byte slice length out of range"};
    napi_value result = Object(env);
    SetText(env, result, "view", viewName);
    SetNumber(env, result, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLength, 0xffffffffu)));
    SetNumber(env, result, "offset", offset);
    SetNumber(env, result, "length", length);
    SetText(env, result, "base64", (length > 0 && raw != nullptr) ? EncodeBase64(raw + offset, length) : std::string{});
    return result;
  }
  if (operation == "heap.object.items") {
    const uint32_t size = ArraySize(env, receiver);
    uint32_t offset, limit;
    Check(napi_get_value_uint32(env, Get(env, input, "offset"), &offset));
    Check(napi_get_value_uint32(env, Get(env, input, "limit"), &limit));
    if (offset > size || limit > 4096) throw Error{"ARGUMENT_MISMATCH", "Invalid array slice"};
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
    return InvokeValue(env, receiver, function, Get(env, input, "arguments"), request, ShouldWait(env, input));
  }
  if (operation == "heap.object.invokeSuper") {
    napi_value name = Get(env, input, "method");
    if (TypeOf(env, name) != napi_string)
      throw Error{"ARGUMENT_MISMATCH", "Expected a method name"};
    const uint32_t explicitDepth = OptionalUint32(env, input, "depth", 0, 32);
    const uint32_t startDepth = explicitDepth > 0 ? explicitDepth : (TypeOf(env, receiver) == napi_function ? 1 : 2);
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
      napi_value global; Check(napi_get_global(env, &global));
      napi_value objectCtor = Get(env, global, "Object");
      napi_value getDesc = Get(env, objectCtor, "getOwnPropertyDescriptor");
      napi_value args[2] = {current, name}, desc;
      Check(napi_call_function(env, objectCtor, getDesc, 2, args, &desc));
      if (TypeOf(env, desc) == napi_object) function = DescriptorValue(env, desc);
    } else {
      CheckCall(env, napi_get_property(env, current, name, &function));
    }
    if (function == nullptr || TypeOf(env, function) != napi_function)
      throw Error{"METHOD_NOT_FOUND", "No callable superclass method matches the name"};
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
  if (operation == "global.get") {
    napi_value global;
    Check(napi_get_global(env, &global));
    return EncodeReference(env, global, transport);
  }
  if (operation == "heap.choose")
    return ChooseLiveObjects(env, request, transport);
  if (operation == "heap.types") {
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
        if (sourceFilter == "runtime" && !type.runtime) continue;
        if (sourceFilter == "registered" && !type.registered) continue;
        const char *src = (sourceFilter == "runtime")
            ? "vm-runtime"
            : (type.registered ? "app-registration" : "vm-runtime");
        metas.push_back(ClassMeta{type.name, type.module, type.file, type.recordName, src});
      }
    }
    napi_value types;
    Check(napi_create_array_with_length(env, metas.size(), &types));
    uint32_t index = 0;
    for (const auto &type : metas) {
      napi_value info = Object(env);
      SetText(env, info, "name", type.name);
      if (!type.module.empty()) SetText(env, info, "module", type.module);
      if (!type.file.empty()) SetText(env, info, "file", type.file);
      if (!type.recordName.empty()) SetText(env, info, "recordName", type.recordName);
      SetText(env, info, "source", type.source);
      Check(napi_set_element(env, types, index++, info));
    }
    return types;
  }
  if (operation == "heap.type.use") {
    const auto type = ResolveType(env, Get(env, request, "selector"));
    return EncodeValue(env, type.constructor, transport);
  }
  if (operation == "vm.modules") {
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
      if (!modules[i].module.empty()) SetText(env, info, "module", modules[i].module);
      if (!modules[i].file.empty()) SetText(env, info, "file", modules[i].file);
      Check(napi_set_element(env, list, i, info));
    }
    return list;
  }
  if (operation == "vm.module.exports") {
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
  if (pending) {
    napi_value exception;
    Check(napi_get_and_clear_last_exception(env, &exception));
    throw CaptureArkException(env, exception, "ARKTS_EXCEPTION", "ArkTS threw an exception");
  }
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
      if (!error.arktsName.empty()) SetText(env, detail, "arktsName", error.arktsName);
      if (!error.arktsCode.empty()) SetText(env, detail, "arktsCode", error.arktsCode);
      if (!error.arktsStack.empty()) SetText(env, detail, "arktsStack", error.arktsStack);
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
    state.pendingCallbackCounts.clear();
    state.pendingObjectReaps.clear();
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
  napi_property_descriptor attachDesc = {"attach", nullptr,
    [](napi_env env, napi_callback_info) -> napi_value {
      try {
        Initialize(env);
        napi_value result; Check(napi_get_undefined(env, &result)); return result;
      } catch (const Error &error) {
        ClearException(env); napi_throw_error(env, error.code.c_str(), error.message.c_str()); return nullptr;
      }
    }, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &attachDesc);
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

BRIDGE_EXPORT uint32_t frida_arkts_bridge_ready() {
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.ready ? 1u : 0u;
}
BRIDGE_EXPORT uint32_t frida_arkts_bridge_pending_callbacks(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0) return 0;
  const auto it = state.pendingCallbackCounts.find(session);
  return it == state.pendingCallbackCounts.end() ? 0u : it->second;
}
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
BRIDGE_EXPORT uint32_t frida_arkts_bridge_release_object(uint32_t session, uint32_t objectId) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0 || objectId == 0) return 0;
  if (state.pendingObjectReaps.size() >= kMaxLiveObjects * 2) return 0;
  state.pendingObjectReaps.emplace_back(session, objectId);
  QueueResourceReap();
  return 1;
}
BRIDGE_EXPORT uint32_t frida_arkts_bridge_close(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  const uint32_t removed = state.sessions.erase(session);
  state.pendingCallbackCounts.erase(session);
  for (auto i = state.requests.begin(); i != state.requests.end(); ) {
    if (i->second->session == session) i = state.requests.erase(i);
    else ++i;
  }
  QueueResourceReap();
  return removed;
}
