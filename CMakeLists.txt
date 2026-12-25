cmake_minimum_required(VERSION 3.21)

# vcpkg's FindFFMPEG calls cmake_parse_arguments() with an empty NAMES value.
# With CMake 3.31+ that emits an author warning unless CMP0174 is set, and
# VS Code's CMake Tools surfaces it as a configure error.
if(POLICY CMP0174)
  cmake_policy(SET CMP0174 NEW)
endif()
# Same idea for the other "empty value" warning CMake 3.31 added.
if(POLICY CMP0175)
  cmake_policy(SET CMP0175 NEW)
endif()

project(MutScrShare VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The vcpkg applocal step copies third-party DLLs but not the MSVC C++ runtime.
# Keep the x64 redistributable DLLs next to our binaries too, otherwise a clean
# Windows install with an older VC++ runtime crashes on the first std::mutex use.
set(_MSVC_CRT_REDIST_DIR "")
if(MSVC)
  get_filename_component(_msvc_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(_msvc_toolset_dir "${_msvc_bin_dir}/../../.." ABSOLUTE)
  get_filename_component(_vc_root "${_msvc_toolset_dir}/../../.." ABSOLUTE)
  file(GLOB _msvc_crt_candidates "${_vc_root}/Redist/MSVC/*/x64/Microsoft.VC*.CRT")
  if(_msvc_crt_candidates)
    list(SORT _msvc_crt_candidates)
    list(GET _msvc_crt_candidates -1 _MSVC_CRT_REDIST_DIR)
    foreach(_crt_dll msvcp140.dll vcruntime140.dll vcruntime140_1.dll)
      if(NOT EXISTS "${_MSVC_CRT_REDIST_DIR}/${_crt_dll}")
        message(FATAL_ERROR "Missing MSVC runtime DLL: ${_MSVC_CRT_REDIST_DIR}/${_crt_dll}")
      endif()
    endforeach()
  else()
    message(WARNING "MSVC redistributable directory not found; binaries rely on the system VC++ runtime")
  endif()
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

if(MSVC)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  add_compile_options(/MP /EHsc /W3 /wd4996)
endif()

find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets Network)
find_package(FFMPEG REQUIRED)

set(APP_SOURCES
    src/main.cpp
    src/common/ThreadQueue.h
    src/common/ffheaders.h
    src/protocol/Packet.h
    src/protocol/Packet.cpp
    src/fec/Gf256.h
    src/fec/ReedSolomon.h
    src/fec/ReedSolomon.cpp
    src/capture/DxgiScreenCapture.h
    src/capture/DxgiScreenCapture.cpp
    src/codec/VideoEncoder.h
    src/codec/VideoEncoder.cpp
    src/codec/VideoEncoderGpu.cpp
    src/codec/CodecMap.h
    src/codec/VideoDecoder.h
    src/codec/VideoDecoder.cpp
    src/net/MulticastSender.h
    src/net/MulticastSender.cpp
    src/net/MulticastReceiver.h
    src/net/MulticastReceiver.cpp
    src/net/ControlChannel.h
    src/net/ControlChannel.cpp
    src/core/ScreenServer.h
    src/core/ScreenServer.cpp
    src/core/ScreenClient.h
    src/core/ScreenClient.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/VideoViewWindow.h
    src/ui/VideoViewWindow.cpp
)

add_executable(MutScrShare WIN32 ${APP_SOURCES})
# Application icon + Windows version resource: res/app.rc.in is generated with
# the project version, res/app.qrc embeds the icon for the Qt window icon.
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/res/app.rc.in
    ${CMAKE_CURRENT_BINARY_DIR}/app.rc
    @ONLY
)
target_sources(MutScrShare PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/app.rc
    ${CMAKE_CURRENT_SOURCE_DIR}/res/app.qrc
)
# The generated .rc references "app.ico" relative to the res/ directory.
target_include_directories(MutScrShare PRIVATE res)
# Single source of truth for the version shown in the UI / startup log.
target_compile_definitions(MutScrShare PRIVATE APP_VERSION="${PROJECT_VERSION}")
set_target_properties(MutScrShare PROPERTIES
    AUTOMOC ON
    AUTOUIC ON
    AUTORCC ON
    WIN32_EXECUTABLE TRUE
)

target_include_directories(MutScrShare PRIVATE src)
target_include_directories(MutScrShare PRIVATE ${FFMPEG_INCLUDE_DIRS})

target_link_libraries(MutScrShare PRIVATE
    Qt6::Widgets
    Qt6::Network
    ${FFMPEG_LIBRARIES}
    d3d11
    dxgi
)

if(MSVC)
  target_link_options(MutScrShare PRIVATE /INCREMENTAL:NO)
endif()

# Deploy runtime DLLs + Qt platform plugin next to the binary so it runs
# without any environment setup (fixes "no Qt platform plugin" on startup).
if(WIN32)
  if(NOT VCPKG_TARGET_TRIPLET)
    set(VCPKG_TARGET_TRIPLET "x64-windows")
  endif()
  add_custom_command(TARGET MutScrShare POST_BUILD
    COMMAND ${CMAKE_COMMAND}
      -DCONFIG=$<CONFIG>
      -DEXE_DIR=$<TARGET_FILE_DIR:MutScrShare>
      -DVCPKG_INSTALLED=${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/deploy_qt.cmake
    COMMENT "Deploying Qt/FFmpeg runtime DLLs"
  )
endif()

# ---- self test for the Reed-Solomon FEC (std only) ----
option(BUILD_FEC_SELFTEST "Build FEC self test" OFF)
if(BUILD_FEC_SELFTEST)
  add_executable(fec_selftest
      tests/fec_selftest.cpp
      src/fec/Gf256.h
      src/fec/ReedSolomon.h
      src/fec/ReedSolomon.cpp
  )
  target_include_directories(fec_selftest PRIVATE src)
  if(MSVC)
    add_compile_definitions(fec_selftest _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()
endif()

# ---- end-to-end pipeline self test (capture/encode/decode/multicast) ----
option(BUILD_PIPELINE_SELFTEST "Build pipeline self test" OFF)
if(BUILD_PIPELINE_SELFTEST)
  add_executable(pipeline_selftest
      tests/pipeline_selftest.cpp
      src/capture/DxgiScreenCapture.h
      src/capture/DxgiScreenCapture.cpp
      src/codec/VideoEncoder.h
      src/codec/VideoEncoder.cpp
      src/codec/VideoEncoderGpu.cpp
      src/codec/CodecMap.h
      src/codec/VideoDecoder.h
      src/codec/VideoDecoder.cpp
      src/codec/AnnexB.h
      src/codec/CodecMap.h
      src/common/ffheaders.h
      src/common/ThreadQueue.h
      src/fec/Gf256.h
      src/fec/ReedSolomon.h
      src/fec/ReedSolomon.cpp
      src/net/MulticastSender.h
      src/net/MulticastSender.cpp
      src/net/MulticastReceiver.h
      src/net/MulticastReceiver.cpp
      src/net/ControlChannel.h
      src/net/ControlChannel.cpp
      src/protocol/Packet.h
      src/protocol/Packet.cpp
  )
  target_include_directories(pipeline_selftest PRIVATE src)
  target_include_directories(pipeline_selftest PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_link_libraries(pipeline_selftest PRIVATE
      Qt6::Core Qt6::Network Qt6::Gui
      ${FFMPEG_LIBRARIES}
      d3d11
      dxgi
  )
endif()

# ---- headless server+client stress test (reproduces runtime issues) ----
option(BUILD_HEADLESS_AUTOTEST "Build headless auto test" OFF)
option(BUILD_HEADLESS_ASAN "Enable AddressSanitizer on headless auto test" OFF)
if(BUILD_HEADLESS_AUTOTEST)
  add_executable(headless_autotest
      tests/headless_autotest.cpp
      src/capture/DxgiScreenCapture.h
      src/capture/DxgiScreenCapture.cpp
      src/codec/VideoEncoder.h
      src/codec/VideoEncoder.cpp
      src/codec/VideoEncoderGpu.cpp
      src/codec/CodecMap.h
      src/codec/VideoDecoder.h
      src/codec/VideoDecoder.cpp
      src/codec/AnnexB.h
      src/codec/CodecMap.h
      src/common/ffheaders.h
      src/common/ThreadQueue.h
      src/core/FrameTypes.h
      src/core/ScreenServer.h
      src/core/ScreenServer.cpp
      src/core/ScreenClient.h
      src/core/ScreenClient.cpp
      src/fec/Gf256.h
      src/fec/ReedSolomon.h
      src/fec/ReedSolomon.cpp
      src/net/MulticastSender.h
      src/net/MulticastSender.cpp
      src/net/MulticastReceiver.h
      src/net/MulticastReceiver.cpp
      src/net/ControlChannel.h
      src/net/ControlChannel.cpp
      src/protocol/Packet.h
      src/protocol/Packet.cpp
  )
  target_include_directories(headless_autotest PRIVATE src)
  target_include_directories(headless_autotest PRIVATE ${FFMPEG_INCLUDE_DIRS})
  set_target_properties(headless_autotest PROPERTIES AUTOMOC ON)
  target_link_libraries(headless_autotest PRIVATE
      Qt6::Core Qt6::Network Qt6::Gui
      ${FFMPEG_LIBRARIES}
      d3d11
      dxgi
  )
  if(MSVC)
    target_link_options(headless_autotest PRIVATE /MAP /DYNAMICBASE:NO)
  endif()
  if(BUILD_HEADLESS_ASAN)
    # AddressSanitizer only for the Debug config (RelWithDebInfo needs the
    # release runtime for meaningful performance numbers).
    target_compile_options(headless_autotest PRIVATE $<$<CONFIG:Debug>:/fsanitize=address>)
    target_link_options(headless_autotest PRIVATE $<$<CONFIG:Debug>:/INCREMENTAL:NO>)
  endif()
endif()

# ---- deterministic reassembly + FEC + decode test (no network) ----
option(BUILD_REASSEMBLY_TEST "Build reassembly test" OFF)
if(BUILD_REASSEMBLY_TEST)
  add_executable(reassembly_test
      tests/reassembly_test.cpp
      src/codec/VideoEncoder.h
      src/codec/VideoEncoder.cpp
      src/codec/VideoEncoderGpu.cpp
      src/codec/CodecMap.h
      src/codec/VideoDecoder.h
      src/codec/VideoDecoder.cpp
      src/codec/AnnexB.h
      src/codec/CodecMap.h
      src/common/ffheaders.h
      src/common/ThreadQueue.h
      src/fec/Gf256.h
      src/fec/ReedSolomon.h
      src/fec/ReedSolomon.cpp
      src/net/MulticastSender.h
      src/net/MulticastSender.cpp
      src/net/MulticastReceiver.h
      src/net/MulticastReceiver.cpp
      src/net/ControlChannel.h
      src/net/ControlChannel.cpp
      src/protocol/Packet.h
      src/protocol/Packet.cpp
  )
  target_include_directories(reassembly_test PRIVATE src)
  target_include_directories(reassembly_test PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_link_libraries(reassembly_test PRIVATE
      Qt6::Core Qt6::Network Qt6::Gui
      ${FFMPEG_LIBRARIES}
      d3d11
      dxgi
  )
endif()

# ---- capture timing probe ----
option(BUILD_CAPTURE_TIMING "Build capture timing probe" OFF)
if(BUILD_CAPTURE_TIMING)
  add_executable(capture_timing
      tests/capture_timing.cpp
      src/capture/DxgiScreenCapture.h
      src/capture/DxgiScreenCapture.cpp
  )
  target_include_directories(capture_timing PRIVATE src)
  target_link_libraries(capture_timing PRIVATE Qt6::Core Qt6::Gui d3d11 dxgi)

  add_executable(cursor_test
      tests/cursor_test.cpp
      src/capture/DxgiScreenCapture.h
      src/capture/DxgiScreenCapture.cpp
  )
  target_include_directories(cursor_test PRIVATE src)
  target_link_libraries(cursor_test PRIVATE Qt6::Core Qt6::Gui d3d11 dxgi)
endif()

# ---- deterministic protocol / core regression tests (no capture/network ports) ----
option(BUILD_REGRESSION_TESTS "Build deterministic protocol and core regression tests" OFF)
if(BUILD_REGRESSION_TESTS)
  add_executable(regression_tests
      tests/regression_tests.cpp
      src/codec/AnnexB.h
      src/codec/CodecMap.h
      src/codec/VideoDecoder.h
      src/codec/VideoDecoder.cpp
      src/common/ffheaders.h
      src/common/ThreadQueue.h
      src/core/ScreenClient.h
      src/core/ScreenClient.cpp
      src/fec/Gf256.h
      src/fec/ReedSolomon.h
      src/fec/ReedSolomon.cpp
      src/net/ControlChannel.h
      src/net/ControlChannel.cpp
      src/net/MulticastReceiver.h
      src/net/MulticastReceiver.cpp
      src/net/MulticastSender.h
      src/net/MulticastSender.cpp
      src/protocol/Packet.h
      src/protocol/Packet.cpp
  )
  target_include_directories(regression_tests PRIVATE src ${FFMPEG_INCLUDE_DIRS})
  set_target_properties(regression_tests PROPERTIES AUTOMOC ON)
  target_link_libraries(regression_tests PRIVATE
      Qt6::Core Qt6::Network Qt6::Gui
      ${FFMPEG_LIBRARIES}
      d3d11
      dxgi
  )
endif()


# ---- TEMP gpu probe ----
option(BUILD_GPU_PROBE "Build GPU zero-copy probe" OFF)
if(BUILD_GPU_PROBE)
  add_executable(gpu_probe tests/gpu_probe.cpp)
  target_include_directories(gpu_probe PRIVATE src)
  target_include_directories(gpu_probe PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_link_libraries(gpu_probe PRIVATE ${FFMPEG_LIBRARIES} d3d11 dxgi)
endif()

# Bundle the matching x64 MSVC runtime next to every executable we build.
# A single custom target avoids parallel build targets racing to write the
# same DLL into the same output directory.
if(MSVC AND _MSVC_CRT_REDIST_DIR)
  add_custom_target(bundle_msvc_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MutScrShare>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_MSVC_CRT_REDIST_DIR}/msvcp140.dll"
      "$<TARGET_FILE_DIR:MutScrShare>/msvcp140.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_MSVC_CRT_REDIST_DIR}/vcruntime140.dll"
      "$<TARGET_FILE_DIR:MutScrShare>/vcruntime140.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_MSVC_CRT_REDIST_DIR}/vcruntime140_1.dll"
      "$<TARGET_FILE_DIR:MutScrShare>/vcruntime140_1.dll"
    COMMENT "Bundling x64 MSVC runtime"
    VERBATIM
  )
  foreach(_runtime_target
      MutScrShare fec_selftest pipeline_selftest headless_autotest
      reassembly_test capture_timing cursor_test regression_tests gpu_probe)
    if(TARGET ${_runtime_target})
      add_dependencies(${_runtime_target} bundle_msvc_runtime)
    endif()
  endforeach()
endif()
