# SPDX-License-Identifier: GPL-3.0-only
# Opt-in Linux packaging. Only final links use this sysroot. The existing native
# build and the source-built Dawn and dav1d packages can be reused.
set(EOP_PORTABLE_SYSROOT "" CACHE PATH "Ubuntu 22.04 x86-64 library sysroot for a glibc 2.35 package")
set(EOP_PORTABLE_NOTICE "" CACHE FILEPATH "Notice for the static compiler runtimes used by the portable build")
if(NOT EOP_PORTABLE_SYSROOT)
  return()
endif()
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  message(FATAL_ERROR "The portable link supports Linux x86-64.")
endif()
foreach(lib IN ITEMS lib/x86_64-linux-gnu/libc.so.6 lib/x86_64-linux-gnu/libz.so.1
    usr/lib/x86_64-linux-gnu/libc.so usr/lib/x86_64-linux-gnu/libm.so
    usr/lib/x86_64-linux-gnu/libpng16.so.16 usr/lib/x86_64-linux-gnu/libfreetype.so.6)
  if(NOT EXISTS "${EOP_PORTABLE_SYSROOT}/${lib}")
    message(FATAL_ERROR "Incomplete portable sysroot, missing ${lib}. See docs/portable.md.")
  endif()
endforeach()
find_program(EOP_PORTABLE_CC NAMES gcc-15 gcc REQUIRED)
find_program(EOP_PORTABLE_CXX NAMES g++-15 g++ REQUIRED)
find_program(EOP_OBJDUMP NAMES objdump REQUIRED)
set(_portable "${CMAKE_CURRENT_LIST_DIR}/../tools/portable")
if(NOT EOP_PORTABLE_NOTICE)
  set(EOP_PORTABLE_NOTICE "${CMAKE_CURRENT_BINARY_DIR}/PORTABLE_TOOLCHAIN_NOTICES.txt")
  execute_process(COMMAND "${Python3_EXECUTABLE}" -IB "${_portable}/runtime_notice.py"
    "${EOP_PORTABLE_CXX}" "${EOP_PORTABLE_NOTICE}" COMMAND_ERROR_IS_FATAL ANY)
endif()
if(NOT EXISTS "${EOP_PORTABLE_NOTICE}")
  message(FATAL_ERROR "Provide the notice for the selected C++ and GCC runtime archives in EOP_PORTABLE_NOTICE.")
endif()
install(FILES "${EOP_PORTABLE_NOTICE}" DESTINATION "${EOP_INSTALL_DATADIR}"
        RENAME PORTABLE_TOOLCHAIN_NOTICES.txt COMPONENT Runtime)

add_library(eop_glibc_compat OBJECT "${_portable}/glibc_compat.c")
set_target_properties(eop_glibc_compat PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
                      C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
foreach(target IN LISTS _eop_targets)
  if(NOT target STREQUAL "eop_replay" AND NOT target MATCHES "^eop_.*_host$")
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:eop_glibc_compat>)
  endif()
  foreach(lang IN ITEMS C CXX)
    if(lang STREQUAL "C")
      set(compiler "${EOP_PORTABLE_CC}")
    else()
      set(compiler "${EOP_PORTABLE_CXX}")
    endif()
    set_property(TARGET ${target} PROPERTY ${lang}_LINKER_LAUNCHER
      "${Python3_EXECUTABLE};-IB;${_portable}/link.py;${EOP_PORTABLE_SYSROOT};${compiler};${lang}")
  endforeach()
  set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${_portable}/link.py")
endforeach()
