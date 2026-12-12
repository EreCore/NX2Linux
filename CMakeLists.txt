# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.25)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" NX2_VERSION)
string(STRIP "${NX2_VERSION}" NX2_VERSION)
project(NX2Linux VERSION ${NX2_VERSION} LANGUAGES C ASM)

# Build profile: dev (Development Bridge compiled in) or release (bridge sources
# are never added to the build; see tools/check-release.sh).
set(NX2_PROFILE "dev" CACHE STRING "dev or release")
set_property(CACHE NX2_PROFILE PROPERTY STRINGS dev release)
if(NOT NX2_PROFILE MATCHES "^(dev|release)$")
  message(FATAL_ERROR "NX2_PROFILE must be dev or release")
endif()

# Target platform: host (laptop-native unit tests), sim (aarch64-linux sandbox
# under qemu with Horizon rules), switch2 (the NRO).
set(NX2_TARGET "host" CACHE STRING "host, sim or switch2")

execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --short=8 HEAD
                OUTPUT_VARIABLE NX2_GIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT NX2_GIT)
  # a source tree without git history (source release archive)
  set(NX2_GIT "src")
else()
  execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" status --porcelain --untracked-files=no
                  OUTPUT_VARIABLE NX2_DIRTY OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NX2_DIRTY)
    set(NX2_GIT "${NX2_GIT}-dirty")
  endif()
endif()
set(NX2_BUILD_ID "${NX2_VERSION}+${NX2_GIT}-${NX2_PROFILE}")
message(STATUS "NX2Linux ${NX2_BUILD_ID} target=${NX2_TARGET}")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wformat=2 -fno-strict-aliasing)
add_compile_definitions(NX2_VERSION="${NX2_VERSION}" NX2_BUILD_ID="${NX2_BUILD_ID}")
if(NX2_PROFILE STREQUAL "dev")
  add_compile_definitions(NX2_DEV_BUILD=1)
endif()
if(NX2_TARGET STREQUAL "sim")
  add_compile_definitions(NX2_SIM=1)
  add_link_options(-static)
elseif(NX2_TARGET STREQUAL "switch2")
  add_compile_definitions(NX2_SWITCH2=1)
  # The linker includes DWARF in the GNU build ID embedded by elf2nro.
  # Normalize both paths so a fresh build directory yields the same NRO.
  add_compile_options("-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=."
                      "-fdebug-prefix-map=${CMAKE_BINARY_DIR}=./build")
endif()
if(NX2_PROFILE STREQUAL "dev")
  set(NX2_APP_TITLE "NX2Linux Dev")
  set(NX2_NRO_NAME "NX2Linux-dev")
else()
  set(NX2_APP_TITLE "NX2Linux")
  set(NX2_NRO_NAME "NX2Linux")
endif()

enable_testing()
add_subdirectory(diag)
add_subdirectory(host)
add_subdirectory(kernel)
# Development Bridge: only in development builds. The release build never
# adds bridge/ (tools/check-release.sh checks the binary).
if(NX2_PROFILE STREQUAL "dev" AND NOT NX2_TARGET STREQUAL "host")
  add_subdirectory(bridge)
endif()
add_subdirectory(rt)
add_subdirectory(term)
add_subdirectory(gfx)

if(NX2_TARGET STREQUAL "switch2")
  add_executable(nx2linux host/horizon/main.c host/horizon/terminal.c host/horizon/gfxmode.c)
  target_link_libraries(nx2linux nx2gfx nx2session nx2term nx2rt nx2kernel nx2host nx2diag)
  target_include_directories(nx2linux PRIVATE term)
  if(TARGET nx2bridge)
    target_link_libraries(nx2linux nx2bridge)
    target_compile_definitions(nx2linux PRIVATE NX2_WITH_BRIDGE=1)
  endif()
  set_target_properties(nx2linux PROPERTIES OUTPUT_NAME ${NX2_NRO_NAME})
  if(NX2_PROFILE STREQUAL "release")
    set(_normalize_newlib "${CMAKE_CURRENT_SOURCE_DIR}/tools/normalize-newlib-paths.py")
    set_property(TARGET nx2linux APPEND PROPERTY LINK_DEPENDS "${_normalize_newlib}")
    add_custom_command(TARGET nx2linux POST_BUILD
      COMMAND python3 "${_normalize_newlib}" "$<TARGET_FILE:nx2linux>"
      VERBATIM)
  endif()
  # Load-time checks the sandbox cannot see (relocations into read-only
  # segments killed 0.1.0/0.2.0 before main): a failing check fails the build.
  # On failure the NRO of an earlier build is removed too, so no stale file
  # can be copied to the card by mistake.
  add_custom_command(TARGET nx2linux POST_BUILD
    COMMAND sh -c "python3 '${CMAKE_SOURCE_DIR}/tools/check-elf.py' '$<TARGET_FILE:nx2linux>' && python3 '${CMAKE_SOURCE_DIR}/tools/check-svc.py' '$<TARGET_FILE:nx2linux>' || { rm -f '$<TARGET_FILE_DIR:nx2linux>/${NX2_NRO_NAME}.nro'; exit 1; }"
    VERBATIM)
  nx_generate_nacp(${NX2_NRO_NAME}.nacp NAME "${NX2_APP_TITLE}" AUTHOR "EreCore" VERSION "${NX2_VERSION}")
  nx_create_nro(nx2linux NACP ${NX2_NRO_NAME}.nacp ICON ${CMAKE_SOURCE_DIR}/assets/icon.jpg)

  # Bring-up ladder (development profile only): separately linked NROs that
  # add one layer each (host/horizon/probe.c); see docs/HARDWARE-TESTS.md.
  if(NX2_PROFILE STREQUAL "dev")
    set(_probe_libs_1 "")
    set(_probe_libs_2 nx2diag)
    set(_probe_libs_3 nx2host nx2diag)
    set(_probe_libs_4 nx2rt nx2host nx2diag)
    set(_probe_libs_5 nx2rt nx2kernel nx2host nx2diag)
    foreach(n 1 2 3 4 5)
      add_executable(nx2probe${n} host/horizon/probe.c)
      target_compile_definitions(nx2probe${n} PRIVATE PROBE_LEVEL=${n})
      target_include_directories(nx2probe${n} PRIVATE diag/include host/include rt kernel ${CMAKE_SOURCE_DIR}/build-lkl/install/include ${CMAKE_SOURCE_DIR}/toolchain/src/lkl/tools/lkl/include)
      if(_probe_libs_${n})
        target_link_libraries(nx2probe${n} ${_probe_libs_${n}})
      endif()
      set_target_properties(nx2probe${n} PROPERTIES OUTPUT_NAME NX2Linux-Stage${n})
      add_custom_command(TARGET nx2probe${n} POST_BUILD
        COMMAND sh -c "python3 '${CMAKE_SOURCE_DIR}/tools/check-elf.py' '$<TARGET_FILE:nx2probe${n}>' && python3 '${CMAKE_SOURCE_DIR}/tools/check-svc.py' '$<TARGET_FILE:nx2probe${n}>' || { rm -f '$<TARGET_FILE_DIR:nx2probe${n}>/NX2Linux-Stage${n}.nro'; exit 1; }"
        VERBATIM)
      nx_generate_nacp(NX2Linux-Stage${n}.nacp NAME "NX2Linux Stage ${n}" AUTHOR "EreCore" VERSION "${NX2_VERSION}")
      nx_create_nro(nx2probe${n} NACP NX2Linux-Stage${n}.nacp ICON ${CMAKE_SOURCE_DIR}/assets/icon.jpg)
    endforeach()
  endif()
endif()
