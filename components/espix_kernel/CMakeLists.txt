#
# The version lives in version.txt at the repository root. ESP-IDF reads the same
# file for PROJECT_VER, so the string compiled in here and the one OTA tooling
# reads out of the app descriptor are the same by construction rather than by
# discipline.
#
set(espix_version_file "${CMAKE_CURRENT_LIST_DIR}/../../version.txt")
if(NOT EXISTS "${espix_version_file}")
    message(FATAL_ERROR "espix: ${espix_version_file} is missing")
endif()
file(READ "${espix_version_file}" espix_version)
string(STRIP "${espix_version}" espix_version)
if(NOT espix_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "espix: version.txt must be MAJOR.MINOR.PATCH, got '${espix_version}'")
endif()
string(REPLACE "." ";" espix_version_parts "${espix_version}")
list(GET espix_version_parts 0 ESPIX_VERSION_MAJOR)
list(GET espix_version_parts 1 ESPIX_VERSION_MINOR)
list(GET espix_version_parts 2 ESPIX_VERSION_PATCH)

#
# A release build is the tagged commit, clean. Anything else is a development
# build, and the greeting says so -- which is the only reason motd needs to know.
#
execute_process(
    COMMAND git describe --tags --exact-match HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
    OUTPUT_VARIABLE espix_tag OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE espix_tag_rc)
execute_process(
    COMMAND git status --porcelain
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
    OUTPUT_VARIABLE espix_status OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE espix_status_rc)
execute_process(
    COMMAND git describe --tags --always --dirty
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/../.."
    OUTPUT_VARIABLE espix_git_describe OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)

# dependencies.lock is generated per target: the component manager rewrites its
# `target:` field while CMake is already running, before this check. That is not
# a source change, so drop those lines rather than call a tagged, clean tree a
# development build (which is what happened to the second target of a release).
string(REPLACE "\n" ";" espix_status_lines "${espix_status}")
set(espix_status_sources "")
foreach(espix_line ${espix_status_lines})
    if(NOT espix_line MATCHES "dependencies\\.lock")
        string(APPEND espix_status_sources "${espix_line}\n")
    endif()
endforeach()
string(STRIP "${espix_status_sources}" espix_status_sources)

if(espix_tag_rc EQUAL 0 AND espix_tag STREQUAL "v${espix_version}"
   AND espix_status_rc EQUAL 0 AND espix_status_sources STREQUAL "")
    set(ESPIX_BUILD_IS_RELEASE 1)
else()
    set(ESPIX_BUILD_IS_RELEASE 0)
endif()

#
# The board identity, derived rather than named: target and PSRAM size, or none. Flash
# size is deliberately absent -- one build covers every flash size of that PSRAM
# config, because the loader writes the partition table for the size it finds.
# The identity has to agree between the image, the release asset it is published
# as and the manifest entry the device reads, so it is computed once, here.
#
set(ESPIX_BOARD "")
if(DEFINED CONFIG_IDF_TARGET AND NOT CONFIG_IDF_TARGET STREQUAL "")
    string(REGEX REPLACE "^esp32" "" ESPIX_MODEL "${CONFIG_IDF_TARGET}")
    if(CONFIG_SPIRAM AND CONFIG_ESPIX_PSRAM_MB GREATER 0)
        set(ESPIX_BOARD "${ESPIX_MODEL}-r${CONFIG_ESPIX_PSRAM_MB}")
    elseif(CONFIG_IDF_TARGET STREQUAL "esp32s3")
        set(ESPIX_BOARD "s3-nopsram")
    else()
        set(ESPIX_BOARD "${ESPIX_MODEL}")
    endif()
    message(STATUS "espix: board ${ESPIX_BOARD}")
endif()

configure_file("${CMAKE_CURRENT_LIST_DIR}/espix_version.h.in"
               "${CMAKE_CURRENT_BINARY_DIR}/espix_version.h" @ONLY)

# Memory is asked for through espix_mem.h, which knows boards without PSRAM; these three only report on it.
file(GLOB_RECURSE espix_sources "${CMAKE_CURRENT_LIST_DIR}/../espix_*/*.[ch]")
list(FILTER espix_sources EXCLUDE REGEX "/(espix_mem\\.h|espix_fs/proc\\.c|espix_cmds/cmd_(sys|motd)\\.c)$")
foreach(espix_source ${espix_sources})
    file(STRINGS "${espix_source}" espix_bare REGEX "MALLOC_CAP_SPIRAM")
    if(espix_bare)
        message(FATAL_ERROR "espix: ${espix_source} names MALLOC_CAP_SPIRAM: use espix_mem.h")
    endif()
endforeach()

idf_component_register(
    SRCS
        "kernel.c"
        "klog.c"
        "espix_pm.c"
        "shutdown.c"
        "task_exit.c"
        "kthread.c"
        "heapcheck.c"
    INCLUDE_DIRS
        "include"
        "${CMAKE_CURRENT_BINARY_DIR}"
    PRIV_INCLUDE_DIRS
        "priv_include"
    LDFRAGMENTS
        "linker.lf"
    REQUIRES
        esp_common
    PRIV_REQUIRES
        bootloader_support spi_flash
        esp_timer
        esp_hw_support
        esp_system
        esp_app_format
        log
        freertos
        heap
)
