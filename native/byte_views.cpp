#include "byte_views.h"

namespace arkts {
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
  if (input.size() % 4 != 0)
    throw Error{"ARGUMENT_MISMATCH", "Invalid Base64 length"};
  auto decodeChar = [](unsigned char c) -> int {
    if (c >= 'A' && c <= 'Z')
      return c - 'A';
    if (c >= 'a' && c <= 'z')
      return c - 'a' + 26;
    if (c >= '0' && c <= '9')
      return c - '0' + 52;
    if (c == '+')
      return 62;
    if (c == '/')
      return 63;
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
    if (c < 0 || d < 0)
      throw Error{"ARGUMENT_MISMATCH", "Invalid Base64 payload"};
    const uint32_t triple = (uint32_t(a) << 18) | (uint32_t(b) << 12) | (uint32_t(c) << 6) | uint32_t(d);
    out.push_back(static_cast<uint8_t>((triple >> 16) & 0xff));
    if (!pad2)
      out.push_back(static_cast<uint8_t>((triple >> 8) & 0xff));
    if (!pad3)
      out.push_back(static_cast<uint8_t>(triple & 0xff));
  }
  return out;
}

size_t TypedArrayElementSize(napi_typedarray_type type) {
  switch (type) {
  case napi_int8_array:
  case napi_uint8_array:
  case napi_uint8_clamped_array:
    return 1;
  case napi_int16_array:
  case napi_uint16_array:
    return 2;
  case napi_int32_array:
  case napi_uint32_array:
  case napi_float32_array:
    return 4;
  case napi_float64_array:
  case napi_bigint64_array:
  case napi_biguint64_array:
    return 8;
  }
  return 1;
}

static const char *TypedArrayViewName(napi_typedarray_type type) {
  switch (type) {
  case napi_int8_array:
    return "Int8Array";
  case napi_uint8_array:
    return "Uint8Array";
  case napi_uint8_clamped_array:
    return "Uint8ClampedArray";
  case napi_int16_array:
    return "Int16Array";
  case napi_uint16_array:
    return "Uint16Array";
  case napi_int32_array:
    return "Int32Array";
  case napi_uint32_array:
    return "Uint32Array";
  case napi_float32_array:
    return "Float32Array";
  case napi_float64_array:
    return "Float64Array";
  case napi_bigint64_array:
    return "BigInt64Array";
  case napi_biguint64_array:
    return "BigUint64Array";
  }
  return "TypedArray";
}

bool ParseTypedArrayView(const std::string &view, napi_typedarray_type &type) {
  if (view == "Int8Array") {
    type = napi_int8_array;
    return true;
  }
  if (view == "Uint8Array") {
    type = napi_uint8_array;
    return true;
  }
  if (view == "Uint8ClampedArray") {
    type = napi_uint8_clamped_array;
    return true;
  }
  if (view == "Int16Array") {
    type = napi_int16_array;
    return true;
  }
  if (view == "Uint16Array") {
    type = napi_uint16_array;
    return true;
  }
  if (view == "Int32Array") {
    type = napi_int32_array;
    return true;
  }
  if (view == "Uint32Array") {
    type = napi_uint32_array;
    return true;
  }
  if (view == "Float32Array") {
    type = napi_float32_array;
    return true;
  }
  if (view == "Float64Array") {
    type = napi_float64_array;
    return true;
  }
  if (view == "BigInt64Array") {
    type = napi_bigint64_array;
    return true;
  }
  if (view == "BigUint64Array") {
    type = napi_biguint64_array;
    return true;
  }
  return false;
}

bool SafeBytesInfo(napi_env env, napi_value value, uint8_t *&data, size_t &byteLength,
                   std::string &viewName) {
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

} // namespace arkts
