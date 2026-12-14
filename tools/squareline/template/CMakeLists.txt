# An espix app around a SquareLine Studio export. ui/ is SquareLine's and is rewritten on each
# export; the rest is the app's.
#   cmake -S . -B build-esp32s31 && cmake --build build-esp32s31     (-DESPIX_TARGET=esp32s3)
cmake_minimum_required(VERSION 3.22)

# espix's toolchain: ESPIX_ROOT, else the checkout the board was installed from.
if(NOT CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{ESPIX_ROOT})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{ESPIX_ROOT}/cmake/espix-uapp.cmake")
    else()
        set(CMAKE_TOOLCHAIN_FILE "@ESPIX_ROOT@/cmake/espix-uapp.cmake")
    endif()
endif()

set(APP_TITLE "__UI_PROJECT_NAME__")
string(REGEX REPLACE "[^A-Za-z0-9_.-]+" "-" APP_NAME "${APP_TITLE}")
string(TOLOWER "${APP_NAME}" APP_NAME)
project(${APP_NAME} C)

if(NOT ESPIX_UAPP)
    message(FATAL_ERROR "no espix toolchain: set ESPIX_ROOT to an espix checkout")
endif()
include("${ESPIX_ROOT}/cmake/espix-lvgl.cmake")

file(GLOB_RECURSE ui_srcs CONFIGURE_DEPENDS ui/*.c)
add_executable(${APP_NAME} main.c ${ui_srcs})
# compat/ lets an export made for an SDL board include "lvgl/lvgl.h".
target_include_directories(${APP_NAME} PRIVATE ui compat)
target_compile_definitions(${APP_NAME} PRIVATE "APP_TITLE=\"${APP_TITLE}\"")
target_compile_options(${APP_NAME} PRIVATE -O2)
# Warnings for the app's own code, not for what SquareLine generates.
set_source_files_properties(main.c PROPERTIES COMPILE_OPTIONS -Wall)
espix_lvgl(${APP_NAME} CONF_DIR "${CMAKE_CURRENT_LIST_DIR}")

file(WRITE "${CMAKE_BINARY_DIR}/app.env" "name=${APP_NAME}\ntitle=${APP_TITLE}\n")
