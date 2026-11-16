# Off, only the header. Requirements stay unconditional: IDF reads them before a new option
# has a value.
set(srcs "")
if(CONFIG_ESPIX_DESKTOP)
    set(srcs
        "desk.c"
        "compositor.c"
        "window.c"
        "input.c"
        "theme.c"
        "places.c"
        "shell/shell.c"
        "shell/background.c"
        "shell/panel.c"
        "shell/menu.c"
        "shell/dialog.c"
        "apps/registry.c"
        "apps/about.c"
        "apps/terminal.c"
        "apps/files.c"
        "apps/photo.c"
        "apps/music.c"
        "apps/video.c"
        "apps/settings.c")
endif()

idf_component_register(
    SRCS
        ${srcs}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "priv_include"
    REQUIRES
        espix_display
    PRIV_REQUIRES
        espix_lvgl
        libvterm
        espix_fs
        espix_kernel
        espix_proc
        espix_shell
        espix_net
        espix_bt
        espix_audio
        freertos
        esp_timer
)
