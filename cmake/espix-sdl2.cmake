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

# SDL_mixer for a POSIX app, as /lib/libSDL2_mixer.so.<major>
# (tools/build-sdl2mixer-so.sh): the satellite library SDL games use for sound
# effects and music. It links SDL2, so an app that uses it links both.
set(ESPIX_SDL2MIXER_DIR "${ESPIX_ROOT}/external/sdl2mixer")

function(espix_sdl2_mixer target)
    if(NOT EXISTS "${ESPIX_SDL2MIXER_DIR}/include/SDL_mixer.h")
        message(FATAL_ERROR "espix_sdl2_mixer: no SDL_mixer at ${ESPIX_SDL2MIXER_DIR}; tools/fetch-sdl2mixer.py fetches it")
    endif()
    execute_process(COMMAND "${ESPIX_ROOT}/tools/build-sdl2mixer-so.sh" ${ESPIX_TARGET} RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "espix_sdl2_mixer: tools/build-sdl2mixer-so.sh ${ESPIX_TARGET} failed")
    endif()
    target_include_directories(${target} PRIVATE "${ESPIX_SDL2MIXER_DIR}/include")
    target_link_libraries(${target} PRIVATE
        "${ESPIX_ROOT}/build-sdl2mixer-${ESPIX_TARGET}/libSDL2_mixer.so")
    espix_sdl2(${target})
endfunction()

# SDL_net for a POSIX app, as /lib/libSDL2_net.so.<major>
# (tools/build-sdl2net-so.sh): the satellite library SDL games use for TCP and
# UDP sockets. A thin wrapper over the socket API; it links SDL2.
set(ESPIX_SDL2NET_DIR "${ESPIX_ROOT}/external/sdl2net")

function(espix_sdl2_net target)
    if(NOT EXISTS "${ESPIX_SDL2NET_DIR}/SDL_net.h")
        message(FATAL_ERROR "espix_sdl2_net: no SDL_net at ${ESPIX_SDL2NET_DIR}; tools/fetch-sdl2net.py fetches it")
    endif()
    execute_process(COMMAND "${ESPIX_ROOT}/tools/build-sdl2net-so.sh" ${ESPIX_TARGET} RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "espix_sdl2_net: tools/build-sdl2net-so.sh ${ESPIX_TARGET} failed")
    endif()
    target_include_directories(${target} PRIVATE "${ESPIX_SDL2NET_DIR}")
    target_link_libraries(${target} PRIVATE
        "${ESPIX_ROOT}/build-sdl2net-${ESPIX_TARGET}/libSDL2_net.so")
    espix_sdl2(${target})
endfunction()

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
