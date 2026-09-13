# Deploy the Qt platform plugin next to the executable (POST_BUILD).
#
# The runtime DLLs themselves are already copied automatically by vcpkg's
# applocal step (VCPKG_APPLOCAL_DEPS, ON by default for dynamic triplets): it
# walks the executable's PE import table and copies exactly the required DLLs
# from the triplet's bin directory. Qt plugins are loaded at runtime and are
# therefore not part of that import closure, so only the platform plugin needs
# to be copied here.
#
# Invoked at build time via:
#   cmake -DCONFIG=<config> -DEXE_DIR=<dir> -DVCPKG_INSTALLED=<dir> -P deploy_qt.cmake
#
# CONFIG: Debug | Release | RelWithDebInfo | MinSizeRel

if(NOT DEFINED CONFIG OR NOT DEFINED EXE_DIR OR NOT DEFINED VCPKG_INSTALLED)
    message(FATAL_ERROR "deploy_qt.cmake: CONFIG/EXE_DIR/VCPKG_INSTALLED are required")
endif()

if(CONFIG STREQUAL "Debug")
    set(PLUGIN_SRC "${VCPKG_INSTALLED}/debug/Qt6/plugins/platforms/qwindowsd.dll")
else()
    set(PLUGIN_SRC "${VCPKG_INSTALLED}/Qt6/plugins/platforms/qwindows.dll")
endif()

file(MAKE_DIRECTORY "${EXE_DIR}/platforms")
if(EXISTS "${PLUGIN_SRC}")
    file(COPY "${PLUGIN_SRC}" DESTINATION "${EXE_DIR}/platforms")
else()
    # Without it the GUI cannot start ("could not find or load the Qt platform
    # plugin"), so make the problem visible at build time.
    message(WARNING "deploy_qt.cmake: platform plugin not found: ${PLUGIN_SRC}")
endif()
