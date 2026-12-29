cmake_minimum_required(VERSION 3.20)
project(MacLockScreen LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options(/utf-8 /W3 /EHsc /MP /permissive- /Zc:__cplusplus)
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 WINVER=0x0A00)

# 成品直接输出到项目根目录（与 config.ini 同级，安装脚本也以此为根目录）
foreach(cfg RELEASE DEBUG RELWITHDEBINFO MINSIZEREL)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg} ${CMAKE_SOURCE_DIR})
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${cfg} ${CMAKE_SOURCE_DIR})
endforeach()

# ---------------------------------------------------------------- common
add_library(mls_common STATIC
  src/common/config.cpp
  src/common/i18n.cpp
  src/common/util.cpp
  src/common/wic_util.cpp
)
target_include_directories(mls_common PUBLIC src)
target_link_libraries(mls_common PUBLIC shlwapi ole32 windowscodecs user32 gdi32 advapi32 dwmapi)

# ---------------------------------------------------------------- lock screen host
add_executable(MacLockScreen WIN32
  src/host/main.cpp
  src/host/gfx.cpp
  src/host/host_window.cpp
  src/host/video_bg.cpp
  src/host/scene_bg.cpp
)
target_include_directories(MacLockScreen PRIVATE ${CMAKE_SOURCE_DIR}/third_party/webview2/include)
target_link_libraries(MacLockScreen PRIVATE mls_common d2d1 dwrite d3d11 dxgi dxguid imm32 wtsapi32 shell32 mfplat mfreadwrite mfuuid ws2_32
  ${CMAKE_SOURCE_DIR}/third_party/webview2/x64/WebView2LoaderStatic.lib)

# ---------------------------------------------------------------- credential provider (ported from Yingbai233/PhigrOSLock, MIT)
# Loaded by LogonUI inside the Winlogon desktop. It launches MacLockScreen.exe --cp and talks to it
# over the named pipe \\.\pipe\PhigrOSCP_UI. The DLL must live in <root>\cp_probe\ because the CP
# derives the install root from its own directory (DLL dir's parent).
add_library(MacLockScreenCP SHARED
  src/cp/PhigrOSCredentialProvider.cpp
  src/cp/MacLockScreenCP.def
)
target_include_directories(MacLockScreenCP PRIVATE src/cp)
target_link_libraries(MacLockScreenCP PRIVATE crypt32 secur32 userenv wtsapi32 advapi32 ole32 shlwapi)
set_target_properties(MacLockScreenCP PROPERTIES PREFIX "" OUTPUT_NAME "MacLockScreenCP"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/cp_probe"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/cp_probe"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/cp_probe"
  RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_SOURCE_DIR}/cp_probe"
  RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_SOURCE_DIR}/cp_probe")

# ---------------------------------------------------------------- guard service (ported from Yingbai233/PhigrOSLock, MIT)
# Started at boot as SYSTEM; re-launches itself on WinSta0\Winlogon and shows a black cover the instant
# the Winlogon desktop becomes the input desktop, i.e. before LogonUI (and our CP DLL) has loaded.
add_executable(MacLockScreenGuard WIN32
  src/guard/guard.cpp
)
target_link_libraries(MacLockScreenGuard PRIVATE wtsapi32 advapi32)

# ---------------------------------------------------------------- configuration app
add_executable(MacLockScreenSetting WIN32
  src/configui/main.cpp
  src/configui/lock_preview_engine.cpp
  src/configui/preview_host_window.cpp
  src/host/gfx.cpp
)
target_include_directories(MacLockScreenSetting PRIVATE ${CMAKE_SOURCE_DIR}/third_party/webview2/include)
target_link_libraries(MacLockScreenSetting PRIVATE mls_common d2d1 dwrite d3d11 dxgi dxguid comctl32 shell32 ole32 wtsapi32 windowsapp
  ${CMAKE_SOURCE_DIR}/third_party/webview2/x64/WebView2LoaderStatic.lib)

# ---------------------------------------------------------------- optional wallpaper engine capture helper
if(EXISTS ${CMAKE_SOURCE_DIR}/src/we/we.cpp)
  add_executable(MacLockScreenWe WIN32
    src/we/we.cpp
  )
  target_link_libraries(MacLockScreenWe PRIVATE mls_common windowsapp ole32)
endif()
