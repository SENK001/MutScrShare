# Deploy Qt/FFmpeg runtime DLLs and the platform plugin next to the executable.
# Invoked at build time (POST_BUILD) via:
#   cmake -DCONFIG=<config> -DEXE_DIR=<dir> -DVCPKG_INSTALLED=<dir> -P deploy_qt.cmake
#
# CONFIG: Debug | Release | RelWithDebInfo | MinSizeRel

if(NOT DEFINED CONFIG OR NOT DEFINED EXE_DIR OR NOT DEFINED VCPKG_INSTALLED)
    message(FATAL_ERROR "deploy_qt.cmake: CONFIG/EXE_DIR/VCPKG_INSTALLED are required")
endif()

set(IS_DEBUG FALSE)
if(CONFIG STREQUAL "Debug")
    set(IS_DEBUG TRUE)
endif()

if(IS_DEBUG)
    set(BIN_DIR "${VCPKG_INSTALLED}/debug/bin")
    set(PLUGIN "qwindowsd.dll")
else()
    set(BIN_DIR "${VCPKG_INSTALLED}/bin")
    set(PLUGIN "qwindows.dll")
endif()

# 1) copy every runtime DLL (Qt, FFmpeg, and their transitive deps)
file(GLOB DLLS "${BIN_DIR}/*.dll")
if(DLLS)
    file(COPY ${DLLS} DESTINATION "${EXE_DIR}")
endif()

# 2) platform plugin into <exe>/platforms/
set(PLUGIN_SRC "${VCPKG_INSTALLED}/Qt6/plugins/platforms/${PLUGIN}")
if(IS_DEBUG)
    set(PLUGIN_SRC "${VCPKG_INSTALLED}/debug/Qt6/plugins/platforms/${PLUGIN}")
endif()
file(MAKE_DIRECTORY "${EXE_DIR}/platforms")
if(EXISTS "${PLUGIN_SRC}")
    file(COPY "${PLUGIN_SRC}" DESTINATION "${EXE_DIR}/platforms")
endif()
