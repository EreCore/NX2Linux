# LKL is built by tools/build-lkl.sh (aarch64 only), so the kernel part exists
# for the sim and switch2 targets.
if(NX2_TARGET STREQUAL "sim" OR NX2_TARGET STREQUAL "switch2")
  set(LKL_OUT ${CMAKE_SOURCE_DIR}/build-lkl/install)
  set(LKL_SRC ${CMAKE_SOURCE_DIR}/toolchain/src/lkl)
  if(NOT EXISTS ${LKL_OUT}/lib/lkl.o)
    message(FATAL_ERROR "LKL missing: run tools/build-lkl.sh")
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
    add_custom_command(OUTPUT ${LKL_OBJ}
      COMMAND ${CMAKE_OBJCOPY} --strip-debug
              --set-section-flags .rodata=alloc,load,contents,data
              --rename-section .rodata=.data.lkl_rodata
              ${LKL_OUT}/lib/lkl.o ${LKL_OBJ}
      DEPENDS ${LKL_OUT}/lib/lkl.o)
  endif()
  # NX2Linux's own guest files (rootfs-build/overlay + guest programs), written
  # into the root file system at boot when the disk's stamp differs (overlay.c)
  set(NX2_OVERLAY_BIN ${CMAKE_CURRENT_BINARY_DIR}/overlay.bin)
  file(GLOB_RECURSE _nx2_overlay_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/rootfs-build/overlay/*)
  set(NX2_MESA_SOFTPIPE_DIR "" CACHE PATH "Optional NX2Linux Mesa softpipe install tree")
  set(_nx2_mesa_args)
  if(NX2_MESA_SOFTPIPE_DIR)
    list(APPEND _nx2_mesa_args --softpipe "${NX2_MESA_SOFTPIPE_DIR}")
    file(GLOB_RECURSE _nx2_mesa_files CONFIGURE_DEPENDS "${NX2_MESA_SOFTPIPE_DIR}/*")
  endif()
  # Changing the renderer selection regenerates the blob with Make and Ninja.
  file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/overlay-mesa.txt CONTENT "${NX2_MESA_SOFTPIPE_DIR}\n")
  add_custom_command(OUTPUT ${NX2_OVERLAY_BIN}
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/make-overlay.py --out ${NX2_OVERLAY_BIN}
            --build-dir ${CMAKE_CURRENT_BINARY_DIR}/guest
            --cc ${CMAKE_SOURCE_DIR}/toolchain/host/usr/bin/aarch64-linux-gnu-gcc
            --sysroot ${CMAKE_SOURCE_DIR}/rootfs ${_nx2_mesa_args} ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/make-overlay.py ${_nx2_overlay_files} ${CMAKE_SOURCE_DIR}/gfx/guest/nx2-login1.c
            ${CMAKE_CURRENT_BINARY_DIR}/overlay-mesa.txt ${_nx2_mesa_files}
    COMMENT "Packing the guest files (overlay)")
  configure_file(overlay_blob.S.in ${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S @ONLY)
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S PROPERTIES OBJECT_DEPENDS ${NX2_OVERLAY_BIN})
  add_library(nx2kernel STATIC lkl_host.c blk.c mount.c overlay.c ${CMAKE_CURRENT_BINARY_DIR}/overlay_blob.S
    net/net.c net/nat.c ../rt/sync/sync.c ${LKL_OBJ}
    ${LKL_LIB}/virtio.c ${LKL_LIB}/virtio_blk.c ${LKL_LIB}/iomem.c ${LKL_LIB}/fs.c
    ${LKL_LIB}/virtio_net.c ${LKL_LIB}/net.c)
  set_source_files_properties(${LKL_LIB}/virtio.c ${LKL_LIB}/virtio_blk.c ${LKL_LIB}/iomem.c ${LKL_LIB}/fs.c
    ${LKL_LIB}/virtio_net.c ${LKL_LIB}/net.c net/nat.c
    PROPERTIES COMPILE_OPTIONS "-Wno-sign-compare;-Wno-missing-field-initializers;-Wno-unused-function")
  target_include_directories(nx2kernel PUBLIC . include net ${LKL_OUT}/include ${LKL_SRC}/tools/lkl/include)
  target_link_libraries(nx2kernel PUBLIC nx2host_api nx2diag)
  target_link_libraries(nx2kernel PUBLIC nx2host)
  if(NX2_TARGET STREQUAL "switch2")
    target_include_directories(nx2kernel BEFORE PUBLIC include-switch2)
  endif()
  if(NX2_TARGET STREQUAL "sim")
    add_executable(test_kernel test_kernel.c)
    target_link_libraries(test_kernel nx2kernel)
    add_test(NAME kernel_boot COMMAND test_kernel ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel)
    set_tests_properties(kernel_boot PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=mkw" TIMEOUT 120)
    add_test(NAME kernel_boot_civ7 COMMAND test_kernel ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel-civ7)
    set_tests_properties(kernel_boot_civ7 PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=civ7;NX2SIM_DATA=anywhere" TIMEOUT 120)
    # fault injection: create/self ids differ as on Horizon in 0.2.2 -> must stop with LKL's bug
    set(_selfid_dir ${CMAKE_CURRENT_BINARY_DIR}/scratch-kernel-selfid)
    string(REPLACE ";" " " _emu "${CMAKE_CROSSCOMPILING_EMULATOR}")
    add_test(NAME kernel_selfid_fault COMMAND sh -c
             "rm -rf '${_selfid_dir}'; ${_emu} $<TARGET_FILE:test_kernel> '${_selfid_dir}'; grep -rq 'unbalanced put' '${_selfid_dir}'")
    set_tests_properties(kernel_selfid_fault PROPERTIES ENVIRONMENT "NX2SIM_PROFILE=mkw;NX2SIM_FAULTS=selfid:every=1" TIMEOUT 120)
  endif()
endif()
