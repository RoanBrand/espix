# espix loader -- the small app that makes one big kernel slot work.
#
# A standalone IDF project on purpose: it must stay small and must not inherit
# the kernel's dependency graph. It needs littlefs to read the kernel files,
# app_update to write the slot, and NVS for the small amount of state that says
# which file is which. No networking, no TLS, and of espix two files (main/CMakeLists.txt).
cmake_minimum_required(VERSION 3.22)

# loader/version.txt is the loader's own version, not the kernel's: it is a
# separate artifact with its own release cadence, and it changes far less often.

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# One lock per target, so a build for one chip leaves the other's pins alone.
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock.${IDF_TARGET}")
project(espix_loader)

# grow.c makes `/` smaller, which littlefs leaves out by default.
idf_component_get_property(espix_lfs joltwallet__littlefs COMPONENT_LIB)
target_compile_definitions(${espix_lfs} PRIVATE LFS_SHRINKNONRELOCATING)

#
# LTO was tried here and does not link: IDF's assembly stubs reference symbols
# that the LTO pass removes (xt_unhandled_exception). Not worth chasing for a
# loader that is already this small. See docs/OTA.md.
#
