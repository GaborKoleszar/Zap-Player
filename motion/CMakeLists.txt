# Motion-compensated frame interpolation: shared maths, the CPU reference used by the tests, and
# the D3D11 compute engine. Shaders are compiled here by fxc, never at run time.
file(GLOB VP_MOTION_SOURCES CONFIGURE_DEPENDS src/*.cpp)
add_library(vp_motion STATIC ${VP_MOTION_SOURCES})
target_include_directories(vp_motion PUBLIC include)
target_link_libraries(vp_motion PUBLIC d3d11)

# fxc ships with the Windows SDK; prefer the SDK this build targets, else the newest one installed.
set(_kits "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin")
file(GLOB _fxc_candidates "${_kits}/*/x64/fxc.exe")
list(SORT _fxc_candidates COMPARE NATURAL ORDER DESCENDING)
find_program(FXC_EXECUTABLE fxc
  HINTS "${_kits}/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64" ${_fxc_candidates}
  NO_DEFAULT_PATH)
if(NOT FXC_EXECUTABLE)
  list(GET _fxc_candidates 0 FXC_EXECUTABLE)
endif()
if(NOT FXC_EXECUTABLE OR NOT EXISTS "${FXC_EXECUTABLE}")
  message(FATAL_ERROR "fxc.exe (Windows SDK) not found; it compiles the motion shaders.")
endif()

set(_hlsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/motion.hlsl)
set(_params ${CMAKE_CURRENT_SOURCE_DIR}/include/vp/motion/params.h)
set(_gen ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${_gen})
set(_headers)
foreach(entry cs_luma cs_down cs_coarse cs_hist cs_argmax cs_me cs_pick cs_interp)
  set(_out ${_gen}/motion_${entry}.h)
  add_custom_command(OUTPUT ${_out}
    COMMAND "${FXC_EXECUTABLE}" /nologo /T cs_5_0 /E ${entry} /O3 /WX /Vn g_${entry}
            /I "${CMAKE_CURRENT_SOURCE_DIR}/include" /Fh "${_out}" "${_hlsl}"
    DEPENDS ${_hlsl} ${_params}
    COMMENT "fxc ${entry}"
    VERBATIM)
  list(APPEND _headers ${_out})
endforeach()
add_custom_target(vp_motion_shaders DEPENDS ${_headers})
add_dependencies(vp_motion vp_motion_shaders)
target_include_directories(vp_motion PRIVATE ${_gen})
