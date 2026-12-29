# The CMake toolchain file for POSIX apps (docs/USER-MODE.md): tools/espix-cc as
# the C compiler, so an app's own CMake project builds with nothing else to say.
# ESPIX_TARGET picks the chip: esp32s31 (the default), a static U-mode
# executable; esp32s3, an app without an MMU.
#
#   cmake -S apps/<app> -B apps/<app>/build -DCMAKE_TOOLCHAIN_FILE=cmake/espix-uapp.cmake
#   cmake ... -DESPIX_TARGET=esp32s3
set(CMAKE_SYSTEM_NAME Generic)
if(NOT ESPIX_TARGET)
    set(ESPIX_TARGET esp32s31)
endif()
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ESPIX_TARGET)
if(ESPIX_TARGET STREQUAL "esp32s3")
    set(CMAKE_SYSTEM_PROCESSOR xtensa)
else()
    set(CMAKE_SYSTEM_PROCESSOR riscv32)
endif()

get_filename_component(ESPIX_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(CMAKE_C_COMPILER "${ESPIX_ROOT}/tools/espix-cc")
set(CMAKE_C_FLAGS_INIT "--target=${ESPIX_TARGET}")
set(CMAKE_ASM_FLAGS_INIT "--target=${ESPIX_TARGET}")
# The toolchain's own archiver: the host's cannot index the target's objects.
foreach(tool ar ranlib)
    string(TOUPPER "${tool}" var)
    execute_process(COMMAND "${CMAKE_C_COMPILER}" --target=${ESPIX_TARGET} --tool=${tool}
                    OUTPUT_VARIABLE path OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(CMAKE_${var} "${path}" CACHE FILEPATH "" FORCE)
endforeach()
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(ESPIX_UAPP ON)

# A Debug build keeps frame pointers -- a fault's backtrace can walk them -- and
# the symbols the host's addr2line reads. The default build is -O2, as before.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS_DEBUG "-g -O0 -fno-omit-frame-pointer")
endif()
