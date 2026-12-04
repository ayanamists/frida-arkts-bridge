#include "value_codec.h"
#include "byte_views.h"
#include "napi_values.h"
#include "object_inspection.h"
#include <cmath>
#include <cstring>
#include <limits>

namespace arkts {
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
  uint32_t id;
  Check(napi_get_value_uint32(env, token, &id));
  auto found = state.callbacks.find({session, id});
  if (found == state.callbacks.end())
    throw Error{"CALLBACK_CLOSED", "Callback has been released"};
  napi_value function;
  Check(napi_get_reference_value(env, found->second.function, &function));
  return function;
}

uint32_t RetainObject(napi_env env, napi_value value, Request &request) {
  if (state.liveObjects.size() == kMaxLiveObjects || state.nextLiveObject == 0)
    throw Error{"SIZE_LIMIT", "Live object handle limit exceeded"};
  if (!request.delivered)
    request.delivered = std::make_shared<bool>(false);
  const uint32_t id = state.nextLiveObject++;
  auto entry =
      state.liveObjects.emplace(id, LiveObject{request.session, request.id, request.delivered, nullptr})
          .first;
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
      if (!array)
        Check(napi_is_promise(env, value, &promise));
    }
  }
  SetText(env, result, "$arkts", "reference");
  SetText(env, result, "kind",
          type == napi_function ? "function"
          : bytes               ? "bytes"
          : array               ? "array"
          : promise             ? "promise"
                                : "object");
  SetText(env, result, "className", bytes ? viewName : SafeClassName(env, value, type));
  if (bytes)
    SetNumber(env, result, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLen, 0xffffffffu)));
  SetNumber(env, result, "id", RetainObject(env, value, request));
  return result;
}

napi_value EncodeValue(napi_env env, napi_value value, Request &request, bool voidAsNull) {
  if (IsScalar(env, value))
    return value;
  const auto type = TypeOf(env, value);
  if (type == napi_undefined && voidAsNull) {
    napi_value result;
    Check(napi_get_null(env, &result));
    return result;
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
    if (std::isnan(d))
      SetText(env, result, "value", "NaN");
    else if (std::isinf(d))
      SetText(env, result, "value", d < 0 ? "-Infinity" : "Infinity");
    else
      SetText(env, result, "value", "-0");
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

napi_value DecodeValue(napi_env env, napi_value value, uint32_t session, uint32_t depth) {
  if (IsScalar(env, value))
    return value;
  if (depth == 32 || TypeOf(env, value) != napi_object)
    throw Error{"ARGUMENT_MISMATCH", "Unsupported bridge argument or nesting depth"};
  const std::string kind = Text(env, Get(env, value, "$arkts"));
  if (kind == "reference")
    return ResolveObject(env, Get(env, value, "id"), session);
  if (kind == "callback")
    return ResolveCallback(env, Get(env, value, "id"), session);
  if (kind == "undefined") {
    napi_value result;
    Check(napi_get_undefined(env, &result));
    return result;
  }
  if (kind == "number") {
    const std::string special = Text(env, Get(env, value, "value"));
    double d = 0;
    if (special == "NaN")
      d = std::numeric_limits<double>::quiet_NaN();
    else if (special == "Infinity")
      d = std::numeric_limits<double>::infinity();
    else if (special == "-Infinity")
      d = -std::numeric_limits<double>::infinity();
    else if (special == "-0")
      d = -0.0;
    else
      throw Error{"ARGUMENT_MISMATCH", "Invalid special number encoding"};
    napi_value result;
    Check(napi_create_double(env, d, &result));
    return result;
  }
  if (kind == "bigint") {
    const std::string digits = Text(env, Get(env, value, "value"));
    if (digits.empty() || digits.size() > 4096)
      throw Error{"ARGUMENT_MISMATCH", "Invalid BigInt value"};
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
    if (!bytes.empty() && raw != nullptr)
      std::memcpy(raw, bytes.data(), bytes.size());
    if (view == "ArrayBuffer")
      return ab;
    if (view == "DataView") {
      napi_value dv;
      Check(napi_create_dataview(env, bytes.size(), ab, 0, &dv));
      return dv;
    }
    napi_typedarray_type taType = napi_uint8_array;
    if (!ParseTypedArrayView(view, taType))
      throw Error{"ARGUMENT_MISMATCH", "Unknown TypedArray view: " + view};
    const size_t elemSize = TypedArrayElementSize(taType);
    if (bytes.size() % elemSize != 0)
      throw Error{"ARGUMENT_MISMATCH", "Byte length is misaligned for " + view};
    napi_value ta;
    Check(napi_create_typedarray(env, taType, bytes.size() / elemSize, ab, 0, &ta));
    return ta;
  }
  if (kind == "date") {
    napi_value msVal = Get(env, value, "ms");
    double ms = std::numeric_limits<double>::quiet_NaN();
    if (TypeOf(env, msVal) == napi_number)
      Check(napi_get_value_double(env, msVal, &ms));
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
  if (count > 8192)
    throw Error{"SIZE_LIMIT", "Argument has too many properties or elements"};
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
      napi_property_descriptor property{};
      property.name = Element(env, item, 0);
      property.value = DecodeValue(env, Element(env, item, 1), session, depth + 1);
      property.attributes =
          static_cast<napi_property_attributes>(napi_writable | napi_enumerable | napi_configurable);
      Check(napi_define_properties(env, result, 1, &property));
    }
  }
  return result;
}

std::vector<napi_value> CallArguments(napi_env env, napi_value arguments, uint32_t session) {
  const uint32_t count = ArraySize(env, arguments);
  if (count > 32)
    throw Error{"ARGUMENT_MISMATCH", "At most 32 arguments are supported"};
  std::vector<napi_value> values;
  values.reserve(count);
  for (uint32_t i = 0; i < count; i++)
    values.push_back(DecodeValue(env, Element(env, arguments, i), session));
  return values;
}

} // namespace arkts
