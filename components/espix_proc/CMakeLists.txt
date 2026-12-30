if(CONFIG_IDF_TARGET_ARCH_RISCV)
    set(ESPIX_RISCV_DEP riscv)
else()
    set(ESPIX_RISCV_DEP)
endif()

set(espix_proc_gfx "")
if(CONFIG_ESPIX_DISPLAY)
    set(espix_proc_gfx "abi_gfx.c")
endif()

idf_component_register(
    SRCS
        "proc.c"
        "exec.c"
        "binfmt.c"
        "kcmd.c"
        "abi_cxx.cpp"
        "abi_drivers.c"
        "abi_alloc.c"
        "abi_pthread.c"
        "proc_threads.c"
        "spawn_fn.c"
        "fg.c"
        "pipe.c"
        "unix.c"
        "umode_unix.c"
        "posix_uaccess.c"
        "posix.c"
        "app_fault.c"
        "app_fault_xtensa.S"
        "abi_resolver.c"
        "libc_so.c"
        "abi_fs.c"
        "ident.c"
        "cpu_acct.c"
        "abi_posix.c"
        "abi_signal.c"
        "linux_abi.c"
        ${espix_proc_gfx}
        "abi_audio.c"
        "umode.c"
        "umode_dl.c"
        "umode_futex.c"
        "umode_mm.c"
        "umode_sig.c"
        "umode_sys.c"
        "trace.c"
        "umode_net.c"
        "umode_gfx.c"
        "umode_entry.S"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "priv_include"
        # syslog.h and the rest, the same headers the apps on both sides see.
        "../../user/include/common"
    REQUIRES
        esp_common
        freertos
        espix_kernel
    PRIV_REQUIRES
        espix_fs
        # mount() and umount2().
        espix_mount
        esp_mm
        hal
        espix_shell
        # abi_gfx.c publishes the screen and its input queue to apps.
        espix_display
        # abi_audio.c publishes the engine's stream API to apps. The header it
        # needs with it is espix_audio.h, which is app-facing by design.
        espix_audio
        espressif__elf_loader
        # abi_pthread.c wraps pthread_create, to give an app's threads the
        # process's slot.
        pthread
        esp_timer
        # cpu_acct.c's tick hook; and on RISC-V the trap's privilege, to split user from system time.
        esp_system
        ${ESPIX_RISCV_DEP}
        # abi_drivers.c wraps select() around esp_vfs_select() and names
        # eventfd().
        vfs
        # umode_net.c: a U-mode app's sockets and name lookups are lwIP's.
        lwip
        # A session's terminal: proc.c lends it signals and the wait a signal ends.
        espix_tty
        # kcmd.c: a kernel command's user by name.
        espix_auth
        # CLOCK_SETTIME: the wall clock, marked set.
        espix_time
        heap
        esp_driver_rmt
        esp_driver_gpio
        soc
        # app_fault.c asks whether the cache is on before it touches PSRAM.
        spi_flash
)

# A fault in an M-mode app: the RISC-V vectors' panic entry, wrapped (app_fault.c).
if(CONFIG_IDF_TARGET_ARCH_RISCV)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xt_unhandled_exception")
endif()

# The apps' libc for this kernel's own image, when it cannot be loaded (CONFIG_ESPIX_LIBC_BUILTIN).
if(CONFIG_ESPIX_LIBC_BUILTIN)
    set(espix_libc_builtin "${CMAKE_CURRENT_LIST_DIR}/../../build-libc-${CONFIG_IDF_TARGET}/split/libc-builtin.a")
    add_custom_target(espix_libc_builtin
        COMMAND "${CMAKE_CURRENT_LIST_DIR}/../../tools/build-libc.sh" "${CONFIG_IDF_TARGET}"
        BYPRODUCTS "${espix_libc_builtin}"
        VERBATIM)
    add_dependencies(${COMPONENT_LIB} espix_libc_builtin)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "${espix_libc_builtin}")
endif()
