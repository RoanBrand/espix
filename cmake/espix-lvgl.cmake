# LVGL for a POSIX app: the LVGL tree the firmware build fetched, compiled with the app's
# own lv_conf.h, and espix's LVGL driver (user/lvgl). The app links its own copy; the
# kernel's LVGL is the desktop's and is not offered to apps.
#
#   include("${ESPIX_ROOT}/cmake/espix-lvgl.cmake")
#   espix_lvgl(<target> CONF_DIR <dir holding lv_conf.h> [DEMOS widgets benchmark ...])

set(ESPIX_LVGL_DIR "${ESPIX_ROOT}/managed_components/lvgl__lvgl")

function(espix_lvgl target)
    cmake_parse_arguments(arg "" "CONF_DIR" "DEMOS" ${ARGN})
    if(NOT arg_CONF_DIR OR NOT EXISTS "${arg_CONF_DIR}/lv_conf.h")
        message(FATAL_ERROR "espix_lvgl: CONF_DIR must hold the app's lv_conf.h")
    endif()
    if(NOT EXISTS "${ESPIX_LVGL_DIR}/lvgl.h")
        message(FATAL_ERROR "espix_lvgl: no LVGL at ${ESPIX_LVGL_DIR}; build the firmware once, which fetches it")
    endif()

    file(GLOB_RECURSE srcs "${ESPIX_LVGL_DIR}/src/*.c")
    foreach(demo ${arg_DEMOS})
        file(GLOB_RECURSE demo_srcs "${ESPIX_LVGL_DIR}/demos/${demo}/*.c")
        list(APPEND srcs ${demo_srcs})
    endforeach()
    if(arg_DEMOS)
        list(APPEND srcs "${ESPIX_LVGL_DIR}/demos/lv_demos.c")
    endif()

    add_library(lvgl STATIC ${srcs} "${ESPIX_ROOT}/user/lvgl/lv_espix.c")
    # LVGL's src too, as PlatformIO gives it: projects include "misc/lv_timer_private.h" and the like.
    target_include_directories(lvgl PUBLIC
        "${ESPIX_LVGL_DIR}" "${ESPIX_LVGL_DIR}/src" "${arg_CONF_DIR}" "${ESPIX_ROOT}/user/lvgl"
        "${ESPIX_ROOT}/components/espix_proc/include" "${ESPIX_ROOT}/components/espix_display/include")
    target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_LVGL_H_INCLUDE_SIMPLE)
    # Drawing is the hot path: optimised whatever the app itself is built with.
    target_compile_options(lvgl PRIVATE -O2)
    target_link_libraries(${target} PRIVATE lvgl m)
endfunction()
