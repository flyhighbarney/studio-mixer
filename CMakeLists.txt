cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})
# The version is read from buildspec.json at configure time: configure again when it changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/buildspec.json")

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core Svg)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets Qt6::Svg)
  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/asio/asio-host.cpp
    src/asio/asio-host.hpp
    src/wasapi/channel-capture.cpp
    src/wasapi/channel-capture.hpp
    src/interface/audio-interface.cpp
    src/interface/audio-interface.hpp
    src/interface/audio-settings.cpp
    src/interface/audio-settings.hpp
    src/analysis/analyzer.cpp
    src/analysis/analyzer.hpp
    src/analysis/roles.cpp
    src/analysis/roles.hpp
    src/stems/stem-player.cpp
    src/stems/stem-player.hpp
    src/mixer-style.cpp
    src/mixer-style.hpp
    src/console/console-window.cpp
    src/console/console-window.hpp
    src/console/automation.cpp
    src/console/automation.hpp
    src/console/plan-limits.hpp
    src/console/console.cpp
    src/console/console.hpp
    src/console/device-view.cpp
    src/console/device-view.hpp
    src/console/effect-views.cpp
    src/console/auto-mix.cpp
    src/console/auto-mix.hpp
    src/console/label-logic.hpp
    src/console/role-icons.cpp
    src/console/role-icons.hpp
    src/console/effect-views.hpp
    src/console/hosted-device.hpp
    src/console/obs-filter-device.cpp
    src/console/obs-filter-device.hpp
    src/console/widgets.cpp
    src/console/widgets.hpp
    src/dsp/biquad.hpp
    src/dsp/compressor.cpp
    src/dsp/compressor.hpp
    src/dsp/delay.cpp
    src/dsp/delay.hpp
    src/dsp/device.cpp
    src/dsp/device.hpp
    src/dsp/eq8.cpp
    src/dsp/eq8.hpp
    src/dsp/limiter.cpp
    src/dsp/limiter.hpp
    src/dsp/reverb.cpp
    src/dsp/reverb.hpp
    src/dsp/utility.hpp
    src/dsp/air.hpp
    src/dsp/saturation.hpp
    src/dsp/dyneq.hpp
    src/dsp/deesser.hpp
    src/dsp/gate.hpp
    src/dsp/imager.hpp
    src/dsp/resonance.hpp
    src/dsp/tape.hpp
    src/dsp/denoise.hpp
    src/hub.cpp
    src/hub.hpp
    src/motion.cpp
    src/motion.hpp
    src/panel-docks.cpp
    src/presets/preset-menu.cpp
    src/presets/preset-menu.hpp
    src/presets/preset-store.cpp
    src/presets/preset-store.hpp
    src/presets/remote.cpp
    src/presets/remote.hpp
    src/third-party/obs-websocket-api.h
    src/panel-docks.hpp
    src/plugin-main.cpp
    src/protection.cpp
    src/protection.hpp
)

if(OS_WINDOWS)
  # VST 3 hosting for the mixing console (src/console/vst3-device.*): Steinberg's VST 3 SDK,
  # MIT-licensed since 3.8. Only the interfaces and the hosting helpers, fetched at configure
  # time into build_x64/vst3sdk (so includes read "pluginterfaces/..." and "public.sdk/...") and
  # built as a small static library. SOURCE_SUBDIR none: populate only, never add_subdirectory.
  include(FetchContent)
  set(_vst3_tag v3.8.1_build_84)
  set(_vst3_root "${CMAKE_BINARY_DIR}/vst3sdk")
  FetchContent_Declare(
    vst3_pluginterfaces
    URL https://github.com/steinbergmedia/vst3_pluginterfaces/archive/refs/tags/${_vst3_tag}.tar.gz
    URL_HASH SHA256=19e88e225b6ecb4a3c429d3ff2fd511be9c6c8b8b1c7e86b05949b45c0553e2d
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_DIR "${_vst3_root}/pluginterfaces"
    SOURCE_SUBDIR none
  )
  FetchContent_Declare(
    vst3_public_sdk
    URL https://github.com/steinbergmedia/vst3_public_sdk/archive/refs/tags/${_vst3_tag}.tar.gz
    URL_HASH SHA256=f683db0c831dd6603a1bb8c7747a6e1dd223ac3423e288b08c5706cf30b76ae8
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_DIR "${_vst3_root}/public.sdk"
    SOURCE_SUBDIR none
  )
  FetchContent_MakeAvailable(vst3_pluginterfaces vst3_public_sdk)

  set(_pi "${_vst3_root}/pluginterfaces")
  set(_ps "${_vst3_root}/public.sdk/source")
  add_library(studio-vst3-hosting STATIC)
  target_sources(
    studio-vst3-hosting
    PRIVATE
      ${_pi}/base/conststringtable.cpp
      ${_pi}/base/coreiids.cpp
      ${_pi}/base/funknown.cpp
      ${_pi}/base/ustring.cpp
      ${_ps}/common/commoniids.cpp
      ${_ps}/common/commonstringconvert.cpp
      ${_ps}/common/memorystream.cpp
      ${_ps}/common/threadchecker_win32.cpp
      ${_ps}/vst/hosting/connectionproxy.cpp
      ${_ps}/vst/hosting/hostclasses.cpp
      ${_ps}/vst/hosting/module.cpp
      ${_ps}/vst/hosting/module_win32.cpp
      ${_ps}/vst/hosting/parameterchanges.cpp
      ${_ps}/vst/hosting/pluginterfacesupport.cpp
      ${_ps}/vst/utility/stringconvert.cpp
      ${_ps}/vst/vstinitiids.cpp
  )
  target_include_directories(studio-vst3-hosting PUBLIC "${_vst3_root}")
  target_compile_definitions(studio-vst3-hosting PUBLIC $<IF:$<CONFIG:Debug>,DEVELOPMENT=1,RELEASE=1>)
  set_target_properties(studio-vst3-hosting PROPERTIES FOLDER "Dependencies")
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE studio-vst3-hosting)
  target_sources(
    ${CMAKE_PROJECT_NAME}
    PRIVATE src/console/vst3-device.cpp src/console/vst3-device.hpp src/console/vst3-editor.cpp src/console/vst3-editor.hpp
  )

  # ASIO audio interfaces (src/asio/): Steinberg's ASIO SDK 2.3.4, dual-licensed, used here under
  # GPLv3 (so the built plugin is GPLv3). Fetched at configure time into build_x64/asiosdk with its
  # SHA-256 checked; only the host helpers (driver list, IASIO calls) are built.
  FetchContent_Declare(
    asiosdk
    URL https://download.steinberg.net/sdk_downloads/ASIO-SDK_2.3.4_2025-10-15.zip
    URL_HASH SHA256=d5ebf0c20dd2c5f43771fd0c1418f4b361bf52434ee670097cfa6b3a335e2eca
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_DIR "${CMAKE_BINARY_DIR}/asiosdk"
    SOURCE_SUBDIR none
  )
  FetchContent_MakeAvailable(asiosdk)
  set(_asio "${CMAKE_BINARY_DIR}/asiosdk")
  add_library(studio-asio-sdk STATIC)
  target_sources(studio-asio-sdk PRIVATE ${_asio}/common/asio.cpp ${_asio}/host/asiodrivers.cpp ${_asio}/host/pc/asiolist.cpp)
  target_include_directories(studio-asio-sdk PUBLIC "${_asio}/common" "${_asio}/host" "${_asio}/host/pc")
  # Steinberg's code as it is: ANSI Windows calls (the template builds UNICODE), and its warnings
  # aren't ours to fix.
  target_compile_options(studio-asio-sdk PRIVATE /W0 /UUNICODE /U_UNICODE)
  set_target_properties(studio-asio-sdk PROPERTIES FOLDER "Dependencies" COMPILE_WARNING_AS_ERROR OFF)
  target_link_libraries(studio-asio-sdk PUBLIC ole32 advapi32)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE studio-asio-sdk)

  # Recording devices' channels in shared mode (src/wasapi/): WASAPI, and MMCSS for the "Pro Audio" thread.
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ole32 avrt)
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

# The Auto Mix tools (tools/automix) ship in the plug-in's data folder as automix/: the desk's Autopilot and
# Copilot buttons run them with Python (src/console/auto-mix.cpp). Tests and caches stay out.
install(
  DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tools/automix/"
  DESTINATION "${CMAKE_PROJECT_NAME}/data/automix"
  FILES_MATCHING
  PATTERN "*.py"
  PATTERN "*.json"
  PATTERN "test_*" EXCLUDE
  PATTERN "__pycache__" EXCLUDE
)
file(GLOB _automix_files "${CMAKE_CURRENT_SOURCE_DIR}/tools/automix/*.py" "${CMAKE_CURRENT_SOURCE_DIR}/tools/automix/*.json")
list(FILTER _automix_files EXCLUDE REGEX "/test_[^/]*$")
add_custom_command(
  TARGET ${CMAKE_PROJECT_NAME}
  POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>/${CMAKE_PROJECT_NAME}/automix"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${_automix_files}
          "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>/${CMAKE_PROJECT_NAME}/automix"
  COMMENT "Copy the Auto Mix tools to rundir"
  VERBATIM
)
