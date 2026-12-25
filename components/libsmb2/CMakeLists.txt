# The ESP-IDF component for the libsmb2 that tools/fetch-git.py puts in external/libsmb2.
#
# Upstream has ESP-IDF glue of its own, which this replaces for two things: gethostname(), which
# comes from espix_net here, and _U_, which does not survive as a definition (espix_libsmb2.h).

set(espix_libsmb2 "${CMAKE_CURRENT_LIST_DIR}/../../external/libsmb2")
include("${espix_libsmb2}/lib/sources.cmake")
set(espix_libsmb2_abs "")
foreach(src ${SMB2_CORE_SOURCES})
    list(APPEND espix_libsmb2_abs "${espix_libsmb2}/lib/${src}")
endforeach()

idf_component_register(
    SRCS ${espix_libsmb2_abs}
    INCLUDE_DIRS
        "${espix_libsmb2}/include"
        "${espix_libsmb2}/include/smb2"
    PRIV_INCLUDE_DIRS
        "${espix_libsmb2}/lib"
        "${espix_libsmb2}/include/esp"
    REQUIRES lwip
    # espix_net exports the one C library symbol upstream wants that nothing
    # here provides: gethostname(), which smb2_serve_port() calls. See abi.c.
    PRIV_REQUIRES espix_net esp_wifi
)

# HAVE_CONFIG_H is what makes the sources include include/esp/config.h instead
# of expecting a configure step, and _U_ is the unused-argument marker upstream's
# Makefiles pass.
#
# The NEED_ macros pick compat.c's fallbacks rather than leaving the linker to
# find the function in a C library that does not have it. NEED_READV and
# NEED_WRITEV are here because they are needed, not optional: ESP-IDF's
# lwipopts.h sets LWIP_POSIX_SOCKETS_IO_NAMES 0, so lwip/sockets.h defines no
# readv/writev macros, this platform's C library implements neither, and
# socket.c calls both directly. Without these two the link fails in
# smb2_readv_from_socket() and smb2_write_to_socket(); with them compat.c
# supplies both. (gethostname(), the third such gap, is espix_net's exported
# symbol, which is what PRIV_REQUIRES espix_net above is for.)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    HAVE_CONFIG_H
    NEED_GETLOGIN_R
    NEED_RANDOM
    NEED_SRANDOM
    NEED_READV
    NEED_WRITEV
)

# _U_ cannot be a definition here; see espix_libsmb2.h for why. The path is
# joined to the flag so the command line carries no separate argument, the same
# way cmake/offt64.cmake force-includes cmake/offt64.h.
target_compile_options(${COMPONENT_LIB} PRIVATE
    "-include${CMAKE_CURRENT_LIST_DIR}/espix_libsmb2.h"
)
# Upstream falls through two cases without saying so (init.c, libsmb2.c) and
# compares an unsigned to < 0 (spnego-wrapper.c), which the firmware's -Werror
# would refuse. Only here, so it still applies to espix's own sources.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=implicit-fallthrough
    -Wno-error=type-limits
)
