# SDL2 for a POSIX app, as /lib/libSDL2.so.<major> (tools/build-sdl2-so.sh).
#
#   include("${ESPIX_ROOT}/cmake/espix-sdl2.cmake")
#   espix_sdl2(<target>)
#
# The library is built from the tree tools/fetch-sdl2.py fetched, configured by
# user/sdl2/SDL_config_espix.h, with the port's own backends from user/sdl2/. The app
# compiles against upstream's headers and links the shared library, so two SDL apps
# share one copy of it. Only the S31 for now: docs/SDL.md says why the S3 waits.

set(ESPIX_SDL2_DIR "${ESPIX_ROOT}/external/sdl2")

function(espix_sdl2 target)
    if(NOT EXISTS "${ESPIX_SDL2_DIR}/include/SDL.h")
        message(FATAL_ERROR "espix_sdl2: no SDL2 at ${ESPIX_SDL2_DIR}; tools/fetch-sdl2.py fetches it")
    endif()
    execute_process(COMMAND "${ESPIX_ROOT}/tools/build-sdl2-so.sh" ${ESPIX_TARGET} RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "espix_sdl2: tools/build-sdl2-so.sh ${ESPIX_TARGET} failed")
    endif()
    # The config header is the port's, beside the backends, and SDL_config.h includes it by
    # name: the app needs it on its include path as well as the library build does.
    target_include_directories(${target} PRIVATE
        "${ESPIX_SDL2_DIR}/include" "${ESPIX_ROOT}/user/sdl2")
    target_link_libraries(${target} PRIVATE "${ESPIX_ROOT}/build-sdl2-${ESPIX_TARGET}/libSDL2.so" m)
endfunction()
