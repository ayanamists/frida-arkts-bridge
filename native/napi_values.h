#pragma once

#include <napi/native_api.h>
#include <string>

namespace arkts {
constexpr size_t kMaxBytes = 4 * 1024 * 1024;

struct Error {
  std::string code;
  std::string message;
  std::string arktsName{};
  std::string arktsCode{};
  std::string arktsStack{};
};

void Check(napi_status status);
napi_value String(napi_env env, const std::string &value);
std::string Text(napi_env env, napi_value value);
napi_value Object(napi_env env);
napi_value Get(napi_env env, napi_value value, const char *name);
void Set(napi_env env, napi_value object, const char *name, napi_value value);
void SetText(napi_env env, napi_value object, const char *name, const std::string &value);
void SetNumber(napi_env env, napi_value object, const char *name, uint32_t value);
void SetBool(napi_env env, napi_value object, const char *name, bool value);
napi_value Json(napi_env env, const char *operation, napi_value input);
napi_value Element(napi_env env, napi_value array, uint32_t index);
uint32_t ArraySize(napi_env env, napi_value value);
bool Matches(napi_env env, napi_value value, const std::string &type);
bool SupportedType(const std::string &type, bool result);
void ClearException(napi_env env);
std::string ExceptionMessage(napi_env env);
std::string SafeBoundedString(napi_env env, napi_value value, size_t maxBytes);
Error CaptureArkException(napi_env env, napi_value exception, const char *bridgeCode,
                          const char *fallbackMessage);
napi_valuetype TypeOf(napi_env env, napi_value value);
std::string SelectorField(napi_env env, napi_value selector, const char *key, bool required);
bool IsScalar(napi_env env, napi_value value);
uint32_t OptionalUint32(napi_env env, napi_value obj, const char *key, uint32_t fallback, uint32_t maxVal);
bool OptionalBool(napi_env env, napi_value obj, const char *key, bool fallback);
void CheckCall(napi_env env, napi_status status);

} // namespace arkts
