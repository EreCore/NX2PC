# LKL is built by tools/build-lkl.sh (aarch64 only), so the kernel part exists
# for the sim and switch2 targets.
if(NX2_TARGET STREQUAL "sim" OR NX2_TARGET STREQUAL "switch2")
  set(LKL_OUT ${CMAKE_SOURCE_DIR}/build-lkl/install)
  set(LKL_SRC ${CMAKE_SOURCE_DIR}/toolchain/src/lkl)
  if(NOT EXISTS ${LKL_OUT}/lib/lkl.o)
    message(FATAL_ERROR "LKL is missing: run tools/build-lkl.sh")
  endif()
  set(LKL_LIB ${LKL_SRC}/tools/lkl/lib)
  set(LKL_OBJ ${LKL_OUT}/lib/lkl.o)
  if(NX2_TARGET STREQUAL "switch2")
    # The kernel without its debug information (321 MB -> some MB) for the NRO,
    # and with its .rodata moved into the writable data segment: the kernel's
    # .rodata holds ~9800 pointers that the NRO's start code relocates before
    # main(), but the loader maps the NRO's read-only segment read-only, so
    # 0.1.0 and 0.2.0 faulted on the first of those writes (whole game ended,
    # no output). Same fix as Chromium NX's gx/build-nx.sh; named .data.* so
    # switch.ld's *(.data .data.*) places it, not ld's orphan heuristics. tools/check-elf.py
    # fails the build if any relocation still targets a read-only segment.
    set(LKL_OBJ ${CMAKE_CURRENT_BINARY_DIR}/lkl-nro.o)
    # Expose LKL's CPU lock/owner in Switch 2 builds for priority inheritance
    # and contention-aware chunk yielding (and dev watchdog sampling).
    set(_cpu_diag --redefine-sym=cpu=nx2_lkl_cpu --globalize-symbol=nx2_lkl_cpu)
    add_custom_command(OUTPUT ${LKL_OBJ}
      COMMAND ${CMAKE_OBJCOPY} --strip-debug ${_cpu_diag}
              --set-section-flags .rodata=alloc,load,contents,data
              --rename-section .rodata=.data.lkl_rodata
              ${LKL_OUT}/lib/lkl.o ${LKL_OBJ}
      DEPENDS ${LKL_OUT}/lib/lkl.o ${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt)
  endif()
  # NX2Linux's own guest files (rootfs-build/overlay + guest programs), written
  # into the root file system at boot when the disk's stamp differs (overlay.c)
  set(NX2_OVERLAY_BIN ${CMAKE_CURRENT_BINARY_DIR}/overlay.bin)
  file(GLOB_RECURSE _nx2_overlay_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/rootfs-build/overlay/*)
  file(GLOB _nx2_guest_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/gfx/guest/*)
  file(GLOB_RECURSE _nx2_ui_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tools/nx2ui/*)
  set(NX2_MESA_SOFTPIPE_DIR "" CACHE PATH "Optional NX2Linux Mesa softpipe install tree")
  set(_nx2_mesa_args)
  if(NX2_MESA_SOFTPIPE_DIR)
    list(APPEND _nx2_mesa_args --softpipe "${NX2_MESA_SOFTPIPE_DIR}")
    file(GLOB_RECURSE _nx2_mesa_files CONFIGURE_DEPENDS "${NX2_MESA_SOFTPIPE_DIR}/*")
  endif()
  set(_nx2_local_test_args)
  set(_nx2_local_test_files)
  if(NX2_LOCAL_TEST_APP)
    list(APPEND _nx2_local_test_args --local-test-app)
    file(GLOB_RECURSE _nx2_local_test_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tools/nx2test/*)
  endif()
  # Changing the renderer or local test app selection regenerates the blob cleanly.
  file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/overlay-mesa.txt CONTENT "${NX2_MESA_SOFTPIPE_DIR}\nlocal_test=${NX2_LOCAL_TEST_APP}\n")
  add_custom_command(OUTPUT ${NX2_OVERLAY_BIN}
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/make-overlay.py --out ${NX2_OVERLAY_BIN}
            --build-dir ${CMAKE_CURRENT_BINARY_DIR}/guest
            --cc ${CMAKE_SOURCE_DIR}/toolchain/host/usr/bin/aarch64-linux-gnu-gcc
            --sysroot ${CMAKE_SOURCE_DIR}/rootfs ${_nx2_mesa_args} ${_nx2_local_test_args} ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/make-overlay.py ${CMAKE_SOURCE_DIR}/VERSION
            ${_nx2_overlay_files} ${_nx2_guest_files} ${_nx2_ui_files} ${_nx2_local_test_files}
            ${CMAKE_SOURCE_DIR}/host/include/nx2hw.h
            ${CMAKE_SOURCE_DIR}/host/include/nx2hud.h
            ${CMAKE_SOURCE_DIR}/host/include/nx2gpu.h
            ${CMAKE_SOURCE_DIR}/diag/include/nx2prof.h
            ${CMAKE_CURRENT_BINARY_DIR}/overlay-mesa.txt ${_nx2_mesa_files}
    COMMENT "Gastdateien (Overlay) packen")
  configure_file(overlay_blob.S.in ${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S @ONLY)
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S PROPERTIES OBJECT_DEPENDS ${NX2_OVERLAY_BIN})
  add_library(nx2kernel STATIC lkl_host.c blk.c vblk.c grow.c mount.c overlay.c ${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S
    net/net.c net/nat.c ../rt/sync/sync.c ${LKL_OBJ}
    ${LKL_LIB}/virtio.c ${LKL_LIB}/iomem.c ${LKL_LIB}/fs.c
    ${LKL_LIB}/virtio_net.c ${LKL_LIB}/net.c)
  set_source_files_properties(${LKL_LIB}/virtio.c ${LKL_LIB}/iomem.c ${LKL_LIB}/fs.c
    ${LKL_LIB}/virtio_net.c ${LKL_LIB}/net.c net/nat.c
    PROPERTIES COMPILE_OPTIONS "-Wno-sign-compare;-Wno-missing-field-initializers;-Wno-unused-function")
  target_include_directories(nx2kernel PUBLIC . include net ${LKL_OUT}/include ${LKL_SRC}/tools/lkl/include)
  target_link_libraries(nx2kernel PUBLIC nx2host_api nx2diag)
  target_link_libraries(nx2kernel PUBLIC nx2host)
  if(NX2_TARGET STREQUAL "switch2")
    target_include_directories(nx2kernel BEFORE PUBLIC include-switch2)
  endif()
  if(NX2_TARGET STREQUAL "sim")
    add_executable(test_blk test_blk.c)
    target_link_libraries(test_blk nx2kernel)
    add_test(NAME blk_cache COMMAND test_blk cache)
    set_tests_properties(blk_cache PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=stress;NX2_BLK_CACHE_MB=1")
    add_test(NAME blk_uncached COMMAND test_blk uncached)
    set_tests_properties(blk_uncached PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=stress;NX2_BLK_CACHE_MB=0")
    add_test(NAME blk_reserve COMMAND test_blk reserve)
    set_tests_properties(blk_reserve PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=civ7;NX2SIM_SYSRES_START=2016")
    add_test(NAME blk_inject COMMAND test_blk inject)
    set_tests_properties(blk_inject PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=stress;NX2SIM_FAULTS=io:after=1")
    add_test(NAME blk_slow COMMAND test_blk slow)
    set_tests_properties(blk_slow PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=stress;NX2SIM_SD_LAT_US=10000;NX2SIM_SD_BW_MBPS=1")
    # the disk that grows (grow.c): <name> <segments of 64 MiB> <MiB written> <MiB largest> <before> <environment>
    add_executable(test_grow test_grow.c)
    target_link_libraries(test_grow nx2kernel)
    add_test(NAME grow_policy COMMAND test_grow policy)
    add_test(NAME grow_parts COMMAND test_grow parts ${CMAKE_CURRENT_BINARY_DIR}/scratch-parts)
    set_tests_properties(grow_parts PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=stress;NX2_BLK_CACHE_MB=1")
    function(nx2_grow_test name segments write largest before)
      add_test(NAME grow_${name} COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_grow.sh ${CMAKE_CURRENT_BINARY_DIR}/scratch-grow-${name}
               ${segments} ${write} ${largest} ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:test_grow>)
      set_tests_properties(grow_${name} PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77
                           ENVIRONMENT "NX2SIM_PROFILE=mkw;NX2_GROW_BEFORE=${before};${ARGN}")
    endfunction()
    nx2_grow_test(some 2 200 384 "" NX2SIM_SD_MB=8000)              # no more than is needed
    nx2_grow_test(limit 2 2000 1024 "echo 1 > switch/NX2PC/disk-limit.txt" NX2_BLK_OPEN=3)
    nx2_grow_test(off 2 2000 128 "echo off > switch/NX2PC/disk-limit.txt" NX2SIM_SD_MB=8000)
    nx2_grow_test(card 2 2000 512 "" "NX2SIM_SD_MB=2800;NX2SIM_SD_OTHER_MB=200")   # 2 GiB of it stay free
    nx2_grow_test(full_card 2 2000 128 "" "NX2SIM_SD_MB=2200;NX2SIM_SD_OTHER_MB=60")
    # segments of an older, larger disk: used again, though the card is full
    nx2_grow_test(leftover 2 2000 384 "for i in 2 3 4 5\; do yes | head -c 64M > switch/NX2PC/disk/root.00$i\; done" NX2SIM_SD_MB=2300)
    nx2_grow_test(restored 2 900 1024 "echo 1 > switch/NX2PC/disk-limit.txt" NX2_GROW_RESTORE=1)
    nx2_grow_test(broken 2 2000 128 "mkdir switch/NX2PC/disk/root.grow" NX2SIM_SD_MB=8000)   # no new segment can be made
    nx2_grow_test(wish 2 20 1024 "" "NX2SIM_SD_MB=8000;NX2_GROW_WISH=700")   # one file of 700 MiB is announced
    # ended with the new size only in the journal; the second with whole block groups, as every real disk has
    nx2_grow_test(crash 2 600 1024 "echo 1 > switch/NX2PC/disk-limit.txt" NX2_GROW_CRASH=NX2SIM_CRASH_GROWN=1)
    nx2_grow_test(crash_groups 1 600 1024 "echo 1 > switch/NX2PC/disk-limit.txt" "NX2_GROW_CRASH=NX2SIM_CRASH_GROWN=1;NX2_GROW_SEGMENT=128")
    nx2_grow_test(slow 2 150 384 "" "NX2SIM_SD_MB=8000;NX2SIM_SD_LAT_US=2000;NX2SIM_SD_BW_MBPS=60")
    # the program ends before a write while the disk grows: every 9th of these points; all of them with
    # test_grow_crash.sh <dir> 1 150 1 100 (then 0 and 50)
    foreach(keep 100 0 50)
      foreach(part 0 1 2)
        math(EXPR from "3 + 27 * ${part}")
        math(EXPR to "${from} + 18")
        add_test(NAME grow_points_${keep}_${part} COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_grow_crash.sh
                 ${CMAKE_CURRENT_BINARY_DIR}/scratch-points-${keep}-${part} ${from} ${to} 9 ${keep}
                 ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:test_grow>)
        set_tests_properties(grow_points_${keep}_${part} PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 ENVIRONMENT NX2SIM_PROFILE=mkw)
      endforeach()
    endforeach()
    # a card of 2900 MiB that really becomes full: files without holes, and a game of 500 MiB that is deleted later
    add_test(NAME grow_game COMMAND unshare -rm sh -c
             "mkdir -p $1 && mount -t tmpfs -o size=2900M card $1 || exit 77; shift; exec \"$@\"" sh
             ${CMAKE_CURRENT_BINARY_DIR}/scratch-grow-game ${CMAKE_CURRENT_SOURCE_DIR}/test_grow.sh
             ${CMAKE_CURRENT_BINARY_DIR}/scratch-grow-game/card 2 2000 832 ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:test_grow>)
    set_tests_properties(grow_game PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77
                         ENVIRONMENT "NX2SIM_PROFILE=mkw;NX2SIM_SD_SOLID=1;NX2_GROW_WAIT=500")
    add_executable(test_kernel test_kernel.c)
    target_link_libraries(test_kernel nx2kernel)
    add_test(NAME kernel_boot COMMAND test_kernel ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel)
    set_tests_properties(kernel_boot PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=mkw" TIMEOUT 120
                         ENVIRONMENT_MODIFICATION "NX2SIM_NO_NET=unset:")
    add_test(NAME kernel_boot_civ7 COMMAND test_kernel ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel-civ7)
    set_tests_properties(kernel_boot_civ7 PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=civ7;NX2SIM_DATA=anywhere" TIMEOUT 120
                         ENVIRONMENT_MODIFICATION "NX2SIM_NO_NET=unset:")
    # fault injection: create/self ids differ as on Horizon in 0.2.2 -> must stop with LKL's bug
    set(_selfid_dir ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel-selfid)
    string(REPLACE ";" " " _emu "${CMAKE_CROSSCOMPILING_EMULATOR}")
    add_test(NAME kernel_selfid_fault COMMAND sh -c
             "rm -rf '${_selfid_dir}'; ${_emu} $<TARGET_FILE:test_kernel> '${_selfid_dir}'; grep -rq 'unbalanced put' '${_selfid_dir}'")
    set_tests_properties(kernel_selfid_fault PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=mkw;NX2SIM_FAULTS=selfid:every=1" TIMEOUT 120)
  endif()
endif()
