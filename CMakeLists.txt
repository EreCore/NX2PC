# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.25)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" NX2_VERSION)
string(STRIP "${NX2_VERSION}" NX2_VERSION)
project(NX2PC VERSION ${NX2_VERSION} LANGUAGES C ASM)

set(NX2_PROFILE "release" CACHE STRING "Release profile")
if(NOT NX2_PROFILE STREQUAL "release" OR NX2_LOCAL_TEST_APP)
  message(FATAL_ERROR "This source package supports release builds only")
endif()

# Target platform: host (laptop-native unit tests), sim (aarch64-linux sandbox
# under qemu with Horizon rules), switch2 (the NRO).
set(NX2_TARGET "host" CACHE STRING "host, sim or switch2")
option(NX2_LOCAL_TEST_APP "Include local-only NX2 Test GUI/CLI diagnostic app (not for public releases)" OFF)
set(NX2_OUNCEVK_DIR "" CACHE PATH "Optional Switch 2 OunceVK SDK directory (lib/libouncevk.a)")
if(NX2_TARGET STREQUAL "switch2" AND NOT NX2_OUNCEVK_DIR)
  if(EXISTS "$ENV{DEVKITPRO}/portlibs/switch2/lib/libouncevk.a")
    set(NX2_OUNCEVK_DIR "$ENV{DEVKITPRO}/portlibs/switch2" CACHE PATH "Auto-detected Switch 2 OunceVK SDK" FORCE)
  endif()
endif()

set(NX2_GIT "241f60da")
set(NX2_BUILD_ID "${NX2_VERSION}+${NX2_GIT}-${NX2_PROFILE}")
message(STATUS "NX2PC ${NX2_BUILD_ID} target=${NX2_TARGET}")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wformat=2 -fno-strict-aliasing)
add_compile_definitions(NX2_VERSION="${NX2_VERSION}" NX2_BUILD_ID="${NX2_BUILD_ID}")
if(NX2_LOCAL_TEST_APP)
  add_compile_definitions(NX2_LOCAL_TEST_APP=1)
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
set(NX2_APP_TITLE "NX2PC")
set(NX2_NRO_NAME "NX2PC")

enable_testing()
add_subdirectory(diag)
add_subdirectory(host)
if(NX2_TARGET MATCHES "^(sim|switch2)$" AND NOT EXISTS "${CMAKE_SOURCE_DIR}/build-lkl/install/lib/lkl.o")
  message(FATAL_ERROR "Run tools/build-lkl.sh before configuring this target")
endif()
add_subdirectory(kernel)
add_subdirectory(rt)
add_subdirectory(term)
add_subdirectory(gfx)

if(NX2_TARGET STREQUAL "switch2")
  add_executable(nx2linux host/horizon/main.c host/horizon/terminal.c host/horizon/gfxmode.c)
  target_link_libraries(nx2linux nx2gfx nx2session nx2term nx2rt nx2kernel nx2host nx2diag)
  target_include_directories(nx2linux PRIVATE term)
  # main.c: the system may end the process only after libounce's last cleanup
  target_link_options(nx2linux PRIVATE "-Wl,--wrap=__nx_win_exit" "-Wl,--wrap=appletMainLoop")
  # Only the main NRO contains the OunceVK wrappers. Probes that pull in
  # libounce's CPU window must not have unresolved __wrap_gsv* references.
  if(NX2_OUNCEVK_DIR AND EXISTS "${NX2_OUNCEVK_DIR}/lib/libouncevk-gl.a")
    foreach(call nvInitialize gsvOpenSync gsvRegisterFrame gsvOpenGpu gsvGpuOpenWorker gsvGpuRegisterClient gsvGpuCreateVm gsvRegisterVm)
      target_link_options(nx2linux PRIVATE "-Wl,--wrap=${call}")
    endforeach()
  endif()
  set_target_properties(nx2linux PROPERTIES OUTPUT_NAME ${NX2_NRO_NAME})
  # Load-time checks the sandbox cannot see (relocations into read-only
  # segments killed 0.1.0/0.2.0 before main): a failing check fails the build.
  # On failure the NRO of an earlier build is removed too, so no stale file
  # can be copied to the card by mistake.
  # Before that the build paths in the SDK's assertion strings go, in both
  # profiles, so the file that was tested is the file that is packed.
  add_custom_command(TARGET nx2linux POST_BUILD
    COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/normalize-sdk-paths.py" "$<TARGET_FILE:nx2linux>"
    COMMAND sh -c "python3 '${CMAKE_SOURCE_DIR}/tools/check-elf.py' '$<TARGET_FILE:nx2linux>' && python3 '${CMAKE_SOURCE_DIR}/tools/check-svc.py' '$<TARGET_FILE:nx2linux>' || { rm -f '$<TARGET_FILE_DIR:nx2linux>/${NX2_NRO_NAME}.nro'; exit 1; }"
    VERBATIM)
  nx_generate_nacp(${NX2_NRO_NAME}.nacp NAME "${NX2_APP_TITLE}" AUTHOR "EreCore (Dean Schroeder)" VERSION "${NX2_VERSION}")
  nx_create_nro(nx2linux NACP ${NX2_NRO_NAME}.nacp ICON ${CMAKE_SOURCE_DIR}/assets/icon.jpg)

endif()
