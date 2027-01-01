# Host unit tests for what espix_pkg works out without a board. Run with `make unit`.
cmake_minimum_required(VERSION 3.22)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espix_pkg_host_test)
