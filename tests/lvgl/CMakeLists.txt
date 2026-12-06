# lvtest: LVGL from /lib/liblvgl.so (cmake/espix-lvgl.cmake, SHARED), built by tests/suites/68-lvgl.sh.
cmake_minimum_required(VERSION 3.22)
project(lvtest C)

if(NOT ESPIX_UAPP)
    message(FATAL_ERROR "configure with -DCMAKE_TOOLCHAIN_FILE=<espix>/cmake/espix-uapp.cmake")
endif()
include("${ESPIX_ROOT}/cmake/espix-lvgl.cmake")

add_executable(lvtest lvtest.c)
espix_lvgl(lvtest SHARED)
target_compile_options(lvtest PRIVATE -Os -Wall)
