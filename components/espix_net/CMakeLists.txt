# USB-NCM is a compile-time choice, and the point of it is what gets left out.
#
# The source is conditional; the requirement is not, and that asymmetry is
# forced rather than sloppy. IDF evaluates a component's CMakeLists twice: an
# early expansion that resolves REQUIRES/PRIV_REQUIRES, where CONFIG_ values do
# not exist yet, and a full pass where they do. Making the requirement
# conditional therefore drops it during early expansion and the build fails on
# a missing tinyusb.h while happily compiling usb_ncm.c.
#
# Leaving the requirement unconditional costs nothing: with the option off,
# usb_ncm.c is not built, nothing calls tinyusb_driver_install(), and
# --gc-sections drops the stack from the image.
set(espix_net_srcs "net.c" "wifi.c" "bridge.c" "fetch.c" "appdata.c"
        "redact.c" "resolv.c" "wg_cipher.c" "abi.c" "linux_if.c" "rtnl.c" "tun.c")
if(CONFIG_ESPIX_USB_NCM_ENABLED)
    list(APPEND espix_net_srcs "usb_ncm.c")
endif()
if(CONFIG_ESPIX_ETH_ENABLED)
    list(APPEND espix_net_srcs "eth.c")
endif()
if(CONFIG_ESPIX_MDNS)
    list(APPEND espix_net_srcs "mdns.c")
endif()
list(APPEND espix_net_srcs "vpn/vpn.c")
if(CONFIG_ESPIX_THREAD)
    list(APPEND espix_net_srcs "thread/espix_thread.c")
endif()

idf_component_register(
    SRCS
        ${espix_net_srcs}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "priv_include"
        # ifaddrs.h and net/if.h, the same headers the apps on both sides see.
        "../../user/include/common"
    REQUIRES
        esp_common
    PRIV_REQUIRES
        espix_kernel
        # abi.c wraps lwip_send/sendto to raise SIGPIPE on the app's process.
        espix_proc
        espix_fs
        # fetch.c: a certificate's dates mean something once the clock is set.
        espix_time
        esp_netif
        esp_wifi
        esp_eth
        esp_event
        esp_timer
        esp_hw_support
        nvs_flash
        lwip
        freertos
        esp_http_client
        mbedtls
        espressif__elf_loader
        espressif__esp_tinyusb
        espressif__mdns
        fugo101__wireguard_lwip
        monocypher
        # Thread: the whole stack lives in IDF's openthread component. Required
        # unconditionally, even when ESPIX_THREAD is off: IDF resolves
        # REQUIRES in an early pass where CONFIG_ values do not exist yet, so a
        # conditional requirement would vanish there (see the NCM note above).
        openthread
        esp_coex
)

# wg_cipher.c has the VPN server's ciphers.
foreach(f chacha20poly1305_encrypt chacha20poly1305_decrypt xchacha20poly1305_encrypt xchacha20poly1305_decrypt x25519)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${f}")
endforeach()

# A UDP flow through NAT is kept as long as Linux keeps it, not two seconds: calls and QUIC pause for longer.
idf_component_get_property(lwip_lib lwip COMPONENT_LIB)
target_compile_definitions(${lwip_lib} PRIVATE IP_NAPT_TIMEOUT_MS_UDP=30000)

# linux_if.c counts what lwIP and the drivers hand each other.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_netif_receive" "-Wl,--wrap=esp_netif_transmit"
                    "-Wl,--wrap=esp_netif_transmit_wrap")
