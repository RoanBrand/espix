set(canvas "")
if(CONFIG_ESPIX_DISPLAY)
    set(canvas "canvas_console.c")
endif()

idf_component_register(
    SRCS
        "env.c"
        "history.c"
        "registry.c"
        "session.c"
        "tty_console.c"
        "term.c"
        "vt.c"
        ${canvas}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "priv_include"
    REQUIRES
        esp_common
        espix_kernel
        espressif__esp_linenoise
        libvterm
    PRIV_REQUIRES
        console
        esp_timer
        espix_fs
        espix_display
        freertos
        vfs
        esp_driver_uart
        esp_driver_usb_serial_jtag
        espix_tty
        heap
)
