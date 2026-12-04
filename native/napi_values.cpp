#include "napi_values.h"
#include <algorithm>
#include <cmath>

namespace arkts {
void Check(napi_status status) {
  if (status != napi_ok)
    throw Error{"NAPI_ERROR", "NAPI operation failed: " + std::to_string(status)};
}

napi_value String(napi_env env, const std::string &value) {
  napi_value result;
  Check(napi_create_string_utf8(env, value.data(), value.size(), &result));
  return result;
}

std::string Text(napi_env env, napi_value value) {
  size_t size;
  Check(napi_get_value_string_utf8(env, value, nullptr, 0, &size));
  if (size > kMaxBytes)
    throw Error{"SIZE_LIMIT", "String exceeds the bridge limit"};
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
  if (!array)
    throw Error{"ARGUMENT_MISMATCH", "Expected an array"};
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
  return (type == "string" && actual == napi_string) || (type == "boolean" && actual == napi_boolean) ||
         (type == "null" && actual == napi_null) || (type == "void" && actual == napi_undefined);
}

bool SupportedType(const std::string &type, bool result) {
  return type == "number" || type == "string" || type == "boolean" || type == "null" ||
         (result && type == "void");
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
  if (napi_typeof(env, value, &type) != napi_ok || type != napi_string)
    return {};
  size_t size = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &size) != napi_ok) {
    ClearException(env);
    return {};
  }
  if (size == 0)
    return {};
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

static std::string SafeExceptionProp(napi_env env, napi_value obj, const char *key, size_t maxBytes,
                                     bool allowNumber) {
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
  if (type == napi_string)
    return SafeBoundedString(env, prop, maxBytes);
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

Error CaptureArkException(napi_env env, napi_value exception, const char *bridgeCode,
                          const char *fallbackMessage) {
  Error error{bridgeCode, fallbackMessage, {}, {}, {}};
  napi_value text;
  if (napi_coerce_to_string(env, exception, &text) == napi_ok) {
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
      ClearException(env);
    } else {
      const auto coerced = SafeBoundedString(env, text, 16384);
      if (!coerced.empty())
        error.message = coerced;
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

napi_valuetype TypeOf(napi_env env, napi_value value) {
  napi_valuetype type;
  Check(napi_typeof(env, value, &type));
  return type;
}

std::string SelectorField(napi_env env, napi_value selector, const char *key, bool required) {
  napi_value value = Get(env, selector, key);
  if (!required && TypeOf(env, value) == napi_undefined)
    return {};
  if (TypeOf(env, value) != napi_string)
    throw Error{"ARGUMENT_MISMATCH", std::string("Expected a string for type selector ") + key};
  std::string field = Text(env, value);
  if (field.empty() || field.size() > 1024 || field.find('\0') != std::string::npos)
    throw Error{"ARGUMENT_MISMATCH", std::string("Invalid type selector ") + key};
  return field;
}

bool IsScalar(napi_env env, napi_value value) {
  return Matches(env, value, "number") || Matches(env, value, "string") || Matches(env, value, "boolean") ||
         Matches(env, value, "null");
}

uint32_t OptionalUint32(napi_env env, napi_value obj, const char *key, uint32_t fallback, uint32_t maxVal) {
  napi_value val = Get(env, obj, key);
  if (TypeOf(env, val) == napi_undefined)
    return fallback;
  uint32_t out = 0;
  Check(napi_get_value_uint32(env, val, &out));
  if (out > maxVal)
    throw Error{"ARGUMENT_MISMATCH", std::string("Option ") + key + " exceeds limit"};
  return out;
}

bool OptionalBool(napi_env env, napi_value obj, const char *key, bool fallback) {
  napi_value val = Get(env, obj, key);
  if (TypeOf(env, val) == napi_undefined)
    return fallback;
  bool out = false;
  Check(napi_get_value_bool(env, val, &out));
  return out;
}

void CheckCall(napi_env env, napi_status status) {
  bool pending;
  Check(napi_is_exception_pending(env, &pending));
  if (pending) {
    napi_value exception;
    Check(napi_get_and_clear_last_exception(env, &exception));
    throw CaptureArkException(env, exception, "ARKTS_EXCEPTION", "ArkTS threw an exception");
  }
  Check(status);
}

} // namespace arkts
