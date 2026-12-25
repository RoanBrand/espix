# espix — a Unix(-like) kernel/runtime for ESP32, on top of ESP-IDF.
#
# Components under components/ are auto-discovered by the IDF build system;
# EXTRA_COMPONENT_DIRS adds only external/esp_lwext4, fetched below.
cmake_minimum_required(VERSION 3.22)

# Fetch and patch esp_lwext4 (tools/patch-lwext4.py); before project() so IDF finds it.
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-lwext4.py"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_lwext4_patch_result)
if(NOT espix_lwext4_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-lwext4.py failed; see the message above")
endif()
# A changed patch or script reconfigures, so the stamp check refetches.
file(GLOB espix_lwext4_patches "${CMAKE_CURRENT_SOURCE_DIR}/tools/*lwext4*.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-lwext4.py" ${espix_lwext4_patches})
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/external/esp_lwext4")

# The core's sub-build caches its source path; one configured from managed_components breaks.
set(espix_lwext4_sub "${CMAKE_BINARY_DIR}/esp-idf/esp_lwext4")
if(EXISTS "${espix_lwext4_sub}/lwext4-build/CMakeCache.txt")
    file(STRINGS "${espix_lwext4_sub}/lwext4-build/CMakeCache.txt" espix_lwext4_home
         REGEX "^CMAKE_HOME_DIRECTORY:INTERNAL=")
    if(NOT espix_lwext4_home STREQUAL
       "CMAKE_HOME_DIRECTORY:INTERNAL=${CMAKE_CURRENT_SOURCE_DIR}/external/esp_lwext4/cmake/lwext4")
        message(STATUS "espix: removing ${espix_lwext4_sub}, configured from another esp_lwext4")
        file(REMOVE_RECURSE "${espix_lwext4_sub}")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# One lock per target, so a build for one chip leaves the other's pins alone.
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock.${IDF_TARGET}")

# An upstream tree at a commit, in external/, for the component of the same name to build.
function(espix_fetch name repo commit)
    execute_process(
        COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch-git.py" "${name}" "${repo}" "${commit}"
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "tools/fetch-git.py ${name} failed; see the message above")
    endif()
    file(GLOB patches CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/components/${name}/patches/*.patch")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch-git.py" ${patches})
endfunction()

espix_fetch(monocypher https://github.com/LoupVaillant/Monocypher.git
            ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f)   # 4.0.3
espix_fetch(libsmb2 https://github.com/sahlberg/libsmb2.git
            994bc153788935882a3079ca2dfc355312d37aba)   # master of 2026-12-23: 7.0.0, and the server's guests

# Fetch libvterm (tools/fetch-libvterm.py) for components/libvterm: the desktop terminal's emulator.
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch-libvterm.py"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_libvterm_fetch_result)
if(NOT espix_libvterm_fetch_result EQUAL 0)
    message(FATAL_ERROR "tools/fetch-libvterm.py failed; see the message above")
endif()

project(espix)

# A name cut to its buffer is what snprintf() is for here.
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-truncation" APPEND)

# Make off_t 64 bits, for every translation unit in the firmware. Before the
# patch hooks below only in the sense of order in this file; what matters is that
# it is after project(), because that is when IDF's build properties exist.
#
# An ABI decision rather than a preference, so it is on for every app as well --
# see cmake/offt64.cmake, which each app's CMakeLists.txt includes too.
set(ESPIX_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/offt64.cmake")

# How many descriptors the system has (sdkconfig.defaults, CONFIG_LWIP_MAX_SOCKETS). The border router's
# library is prebuilt around an fd_set of picolibc's 64, so a build with it keeps that.
if(NOT CONFIG_ESPIX_THREAD_BORDER_ROUTER)
    idf_build_set_property(COMPILE_DEFINITIONS "FD_SETSIZE=128" APPEND)
endif()

# Give joltwallet/littlefs a public custom-attribute API, which is where espix
# keeps a file's mode. The port uses LittleFS user attributes itself (mtime) but
# exposes neither them nor the `lfs_t *` they need, and ESP-IDF's VFS has no
# chmod hook to route around it — see docs/UPSTREAM.md.
#
# After project(), because that is when the component manager downloads; before
# any compiling, because ninja reads the file later. The script is idempotent
# and fails the build loudly if the version or the anchors moved.
#
# Temporary by construction: tools/esp_littlefs-attrs.patch is the same change
# ready to send upstream, and this hook goes when it lands.
idf_build_get_property(espix_lock DEPENDENCIES_LOCK)
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-littlefs.py" "${espix_lock}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_littlefs_patch_result)
if(NOT espix_littlefs_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-littlefs.py failed; see the message above")
endif()

# Expose an ESP-IDF FatFs entry point that mounts without registering a base
# path. Every esp_vfs_fat_*_mount() ends in esp_vfs_register_fs(), and the ops
# tables are file-scope static, so FatFs cannot otherwise be mounted *under*
# espix's VFS — which is where the permission check lives, and the reason
# components/espix_fs/vfs.c holds an ops table rather than a base path.
#
# fatfs is a built-in IDF component and the registry publishes no espressif/fatfs
# that could override it, so this patches the IDF installation rather than
# managed_components. The change is additive: esp_vfs_fat_register() still does
# exactly what it did.
#
# Temporary by construction: tools/esp_vfs_fat-ctx.patch is the same change ready
# to send upstream, and this hook goes when it lands.
#
# The script runs on every *configure*, and CMake is told to re-configure when
# any patched file changes — which is what a reinstall or an upgrade does to
# them, and what `git checkout` does in the IDF tree. Without that, a reverted
# IDF would sail past the hook and fail as an undefined reference to
# esp_vfs_fat_ctx_create() pointing at espix rather than at the real cause: that
# is not a hypothetical, it is what the first version of this hook did.
#
# Every file the script writes is listed, not just the first two: ffconf.h and
# the two diskio files carry the exFAT and 64-bit work, and leaving them out
# would let a `git checkout` of those revert the patch with nothing to notice --
# the same failure, wearing a different coat.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/fatfs/vfs/vfs_fat.c"
    "${IDF_PATH}/components/fatfs/vfs/vfs_fat_internal.h"
    "${IDF_PATH}/components/fatfs/src/ffconf.h"
    "${IDF_PATH}/components/fatfs/diskio/diskio_impl.h"
    "${IDF_PATH}/components/fatfs/diskio/diskio_bdl.c"
    "${IDF_PATH}/components/fatfs/diskio/diskio_sdmmc.c"
    "${IDF_PATH}/components/fatfs/diskio/diskio_wl.c"
    "${IDF_PATH}/components/fatfs/diskio/diskio_rawflash.c")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-fatfs.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_fatfs_patch_result)
if(NOT espix_fatfs_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-fatfs.py failed; see the message above")
endif()

# Keep _lseek_r's 32-bit ABI, now that off_t is 64 bits. IDF makes it an alias
# for esp_vfs_lseek, which follows off_t -- but its caller is esp_libc's lseek(),
# the 32-bit one the prebuilt picolibc's fdopen() and fseek() bind to by name (see
# cmake/offt64.h). Without this, `fseek` seeks somewhere else -- measured, as an
# SFTP upload failing with "seek failed" -- so the boundary keeps its width and
# the widening happens inside it. Everything else reaches the 64-bit lseek64.
#
# See tools/patch-libc-offt.py and docs/UPSTREAM.md.
#
# Re-configure when the patched file changes, as for fatfs above: a reinstall or
# a `git checkout` in the IDF tree reverts it, and reverting it without noticing
# is a build that seeks wrongly for a reason that points at espix.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/vfs/vfs_calls.c")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-libc-offt.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_libc_offt_patch_result)
if(NOT espix_libc_offt_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-libc-offt.py failed; see the message above")
endif()

# Two fewer netif client-data slots: ACD reserves one it never uses, and lwIP's
# bridge finds its ports by search rather than a slot. That is the struct netif
# IDF's prebuilt Thread border-router library was compiled against, with br0,
# DHCP's conflict check and wg0 all kept -- docs/THREAD.md, section 10, and
# tools/patch-lwip.py. tools/lwip-netif-client-data.patch is the same change.
#
# Re-configure when either patched file changes, as for fatfs above.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/lwip/lwip/src/include/lwip/netif.h"
    "${IDF_PATH}/components/lwip/lwip/src/netif/bridgeif.c")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-lwip.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_lwip_patch_result)
if(NOT espix_lwip_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-lwip.py failed; see the message above")
endif()

# Keep OpenThread's ~144 KB instance buffer out of internal RAM. gInstanceRaw is
# the whole ot::Instance -- the stack's entire state graph -- and marking it
# EXT_RAM_BSS_ATTR puts it in .ext_ram.bss, i.e. PSRAM, under the
# CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY espix already sets. The macro is
# empty with that off, and the file is only compiled with OpenThread on, so the
# patch is inert otherwise. See tools/patch-openthread.py for why the cache
# being disabled during flash writes does not reach it.
#
# Re-configure when the patched file changes, as for fatfs above.
if(CONFIG_OPENTHREAD_ENABLED)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${IDF_PATH}/components/openthread/openthread/src/core/instance/instance.cpp")
    execute_process(
        COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-openthread.py"
                --idf-path "${IDF_PATH}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE espix_openthread_patch_result)
    if(NOT espix_openthread_patch_result EQUAL 0)
        message(FATAL_ERROR "tools/patch-openthread.py failed; see the message above")
    endif()
endif()

# Stop the PPA blit and scale engines discarding CPU-written pixels.
#
# Their output cache sync asks for M2C only, which invalidates without writing
# back, so any pixel the CPU drew in the destination's rows is silently lost.
# The fill engine already does it correctly with C2M | INVALIDATE, which is the
# shape of the bug rather than a coincidence -- see tools/patch-ppa.py for the
# measured symptom (the launcher icons) and why a drag is asymmetric.
#
# Temporary by construction: tools/esp_driver_ppa-out-sync.patch is the same
# change ready to send upstream, and this hook goes when it lands.
#
# Re-configure when either patched file changes, as for fatfs above: a reinstall
# or a `git checkout` in the IDF tree reverts them, and a reverted one is a
# desktop that quietly eats what it draws rather than a build that fails.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/esp_driver_ppa/src/ppa_srm.c"
    "${IDF_PATH}/components/esp_driver_ppa/src/ppa_blend.c")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-ppa.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_ppa_patch_result)
if(NOT espix_ppa_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-ppa.py failed; see the message above")
endif()

# Teach IDF's RISC-V trap vectors about U-mode apps: a stack switch on entry
# from U-mode, and each task's privilege kept in its interrupt frame. All of it
# is inside #if CONFIG_ESPIX_UMODE, so other targets and projects compile as
# before. See tools/patch-umode.py and docs/USER-MODE.md.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/riscv/vectors.S"
    "${IDF_PATH}/components/esp_system/port/arch/riscv/esp_ipc_isr_handler.S")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-umode.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_umode_patch_result)
if(NOT espix_umode_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-umode.py failed; see the message above")
endif()

# Stop the EMAC, USB OTG and SD DMAs on a restart, which otherwise write into the
# next boot's heap; the S31's flash at 120 MHz, and its reset before a restart. See
# tools/patch-idf.py.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${IDF_PATH}/components/esp_system/port/soc/esp32s3/system_internal.c"
    "${IDF_PATH}/components/esp_system/port/soc/esp32s31/system_internal.c")
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-idf.py"
            --idf-path "${IDF_PATH}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_idf_patch_result)
if(NOT espix_idf_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-idf.py failed; see the message above")
endif()

# Add READ CAPACITY(16), READ(16) and WRITE(16) to espressif/usb_host_msc,
# which speaks only the (10) commands and their 32-bit LBAs -- unreadable past
# 2TiB, and READ CAPACITY(10) itself saturates there rather than reporting the
# real size. Found on a real 3.6TB Samsung T9, which read back as exactly
# 2,199,023,255,040 bytes. See docs/USB-HOST.md and tools/patch-msc.py.
#
# After project(), same reasoning as the littlefs hook above: the component
# manager has to have downloaded the tree first.
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-msc.py" "${espix_lock}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RESULT_VARIABLE espix_msc_patch_result)
if(NOT espix_msc_patch_result EQUAL 0)
    message(FATAL_ERROR "tools/patch-msc.py failed; see the message above")
endif()

# Teach GMF to allocate from PSRAM before internal RAM. Its object allocator
# prefers internal, and on the S31 a full GMF pipeline there starves Bluedroid's
# BTU task, which aborts in fixed_queue_new the moment a sink connects.
# See tools/patch-gmf.py, and docs/AUDIO.md.
#
# Only the targets that use Bluetooth audio pull espressif__gmf_core in, so on
# an S3 with no Bluedroid there is nothing here to patch -- and a hook that
# insisted on it made a fresh clone unable to configure for that target at all,
# which is what it did until this guard. The component being absent is the one
# legitimate reason to skip; when it is present, patch-gmf.py still refuses to
# do nothing quietly, because an anchor that moved is a real failure.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/managed_components/espressif__gmf_core")
    execute_process(
        COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/patch-gmf.py"
                --components-path "${CMAKE_CURRENT_SOURCE_DIR}/managed_components"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE espix_gmf_patch_result)
    if(NOT espix_gmf_patch_result EQUAL 0)
        message(FATAL_ERROR "tools/patch-gmf.py failed; see the message above")
    endif()
endif()

# fsroot/ is the tree the dev rootfs is packaged from. It is gitignored and a
# fresh clone has none, so create it: the device builds its own filesystem on
# first boot, and an empty one is a fine starting point.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/fsroot")

# The image itself is made by tools/make-fs-image.sh rather than during every
# `idf.py build`: it is sized to its contents and grown to the whole partition
# by the kernel's grow_on_mount, so there is no reason to write a partition-sized
# file into the build directory on every build. `make flash-fs` builds and
# flashes it; release.sh builds the apps-only variant a release ships.

# Build apps/ and stage the ELFs into fsroot/bin before that image is packaged.
#
# Apps are separate IDF projects rather than components, so `idf.py build` does
# not otherwise produce them and a fresh clone would flash a rootfs with an
# empty /bin. tools/build-apps.sh skips any app whose staged binary is already
# newer than its sources, so the usual cost is a few seconds of idf.py startup.
#
# Turn it off while iterating on the firmware alone:
#   idf.py -DESPIX_BUILD_APPS=OFF build
option(ESPIX_BUILD_APPS "Build apps/ and stage them into fsroot/bin" ON)

if(ESPIX_BUILD_APPS)
    # ALL, because nothing packages an image at build time any more; the dev
    # rootfs is built on demand by `make flash-fs`.
    add_custom_target(espix_apps ALL
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/build-apps.sh"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Building apps/ and staging into fsroot/bin"
        VERBATIM
        USES_TERMINAL)
endif()

# A symbol an app resolves a layer below is usable only if its definition is in
# the image -- and naming it to *prove* that is what pulls it in and grows the
# kernel, so the check runs the other way round, on the linked ELF, where it costs
# the image nothing. It catches elf_loader's symbol tables being switched off, or
# a newer elf_loader dropping a name; an app finds either as "undefined symbol",
# at load time, on a device.
#
# See tools/check-abi.py.
#
# After the link, so this is POST_BUILD rather than configure-time like the patch
# hooks above: there is no ELF to read until then.
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}.elf POST_BUILD
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check-abi.py"
            --elf "$<TARGET_FILE:${CMAKE_PROJECT_NAME}.elf>"
            --nm "${CMAKE_NM}"
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/syscalls.py" --check
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    COMMENT "Checking the layer-below symbols are in the image"
    VERBATIM)


# Compile espcoredump at the runtime default level. Its macros gate on
# LOG_LOCAL_LEVEL at compile time and print with esp_rom_printf, past the runtime
# level, so the DEBUG maximum (sdkconfig.defaults) would otherwise put a page of
# tracing on the console at every crash, and at every boot that finds a dump.
idf_component_get_property(espix_coredump_lib espcoredump COMPONENT_LIB)
target_compile_definitions(${espix_coredump_lib} PRIVATE
    LOG_LOCAL_LEVEL=${CONFIG_LOG_DEFAULT_LEVEL})

# Runs before there is anything to log with (components/espix_kernel/linker.lf).
idf_component_get_property(espix_boot_lib bootloader_support COMPONENT_LIB)
idf_component_get_property(espix_boot_dir bootloader_support COMPONENT_DIR)
set_source_files_properties("${espix_boot_dir}/bootloader_flash/src/flash_qio_mode.c" TARGET_DIRECTORY ${espix_boot_lib}
    PROPERTIES COMPILE_DEFINITIONS LOG_LOCAL_LEVEL=0)

# Its addresses are set wherever the range is good, which -Os does not see.
idf_component_get_property(espix_lwext4_lib esp_lwext4 COMPONENT_LIB)
target_compile_options(${espix_lwext4_lib} PRIVATE -Wno-maybe-uninitialized)

# Bluedroid too: its tracing below INFO is a hundred kilobytes that nothing prints.
if(CONFIG_BT_ENABLED)
    idf_component_get_property(espix_bt_lib bt COMPONENT_LIB)
    target_compile_definitions(${espix_bt_lib} PRIVATE LOG_LOCAL_LEVEL=${CONFIG_LOG_DEFAULT_LEVEL})
endif()

# And vfs's select(), which is under every poll(): it checks the level some 25 times a
# call to trace nothing.
idf_component_get_property(espix_vfs_lib vfs COMPONENT_LIB)
idf_component_get_property(espix_vfs_dir vfs COMPONENT_DIR)
set_source_files_properties("${espix_vfs_dir}/vfs_calls.c" TARGET_DIRECTORY ${espix_vfs_lib}
    PROPERTIES COMPILE_DEFINITIONS LOG_LOCAL_LEVEL=${CONFIG_LOG_DEFAULT_LEVEL})
