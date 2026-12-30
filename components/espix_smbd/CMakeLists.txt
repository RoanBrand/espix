set(srcs "")
if(CONFIG_ESPIX_SMBD)
    set(srcs "smbd.c" "smbpasswd.c" "wsd.c" "srvsvc.c")
endif()

idf_component_register(
    SRCS
        ${srcs}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "."
    PRIV_REQUIRES
        libsmb2
        mbedtls
        espix_auth
        espix_fs
        espix_kernel
        espix_net
        espix_proc
        esp_event
        esp_netif
        esp_timer
        lwip
)

# md4.h is not among libsmb2's public headers.
set_source_files_properties("smbpasswd.c" PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/../../external/libsmb2/lib")
