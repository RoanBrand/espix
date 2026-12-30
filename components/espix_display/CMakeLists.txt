# rfb.c marks its canvas/encode/wire phases with SystemView user events, but
# only in a tracing build -- and the header that declares them comes from
# esp_sysview, so it is a dependency only then.
set(espix_display_priv_trace "")
if(CONFIG_ESP_TRACE_ENABLE)
    list(APPEND espix_display_priv_trace esp_sysview)
endif()

if(CONFIG_ESPIX_DISPLAY)
    set(srcs
        "display.c"
        "canvas.c"
        "surface.c"
        "pixels.c"
        "dma2d.c"
        "bench.c"
        "draw.c"
        "draw_hw.c"
        "draw_soft.c"
        "font_console.c"
        "rfb.c"
        "rfb_pack.c"
        "flate.c"
        "vnc_des.c"
        "font8x8.c"
        "image.c")
else()
    set(srcs "none.c")
endif()

idf_component_register(
    SRCS
        ${srcs}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "priv_include"
    PRIV_REQUIRES
        espix_kernel
        # /etc/display.conf, so the chosen size survives a reboot.
        espix_fs
        # The display asks the network to keep the radio awake while a viewer is
        # attached: see latency_want() in rfb.c. A request, not a setting.
        espix_net
        freertos
        lwip
        # The eventfd that wakes the RFB loop on damage.
        vfs
        heap
        esp_timer
        esp_hw_support
        # esp_cache_get_alignment(): the PPA's buffer rule, per memory.
        esp_mm
        esp_system
        esp_rom
        # Unconditional, and free where it does not apply, the same way: both
        # guard their sources on a SOC_*_SUPPORTED capability, so on a target
        # without the block they compile nothing and this file's code for it is
        # not built either.
        esp_driver_jpeg
        # draw_hw.c drives the PPA itself, over IDF's 2D-DMA driver.
        esp_driver_dma
        esp_hal_ppa
        esp_hal_dma
        # rfb.c's SystemView phase markers. Only when tracing is on, so a
        # release does not pull the encoder in just to compile markers out.
        ${espix_display_priv_trace}
)

# The encoder and the canvas copy are the frame-rate ceiling for anything that
# changes the whole screen -- a game -- and ESP-IDF's default -Og costs them
# real time in the inner loops. -O2 on the files on that path is the whole of it,
# and the rest of the firmware stays as debuggable as it was.
set_source_files_properties(rfb.c rfb_pack.c flate.c canvas.c pixels.c draw_hw.c draw_soft.c PROPERTIES COMPILE_OPTIONS "-O2")
