cmake_minimum_required(VERSION 3.16)
project(frida_arkts_bridge LANGUAGES CXX)
add_library(arktsbridge SHARED
  native/bridge.cpp
  native/request_dispatch.cpp
  native/value_codec.cpp
  native/callbacks.cpp
  native/runtime_discovery.cpp
  native/transport.cpp
  native/napi_values.cpp
  native/byte_views.cpp
  native/object_inspection.cpp
  native/stock_heap.cpp
  native/compat/ark_runtime.cpp)
target_compile_features(arktsbridge PRIVATE cxx_std_17)
target_compile_options(arktsbridge PRIVATE -Wall -Wextra -Werror -Wno-unused-command-line-argument)
set_target_properties(arktsbridge PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_link_libraries(arktsbridge PRIVATE libace_napi.z.so dl)
