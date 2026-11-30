#include <napi/native_api.h>
#include <cstdlib>
#include <cstdio>
#include <dlfcn.h>
#include <string>

#include "gadget_config.h"

namespace {
void *gadget = nullptr;

napi_value Fail(napi_env env, const char *message) {
  napi_throw_error(env, nullptr, message);
  return nullptr;
}

napi_value Load(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc != 1)
    return Fail(env, "load requires the App files directory");
  size_t length = 0;
  if (napi_get_value_string_utf8(env, argv[0], nullptr, 0, &length) != napi_ok || length == 0)
    return Fail(env, "Invalid App files directory");
  std::string directory(length + 1, '\0');
  if (napi_get_value_string_utf8(env, argv[0], directory.data(), directory.size(), &length) != napi_ok)
    return Fail(env, "Cannot read App files directory");
  directory.resize(length);
  if (directory[0] != '/' || directory.find('\0') != std::string::npos)
    return Fail(env, "App files directory must be an absolute path");
  if (gadget == nullptr) {
    const std::string path = directory + "/frida-gadget-required.config.json";
    FILE *file = fopen(path.c_str(), "w");
    if (file == nullptr)
      return Fail(env, "Cannot create Gadget configuration");
    const bool written = fwrite(kGadgetConfig, 1, sizeof(kGadgetConfig) - 1, file) == sizeof(kGadgetConfig) - 1;
    const bool closed = fclose(file) == 0;
    if (!written || !closed)
      return Fail(env, "Cannot write Gadget configuration");
    if (setenv("FRIDA_GADGET_CONFIG", path.c_str(), 1) != 0)
      return Fail(env, "Cannot select Gadget configuration");
    gadget = dlopen("libfrida-gadget.so", RTLD_NOW | RTLD_LOCAL);
    if (gadget == nullptr) {
      const char *error = dlerror();
      return Fail(env, error != nullptr ? error : "Gadget dlopen failed");
    }
  }
  napi_value result;
  napi_get_boolean(env, true, &result);
  return result;
}

napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor desc = {"load", nullptr, Load, nullptr, nullptr, nullptr, napi_default, nullptr};
  napi_define_properties(env, exports, 1, &desc);
  return exports;
}
napi_module module = {1, 0, nullptr, Init, "gadgetloader", nullptr, {0}};
__attribute__((constructor)) void Register() { napi_module_register(&module); }
}
