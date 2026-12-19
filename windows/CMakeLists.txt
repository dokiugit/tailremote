cmake_minimum_required(VERSION 3.24)
set(TAILREMOTE_VERSION "1.0.1" CACHE STRING "Release version (e.g. 1.0.2 or v1.0.2)")
string(REGEX REPLACE "^[vV]" "" _tv_ver "${TAILREMOTE_VERSION}")
if(_tv_ver MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)")
  set(TV_NUMERIC_VERSION "${CMAKE_MATCH_1}")
else()
  set(TV_NUMERIC_VERSION "1.0.1")
endif()
project(TailRemoteWindows VERSION ${TV_NUMERIC_VERSION} LANGUAGES C CXX RC)
function(tv_add_version_rc target desc internal orig)
  set(TV_FILE_DESCRIPTION "${desc}")
  set(TV_INTERNAL_NAME "${internal}")
  set(TV_ORIGINAL_FILENAME "${orig}")
  set(rc_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Version.rc.in" "${rc_file}" @ONLY)
  target_sources(${target} PRIVATE "${rc_file}")
endfunction()
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
  add_compile_options(
    $<$<CONFIG:Release>:/O1>
    $<$<AND:$<CONFIG:Release>,$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,yyjson>>>:/Ob1>
    $<$<CONFIG:Release>:/Gy>
    $<$<CONFIG:Release>:/Gw>
    $<$<AND:$<CONFIG:Release>,$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,TailRemote.Setup>>>:/GL>
    $<$<CONFIG:Release>:/Zc:inline>
    $<$<COMPILE_LANGUAGE:CXX>:/GR->
  )
  add_compile_definitions(
    $<$<COMPILE_LANGUAGE:CXX>:_USE_STD_VECTOR_ALGORITHMS=0>
    $<$<COMPILE_LANGUAGE:CXX>:_HAS_STATIC_RTTI=0>
  )
  add_link_options(
    $<$<CONFIG:Release>:/OPT:REF>
    $<$<CONFIG:Release>:/OPT:ICF>
    $<$<AND:$<CONFIG:Release>,$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,TailRemote.Setup>>>:/LTCG>
    $<$<CONFIG:Release>:/NOCOFFGRPINFO>
  )
  set(CMAKE_STATIC_LINKER_FLAGS_RELEASE "${CMAKE_STATIC_LINKER_FLAGS_RELEASE} /LTCG")
endif()

add_library(media STATIC host/WgcTrayBridge.cpp host/Desktop.cpp host/Encoder.cpp host/EncoderSelection.cpp)
target_include_directories(media PUBLIC host)
target_compile_definitions(media PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
if(MSVC)
  target_link_options(media PUBLIC $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
endif()
target_link_libraries(media PUBLIC $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> advapi32 d3d11 d3dcompiler dxgi shcore windowsapp mfplat mfuuid ole32 oleaut32)
add_executable(tailremote-probe host/probe.cpp)
target_link_libraries(tailremote-probe PRIVATE media)

set(HEADER_ROOT "" CACHE PATH "yyjson and qrcodegen headers")
set(OPUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc/.deps/opus-min" CACHE PATH "Minimal static libopus prefix")

add_library(yyjson STATIC "${HEADER_ROOT}/yyjson.c")
target_include_directories(yyjson PUBLIC "${HEADER_ROOT}")
target_compile_definitions(yyjson PRIVATE YYJSON_DISABLE_UTILS=1 YYJSON_DISABLE_FAST_FP_CONV=1 YYJSON_DISABLE_NON_STANDARD=1)
if(MSVC)
  target_compile_options(yyjson PRIVATE $<$<CONFIG:Release>:/Ob0>)
endif()

set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

find_path(OPUS_INCLUDE_DIR opus/tail_opus_celt.h PATHS "${OPUS_ROOT}/include" NO_DEFAULT_PATH REQUIRED)
find_library(OPUS_LIB opus PATHS "${OPUS_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)

add_library(rtc STATIC host/Input.cpp host/RtcMedia.cpp host/Session.cpp host/Loopback.cpp host/WsStream.cpp)
target_include_directories(rtc PUBLIC "${HEADER_ROOT}" "${OPUS_INCLUDE_DIR}")
target_compile_definitions(rtc PUBLIC _WIN32_WINNT=0x0A00)
target_compile_options(rtc PUBLIC /utf-8)
target_link_libraries(rtc PUBLIC media yyjson tailrtc "${OPUS_LIB}" ws2_32 iphlpapi
  ole32 oleaut32 crypt32 bcrypt advapi32 shell32 user32 gdi32 shlwapi uuid mf mfplat mfuuid d3dcompiler dwmapi winmm)

add_library(host STATIC host/DisplayModes.cpp host/Host.cpp host/HostRoutes.cpp host/HttpServer.cpp host/Tailnet.cpp host/SettingsStore.cpp host/HttpClient.cpp host/Preferences.cpp host/Peer.cpp host/Service.cpp host/Cli.cpp host/Transfer.cpp host/DirectNetwork.cpp host/I18n.cpp host/Updater.cpp host/VirtualDisplay.cpp)
target_link_libraries(host PUBLIC rtc winhttp wtsapi32 wintrust version setupapi newdev windowscodecs powrprof)

add_executable(TailRemote WIN32 host/Main.cpp Packaging/Icon.rc panel/Panel.cpp panel/PanelLayout.cpp panel/PanelDraw.cpp panel/PanelActions.cpp panel/PanelRender.cpp panel/PanelDialogs.cpp panel/PanelPopupMenu.cpp panel/PanelUia.cpp panel/app.manifest installer/Installer.cpp installer/InstallerCore.cpp installer/LzmaBcj.c "${HEADER_ROOT}/qrcodegen.c")
tv_add_version_rc(TailRemote "TailRemote" "TailRemote" "TailRemote.exe")
target_include_directories(TailRemote PRIVATE host panel installer "${HEADER_ROOT}")
target_link_libraries(TailRemote PRIVATE host comctl32 d2d1 dwrite uiautomationcore)

add_executable(tailremote-cli host/CliMain.c)
tv_add_version_rc(tailremote-cli "TailRemote CLI" "tailremote" "tailremote.com")
target_compile_definitions(tailremote-cli PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(tailremote-cli PRIVATE /GS- /utf-8)
target_link_options(tailremote-cli PRIVATE /NODEFAULTLIB /ENTRY:mainCRTStartup /SUBSYSTEM:CONSOLE)
target_link_libraries(tailremote-cli PRIVATE kernel32)
set_target_properties(tailremote-cli PROPERTIES OUTPUT_NAME "tailremote" SUFFIX ".com")

add_custom_target(sync_web ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:TailRemote>/Web"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/../web" "$<TARGET_FILE_DIR:TailRemote>/Web")

option(TAILREMOTE_E2E "Build interactive browser test fixture" OFF)
if(TAILREMOTE_E2E)
  add_executable(tailremote-fixture ../tests/e2e/windows-fixture.cpp)
  target_link_libraries(tailremote-fixture PRIVATE host)
endif()

add_executable(TailRemote.Setup WIN32 Packaging/Icon.rc installer/SetupBootstrap.c installer/LzmaBcj.c installer/app.manifest)
tv_add_version_rc(TailRemote.Setup "TailRemote Setup" "TailRemote.Setup" "TailRemote-Setup.exe")
target_compile_options(TailRemote.Setup PRIVATE /O1 /GS- /utf-8)
target_compile_definitions(TailRemote.Setup PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_options(TailRemote.Setup PRIVATE /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF)
target_link_libraries(TailRemote.Setup PRIVATE kernel32 user32)

if(TAILREMOTE_E2E)
  add_executable(tailremote-synthetic ../tests/e2e/windows-synthetic.cpp)
  target_link_libraries(tailremote-synthetic PRIVATE host)
  add_executable(tailremote-physical ../tests/e2e/windows-physical.cpp)
  target_link_libraries(tailremote-physical PRIVATE host)
endif()

option(TAILREMOTE_HTTP_TESTS "Build isolated raw TCP HTTP contract fixture" OFF)
if(TAILREMOTE_HTTP_TESTS)
  add_executable(tailremote-http-test ../tests/windows/http-test-host.cpp Packaging/Icon.rc)
  target_link_libraries(tailremote-http-test PRIVATE host)
endif()
