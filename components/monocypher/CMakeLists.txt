# Monocypher (BSD-2-Clause or CC0-1.0): X25519 and Ed25519 for sshd, and the VPN server's ciphers. mbedTLS
# has no Ed25519, and its X25519 takes 100 ms where this takes a few. tools/fetch-git.py puts it in
# external/, with patches/, and ChaCha20's rounds are ours, in assembly.

set(espix_monocypher "${CMAKE_CURRENT_LIST_DIR}/../../external/monocypher/src")

idf_component_register(
    SRCS
        "${espix_monocypher}/monocypher.c"
        "${espix_monocypher}/optional/monocypher-ed25519.c"
        "chacha20_${CONFIG_IDF_TARGET_ARCH}.S"
    INCLUDE_DIRS
        "${espix_monocypher}"
        "${espix_monocypher}/optional"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-unused-function)
# BLAKE2b is for the signature of a package index (espix_pkg): 18 KB smaller as a loop.
target_compile_definitions(${COMPONENT_LIB} PRIVATE ESPIX_CHACHA20_ROUNDS BLAKE2_NO_UNROLLING)
