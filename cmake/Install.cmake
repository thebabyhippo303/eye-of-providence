# SPDX-License-Identifier: GPL-3.0-only
# The installable package: what `cmake --install` gives a stranger's host, and what the ready-to-run Linux artifact is
# (tools/package-linux.sh). Included by the root CMakeLists.txt after every target it installs is defined.
#
#   PREFIX/lib/libsagas_live_graphics.so     the renderer: its own dependencies are linked in, and it exports only the
#                                            public API (renderer_exports.map)
#   PREFIX/include/providence/*.h            the public headers, and no others
#   PREFIX/lib/cmake/EyeOfProvidence/        find_package(EyeOfProvidence) -> EyeOfProvidence::Renderer
#   PREFIX/bin/eop_scene, bin/eop_replay     the examples, which find the library beside themselves
#   PREFIX/share/eye-of-providence/          the original scene (eye.ngsf), the examples' sources to build against the
#                                            package (examples/outside), the licences
#
# Every path inside the tree is relative to PREFIX: it can be installed anywhere, moved, or unpacked from the artifact.
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(EOP_PACKAGE_VERSION "${PROJECT_VERSION}")
if(NOT EOP_PACKAGE_VERSION)
  set(EOP_PACKAGE_VERSION 0.1.2)   # (until the root project() names a version)
endif()
set(EOP_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/EyeOfProvidence")
set(EOP_INSTALL_DATADIR "${CMAKE_INSTALL_DATADIR}/eye-of-providence")

# The library. No RUNPATH of the build tree goes with it ($ORIGIN only: a library put beside it is found there).
set_target_properties(sagas_live_graphics PROPERTIES BUILD_RPATH_USE_ORIGIN TRUE INSTALL_RPATH "$ORIGIN" SKIP_BUILD_RPATH OFF BUILD_WITH_INSTALL_RPATH OFF)
install(TARGETS sagas_live_graphics
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT Runtime
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime   # (Windows: the DLL)
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT Development)

# The public headers: include/providence only (the outside-host gate refuses a package with any other header). The
# session interface (session.h, gx_session.h, gx_api.h) declares calls the library already exported.
install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/providence" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT Development
  FILES_MATCHING PATTERN "*.h")

set(_eop_examples eop_scene eop_replay eop_scene_psp eop_scene_gba eop_scene_gc eop_cache
    eop_gx_session_host eop_gx_fifo_host eop_gba_producer_host eop_psp_producer_host eop_ps2_producer_host)
# The examples, run from the installed tree: each finds the library at ../lib from itself.
foreach(example IN LISTS _eop_examples)
  if(TARGET ${example})
    # A relative build path keeps the reserved ELF string length and
    # build ID independent of the checkout directory after installation.
    set_target_properties(${example} PROPERTIES BUILD_RPATH_USE_ORIGIN TRUE INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    install(TARGETS ${example} RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime)
  endif()
endforeach()
install(FILES "${PROJECT_SOURCE_DIR}/examples/observatory.ngxf" "${PROJECT_SOURCE_DIR}/examples/eye.nagb" "${PROJECT_SOURCE_DIR}/examples/prism.ngef" "${PROJECT_SOURCE_DIR}/examples/eye.ngsf" DESTINATION "${EOP_INSTALL_DATADIR}" COMPONENT Runtime OPTIONAL)
# the examples' sources, with a project of their own that knows the renderer only through find_package
install(FILES "${PROJECT_SOURCE_DIR}/examples/outside/CMakeLists.txt" DESTINATION "${EOP_INSTALL_DATADIR}/examples" COMPONENT Development)
if(TARGET eop_gx_fifo_host)
  install(FILES "${PROJECT_SOURCE_DIR}/examples/gx_fifo_host.c" DESTINATION "${EOP_INSTALL_DATADIR}/examples" COMPONENT Development)
endif()
foreach(source IN ITEMS replay.c scene.cpp scene_psp.cpp scene_gba.cpp scene_gc.cpp cache.cpp session.c gx_session_host.c gba_producer_host.c psp_producer_host.c ps2_producer_host.c)
  install(FILES "${PROJECT_SOURCE_DIR}/examples/${source}" DESTINATION "${EOP_INSTALL_DATADIR}/examples" COMPONENT Development OPTIONAL)
endforeach()
install(FILES "${PROJECT_SOURCE_DIR}/HOSTS.md" DESTINATION "${EOP_INSTALL_DATADIR}" COMPONENT Development)
# Keep license texts and notices unchanged. The standalone binary does not
# include the whole source tree, so display source-only links as source paths.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/LICENSING.md")
file(READ "${PROJECT_SOURCE_DIR}/LICENSING.md" _eop_licensing)
string(REGEX REPLACE "\\[([^]]+)\\]\\(((renderer|patches)/[^)]+|DEPENDENCIES\\.md|PROVENANCE\\.md)\\)"
       "\\1 (`\\2`)" _eop_licensing "${_eop_licensing}")
string(REPLACE "# Licensing\n" "# Licensing\n\nSource paths below refer to the matching source archive.\n"
       _eop_licensing "${_eop_licensing}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/installed-LICENSING.md" "${_eop_licensing}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/installed-LICENSING.md"
  DESTINATION "${EOP_INSTALL_DATADIR}" RENAME LICENSING.md COMPONENT Runtime)
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt"
  DESTINATION "${EOP_INSTALL_DATADIR}" COMPONENT Runtime)

# find_package(EyeOfProvidence): the imported target, found relative to the config file itself
get_target_property(_eop_output sagas_live_graphics OUTPUT_NAME)
if(NOT _eop_output)
  set(_eop_output sagas_live_graphics)
endif()
set(EOP_LIBRARY_FILE "${CMAKE_INSTALL_LIBDIR}/${CMAKE_SHARED_LIBRARY_PREFIX}${_eop_output}${CMAKE_SHARED_LIBRARY_SUFFIX}")
set(EOP_INCLUDE_DIR "${CMAKE_INSTALL_INCLUDEDIR}")
configure_package_config_file("${CMAKE_CURRENT_LIST_DIR}/EyeOfProvidenceConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/EyeOfProvidenceConfig.cmake"
  INSTALL_DESTINATION "${EOP_INSTALL_CMAKEDIR}"
  PATH_VARS EOP_LIBRARY_FILE EOP_INCLUDE_DIR)
# 0.x: a minor version may change the API (SameMinorVersion); from 1.0 on, SameMajorVersion
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/EyeOfProvidenceConfigVersion.cmake"
  VERSION "${EOP_PACKAGE_VERSION}" COMPATIBILITY SameMinorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/EyeOfProvidenceConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/EyeOfProvidenceConfigVersion.cmake"
  DESTINATION "${EOP_INSTALL_CMAKEDIR}" COMPONENT Development)

# what tools/package-linux.sh builds: the version, and which of the package's targets this tree has (written here, so
# the script asks no generator for its targets)
set(_eop_targets sagas_live_graphics)
foreach(example IN LISTS _eop_examples)
  if(TARGET ${example})
    list(APPEND _eop_targets ${example})
  endif()
endforeach()
list(JOIN _eop_targets " " _eop_target_names)
file(WRITE "${CMAKE_BINARY_DIR}/eop-package.txt" "version=${EOP_PACKAGE_VERSION}\ntargets=${_eop_target_names}\n")
