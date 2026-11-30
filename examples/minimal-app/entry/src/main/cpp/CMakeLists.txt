cmake_minimum_required(VERSION 3.16)
project(frida_arkts_preview LANGUAGES CXX)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../../../required.config.json" GADGET_CONFIG)
configure_file(gadget_config.h.in gadget_config.h @ONLY)
add_library(gadgetloader SHARED gadget_loader.cpp)
target_compile_features(gadgetloader PRIVATE cxx_std_17)
target_include_directories(gadgetloader PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(gadgetloader PRIVATE -Wall -Wextra -Werror -Wno-unused-command-line-argument)
target_link_libraries(gadgetloader PRIVATE libace_napi.z.so dl)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../../../.." "${CMAKE_CURRENT_BINARY_DIR}/arkts-bridge")
