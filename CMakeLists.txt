cmake_minimum_required(VERSION 3.21)
project(AC4VR VERSION 0.2.0 LANGUAGES C CXX)
# AC4VR - Assassin's Creed IV Black Flag VR (forked from ACBVR 2026-11-20, AC4_PLAN.md). x86: -G "Visual Studio 17 2022" -A Win32
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
 message(FATAL_ERROR "AC4VR requires MSVC Win32: -G \"Visual Studio 17 2022\" -A Win32")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)
add_subdirectory(third_party)
file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS src/core/*.cpp)
file(GLOB GAME_SOURCES CONFIGURE_DEPENDS src/game/ac4/*.cpp)
add_library(ac4vr SHARED ${CORE_SOURCES} ${GAME_SOURCES} src/hash.cpp src/game/adapter_registry.cpp)
string(TIMESTAMP AC4_BUILD_TIME "%Y%m%d-%H%M")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
file(WRITE "${CMAKE_BINARY_DIR}/generated/bvr_version.h"
 "#pragma once
#define BVR_VERSION \"${PROJECT_VERSION}\"
#define BVR_BUILD_ID \"AC4VR-${PROJECT_VERSION}-${AC4_BUILD_TIME}\"
")
target_include_directories(ac4vr PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(ac4vr PRIVATE minhook imgui openxr_loader d3d11 d3d12 dxgi d3dcompiler dbghelp windowscodecs ole32 bcrypt psapi dxguid)
target_compile_definitions(ac4vr PRIVATE BVR_WITH_OPENXR)
target_compile_options(ac4vr PRIVATE $<$<CONFIG:Release>:/Zi> /utf-8)
target_link_options(ac4vr PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:NOICF>)
# Loader: VERSION.dll in the game folder (AC4BFSP.exe imports it); loads ac4vr.dll for VR launches only.
add_library(version_proxy SHARED src/version_proxy.cpp src/version_proxy.def)
set_target_properties(version_proxy PROPERTIES OUTPUT_NAME version)
target_link_options(version_proxy PRIVATE /SAFESEH:NO)
# Synthetic controller input seam (xinput1_3.dll proxy, as ACB / Asylum).
add_library(xinput1_3 SHARED src/proxy.cpp src/proxy.def)
add_executable(aa_xr_config32 tools/xr_config32.cpp)
target_link_libraries(aa_xr_config32 PRIVATE openxr_loader)

# Panel preview (2026-11-26): the in-headset panel drawn without the game, one picture per section (tools/panel_preview).
add_executable(ac4_panel_preview tools/panel_preview/preview.cpp src/game/ac4/ac4_panel_ui.cpp)
target_include_directories(ac4_panel_preview PRIVATE src)
target_link_libraries(ac4_panel_preview PRIVATE imgui d3d11 dxgi d3dcompiler)
# Head-aim plugin (reloadable while the game runs; ac4_stereo.cpp "HEADCAM moved to a RELOADABLE plugin")
add_library(ac4vr_headaim SHARED src/headaim/headaim_plugin.cpp)
target_include_directories(ac4vr_headaim PRIVATE src)
target_compile_options(ac4vr_headaim PRIVATE /utf-8 $<$<CONFIG:Release>:/Zi>)
target_link_options(ac4vr_headaim PRIVATE $<$<CONFIG:Release>:/DEBUG>)
add_executable(ha_test src/headaim/ha_test.cpp)
target_include_directories(ha_test PRIVATE src)
