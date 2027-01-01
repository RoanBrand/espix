set(espix_main_requires
    espix_kernel
    espix_audio
    espix_bt
    espix_fault
    espix_fs
    espix_proc
    espix_shell
    espix_cmds
    espix_mount
    espix_net
    espix_usb
    espix_auth
    espix_time
    espix_ota
    espix_pkg
    espix_svc
)

set(espix_main_srcs "espix_main.c")

# esp_trace's header exists only when the build has an external trace library.
if(CONFIG_ESP_TRACE_LIB_EXTERNAL)
    list(APPEND espix_main_srcs "trace.c")
    list(APPEND espix_main_requires esp_trace)
endif()

# The board's own codec component is required unconditionally, so its header is
# always reachable. espix_i2s registers real source, and pulls esp_codec_dev and
# the I2S driver, only when its Kconfig is on.
list(APPEND espix_main_requires espix_i2s)

idf_component_register(
    SRCS
        ${espix_main_srcs}
    INCLUDE_DIRS
        "."
    REQUIRES
        ${espix_main_requires}
    # Or the linker drops trace.c, whose one function IDF has a weak copy of.
    WHOLE_ARCHIVE
)
