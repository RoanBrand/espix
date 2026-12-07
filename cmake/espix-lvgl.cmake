# LVGL for a POSIX app, and espix's LVGL driver (user/lvgl/lv_espix.c), built into the app either
# way. The kernel's LVGL is the desktop's and is not offered to apps.
#
#   include("${ESPIX_ROOT}/cmake/espix-lvgl.cmake")
#   espix_lvgl(<target> CONF_DIR <dir holding lv_conf.h> [DEMOS widgets benchmark ...])
#   espix_lvgl(<target> SHARED [DEMOS ...])
#
# The first links the app's own copy of LVGL, configured by its lv_conf.h, with only what it uses.
# SHARED links /lib/liblvgl.so.<major> instead (tools/build-lvgl-so.sh), one copy for every app,
# with all of LVGL: the app compiles with the library's lv_conf.h (user/lvgl), so a feature it
# leaves out fails the app's build. -DESPIX_LVGL_SHARED=ON, or ESPIX_LVGL_SHARED=1 in the
# environment, makes any app SHARED without a change to it.

set(ESPIX_LVGL_DIR "${ESPIX_ROOT}/managed_components/lvgl__lvgl")

function(espix_lvgl target)
    cmake_parse_arguments(arg "SHARED" "CONF_DIR" "DEMOS" ${ARGN})
    if(NOT EXISTS "${ESPIX_LVGL_DIR}/lvgl.h")
        message(FATAL_ERROR "espix_lvgl: no LVGL at ${ESPIX_LVGL_DIR}; build the firmware once, which fetches it")
    endif()
    if(NOT arg_SHARED AND (ESPIX_LVGL_SHARED OR "$ENV{ESPIX_LVGL_SHARED}"))
        set(arg_SHARED ON)
        set(arg_CONF_DIR "")
    endif()
    if(arg_SHARED)
        if(arg_CONF_DIR)
            message(FATAL_ERROR "espix_lvgl: SHARED compiles with the library's lv_conf.h, not CONF_DIR")
        endif()
        set(conf_dir "${ESPIX_ROOT}/user/lvgl")
        execute_process(COMMAND "${ESPIX_ROOT}/tools/build-lvgl-so.sh" ${ESPIX_TARGET} RESULT_VARIABLE rc)
        if(NOT rc EQUAL 0)
            message(FATAL_ERROR "espix_lvgl: tools/build-lvgl-so.sh ${ESPIX_TARGET} failed")
        endif()
        set(srcs "")
    else()
        if(NOT arg_CONF_DIR OR NOT EXISTS "${arg_CONF_DIR}/lv_conf.h")
            message(FATAL_ERROR "espix_lvgl: CONF_DIR must hold the app's lv_conf.h")
        endif()
        set(conf_dir "${arg_CONF_DIR}")
        file(GLOB_RECURSE srcs "${ESPIX_LVGL_DIR}/src/*.c")
    endif()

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
        "${ESPIX_LVGL_DIR}" "${ESPIX_LVGL_DIR}/src" "${conf_dir}" "${ESPIX_ROOT}/user/lvgl"
        "${ESPIX_ROOT}/components/espix_proc/include" "${ESPIX_ROOT}/components/espix_display/include")
    target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_LVGL_H_INCLUDE_SIMPLE)
    # Drawing is the hot path: optimised whatever the app itself is built with.
    target_compile_options(lvgl PRIVATE -O2)
    if(arg_SHARED)
        target_link_libraries(${target} PRIVATE lvgl "${ESPIX_ROOT}/build-lvgl-${ESPIX_TARGET}/liblvgl.so" m)
    else()
        target_link_libraries(${target} PRIVATE lvgl m)
    endif()
endfunction()
