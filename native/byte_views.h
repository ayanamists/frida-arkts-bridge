#pragma once

#include "napi_values.h"
#include <vector>

namespace arkts {
std::string EncodeBase64(const uint8_t *data, size_t size);
std::vector<uint8_t> DecodeBase64(const std::string &input);
size_t TypedArrayElementSize(napi_typedarray_type type);
bool ParseTypedArrayView(const std::string &view, napi_typedarray_type &type);
bool SafeBytesInfo(napi_env env, napi_value value, uint8_t *&data, size_t &byteLength, std::string &viewName);

} // namespace arkts
