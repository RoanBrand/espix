# Tailscale as a POSIX app: tailscaled, on tailscale-embedded's client and the kernel's own Mbed TLS, and
# tailscale, which asks it. fetch-tailscale.sh pulls the client into third_party/ at configure.
cmake_minimum_required(VERSION 3.22)
project(tailscale C ASM)

if(NOT ESPIX_UAPP)
    message(FATAL_ERROR "configure with -DCMAKE_TOOLCHAIN_FILE=<espix>/cmake/espix-uapp.cmake")
endif()

set(APP "${CMAKE_CURRENT_LIST_DIR}")
execute_process(COMMAND "${APP}/fetch-tailscale.sh" RESULT_VARIABLE rc)
execute_process(COMMAND bash -c "eval \"$('${ESPIX_ROOT}/tools/idf.sh' --env)\" && printf %s \"$IDF_PATH\""
                OUTPUT_VARIABLE IDF)
if(NOT rc EQUAL 0 OR NOT EXISTS "${IDF}/components/mbedtls/mbedtls/tf-psa-crypto")
    message(FATAL_ERROR "no client source, or no ESP-IDF with Mbed TLS 4")
endif()

set(TS "${APP}/third_party/tailscale-embedded")
set(TP "${TS}/third_party")
set(TLS "${IDF}/components/mbedtls/mbedtls")
set(PSA "${TLS}/tf-psa-crypto")

# Let's Encrypt's roots, which Tailscale's own servers and relays use, out of ESP-IDF's list.
file(READ "${IDF}/components/mbedtls/esp_crt_bundle/cacrt_all.pem" pem)
string(REGEX MATCHALL "ISRG Root X[0-9]\n=+\n-----BEGIN CERTIFICATE-----[^-]+-----END CERTIFICATE-----\n" roots "${pem}")
list(LENGTH roots n)
if(n LESS 2)
    message(FATAL_ERROR "ESP-IDF's list has no ISRG Root X1 and X2")
endif()
string(REGEX REPLACE "ISRG Root X[0-9]\n=+\n|;" "" roots "${roots}")
string(REPLACE "\n" "\\n\"\n\"" roots "${roots}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/roots.h" CONTENT "static const char ROOTS_PEM[] =\n\"@roots@\";\n" @ONLY)

file(GLOB CLIENT "${TS}/src/*.c")
list(REMOVE_ITEM CLIENT "${TS}/src/tun.c")
file(GLOB MBEDTLS "${TLS}/library/*.c" "${PSA}/core/*.c" "${PSA}/platform/*.c" "${PSA}/utilities/*.c"
                  "${PSA}/extras/*.c" "${PSA}/drivers/builtin/src/*.c")
file(GLOB ZSTD "${TP}/zstd/lib/common/*.c" "${TP}/zstd/lib/decompress/*.c")

# ChaCha20's rounds, as the kernel has them.
set(ROUNDS "${ESPIX_ROOT}/components/monocypher/chacha20_riscv.S")
if(ESPIX_TARGET STREQUAL "esp32s3")
    set(ROUNDS "${ESPIX_ROOT}/components/monocypher/chacha20_xtensa.S")
endif()

add_executable(tailscaled
    src/tailscaled.c src/tun.c src/doh.c ${CLIENT} "${TS}/platform/net_posix.c" "${TS}/platform/host/platform_host.c"
    ${MBEDTLS} ${ZSTD} "${TP}/monocypher/src/monocypher.c" "${TP}/monocypher/src/optional/monocypher-ed25519.c"
    "${TP}/tweetnacl/src/tweetnacl.c" "${APP}/third_party/cJSON/cJSON.c" ${ROUNDS})
target_include_directories(tailscaled PRIVATE
    src config "${CMAKE_BINARY_DIR}" "${TS}/src" "${APP}/third_party/cJSON" "${TP}/zstd/lib"
    "${TP}/monocypher/src" "${TP}/monocypher/src/optional" "${TP}/tweetnacl/src"
    "${TLS}/include" "${TLS}/library" "${PSA}/include" "${PSA}/core" "${PSA}/dispatch" "${PSA}/extras"
    "${PSA}/platform" "${PSA}/utilities" "${PSA}/drivers/builtin/include" "${PSA}/drivers/builtin/src")
target_compile_definitions(tailscaled PRIVATE
    ESPIX_CHACHA20_ROUNDS ZSTD_DISABLE_ASM=1 TSNET_SYSLOG TSNET_ROOTS_PEM="roots.h"
    MBEDTLS_CONFIG_FILE="ts_tls_config.h" TF_PSA_CRYPTO_CONFIG_FILE="ts_psa_config.h")
target_compile_options(tailscaled PRIVATE -Os)
# Without an MMU a stack does not grow, and checking a server's certificates goes 15 KB deep.
target_link_options(tailscaled PRIVATE -Wl,-z,stack-size=32768)
set_source_files_properties(src/tailscaled.c src/tun.c src/doh.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

# What every packet goes through.
set(FAST src/tun.c "${TS}/platform/net_posix.c" "${TP}/monocypher/src/monocypher.c")
foreach(f crypto wg wgdev allowedips filter magicsock endpoint)
    list(APPEND FAST "${TS}/src/${f}.c")
endforeach()
set_property(SOURCE ${FAST} APPEND PROPERTY COMPILE_OPTIONS -O2)
set_property(SOURCE "${TP}/monocypher/src/monocypher.c" APPEND PROPERTY COMPILE_OPTIONS -O3)

add_executable(tailscale src/tailscale.c)
target_compile_options(tailscale PRIVATE -Os -Wall -Wextra)
