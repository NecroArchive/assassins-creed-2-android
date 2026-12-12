# DXVK native 1.9.2b, D3D9 only (dxso + d3d9 + dxvk core), static, for the Android app and
# the Linux debug host. Source prepared by prepare.py + shaders.py (from nfsu2-recompiled,
# ports/dxvk_android, MIT; DXVK itself is zlib, see DXVK-LICENSE).
cmake_minimum_required(VERSION 3.18)
project(ac_dxvk9 C CXX)
set(DXVK_SOURCE "" CACHE PATH "Source prepared by prepare.py")
if(NOT EXISTS "${DXVK_SOURCE}/PINNED_REVISION" OR NOT EXISTS "${DXVK_SOURCE}/generated")
  message(FATAL_ERROR "Run gfx/dxvk9/prepare.py and shaders.py first (DXVK_SOURCE=${DXVK_SOURCE})")
endif()
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/prepare.py" WANT_SHA)
file(READ "${DXVK_SOURCE}/ANDROID_PREPARE_SHA256" HAVE_SHA)
string(STRIP "${HAVE_SHA}" HAVE_SHA)
if(NOT WANT_SHA STREQUAL HAVE_SHA)
  message(FATAL_ERROR "DXVK source is stale: rerun gfx/dxvk9/prepare.py")
endif()
set(S "${DXVK_SOURCE}/src")
file(GLOB UTIL "${S}/util/*.cpp" "${S}/util/com/*.cpp" "${S}/util/config/*.cpp" "${S}/util/log/*.cpp"
  "${S}/util/sha1/*.c" "${S}/util/sha1/*.cpp" "${S}/util/sync/*.cpp")
list(FILTER UTIL EXCLUDE REGEX "util_gdi.cpp$")
list(APPEND UTIL "${S}/util/platform/util_env_linux.cpp" "${S}/util/platform/util_luid_linux.cpp"
  "${S}/util/platform/util_string_linux.cpp" "${S}/util/platform/thread_native.cpp")
file(GLOB GRAPHICS "${S}/dxso/*.cpp" "${S}/spirv/*.cpp" "${S}/vulkan/*.cpp" "${S}/dxvk/*.cpp"
  "${S}/dxvk/hud/*.cpp" "${S}/d3d9/*.cpp")
list(FILTER GRAPHICS EXCLUDE REGEX "dxvk_open(vr|xr).cpp$")
add_library(ac_dxvk9 STATIC ${UTIL} ${GRAPHICS} ${CMAKE_CURRENT_SOURCE_DIR}/android_wsi.cpp)
target_compile_features(ac_dxvk9 PUBLIC cxx_std_17)
target_compile_definitions(ac_dxvk9 PUBLIC DXVK_NATIVE DXVK_PLATFORM_LINUX DXVK_WSI_ANDROID NOMINMAX)
if(ANDROID)
  target_compile_definitions(ac_dxvk9 PUBLIC VK_USE_PLATFORM_ANDROID_KHR)
endif()
target_include_directories(ac_dxvk9 PUBLIC "${DXVK_SOURCE}" "${DXVK_SOURCE}/include" "${S}/util"
  "${DXVK_SOURCE}/include/native" "${DXVK_SOURCE}/include/native/windows"
  "${DXVK_SOURCE}/include/native/directx" "${DXVK_SOURCE}/generated")
target_include_directories(ac_dxvk9 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
if(ANDROID)
  target_compile_options(ac_dxvk9 PRIVATE -O3 -march=armv8-a -moutline-atomics -fno-stack-protector -w)
else()
  target_compile_options(ac_dxvk9 PRIVATE -O2 -w)
endif()
set_property(TARGET ac_dxvk9 PROPERTY POSITION_INDEPENDENT_CODE ON)
