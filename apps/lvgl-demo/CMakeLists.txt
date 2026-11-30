# lvgl-demo: LVGL's own demos as an espix app, with LVGL linked in (cmake/espix-lvgl.cmake).
# The template for an LVGL app: copy it, keep lv_conf.h, and call your UI from main.c.
#   cmake -S apps/lvgl-demo -B build -DCMAKE_TOOLCHAIN_FILE=cmake/espix-uapp.cmake [-DESPIX_TARGET=esp32s3]
cmake_minimum_required(VERSION 3.22)
project(lvgl-demo C)

if(NOT ESPIX_UAPP)
    message(FATAL_ERROR "configure with -DCMAKE_TOOLCHAIN_FILE=<espix>/cmake/espix-uapp.cmake")
endif()
include("${ESPIX_ROOT}/cmake/espix-lvgl.cmake")

add_executable(lvgl-demo main/main.c)
espix_lvgl(lvgl-demo CONF_DIR "${CMAKE_CURRENT_LIST_DIR}" DEMOS widgets benchmark)
target_compile_options(lvgl-demo PRIVATE -Og -Wall)
