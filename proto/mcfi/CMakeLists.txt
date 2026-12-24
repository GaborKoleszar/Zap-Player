# Standalone prototype: motion-compensated frame interpolation, CPU vs GPU.
# Not part of the Zap build. Configure with:
#   cmake -S proto/mcfi -B build/mcfi -G "Visual Studio 17 2022" -A x64
#   cmake --build build/mcfi --config Release
cmake_minimum_required(VERSION 3.24)
project(mcfi_proto LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(/W3 /utf-8 /permissive- /MP /O2)
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)

set(MPV_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/mpv)
add_library(mpv::mpv SHARED IMPORTED GLOBAL)
set_target_properties(mpv::mpv PROPERTIES
  IMPORTED_IMPLIB ${MPV_DIR}/mpv.lib
  IMPORTED_LOCATION ${MPV_DIR}/libmpv-2.dll
  INTERFACE_INCLUDE_DIRECTORIES ${MPV_DIR}/include)

add_executable(probe_render_api src/probe_render_api.cpp)
target_link_libraries(probe_render_api PRIVATE mpv::mpv)
add_custom_command(TARGET probe_render_api POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MPV_DIR}/libmpv-2.dll $<TARGET_FILE_DIR:probe_render_api>)

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/bench.cpp)
  add_executable(mcfi_bench src/bench.cpp src/cpu_engine.cpp src/gpu_engine.cpp src/common.cpp)
  target_link_libraries(mcfi_bench PRIVATE d3d11 dxgi d3dcompiler)
  # cpu_engine.cpp has AVX2 paths chosen at run time; compile it with AVX2 enabled.
  set_source_files_properties(src/cpu_engine.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
  target_compile_definitions(mcfi_bench PRIVATE MCFI_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
endif()

add_executable(probe_live_switch src/probe_live_switch.cpp)
target_link_libraries(probe_live_switch PRIVATE mpv::mpv)
