# Monocypher (BSD-2-Clause or CC0-1.0): X25519 and Ed25519 for sshd. mbedTLS has no Ed25519, and
# its X25519 takes 100 ms where this takes a few. tools/fetch-git.py puts it in external/.

set(espix_monocypher "${CMAKE_CURRENT_LIST_DIR}/../../external/monocypher/src")

idf_component_register(
    SRCS
        "${espix_monocypher}/monocypher.c"
        "${espix_monocypher}/optional/monocypher-ed25519.c"
    INCLUDE_DIRS
        "${espix_monocypher}"
        "${espix_monocypher}/optional"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
