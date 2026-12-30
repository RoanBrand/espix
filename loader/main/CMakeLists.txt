idf_component_register(
    SRCS
        "loader_main.c"
        "table.c"
        "grow.c"
        # The kernel's own: unpacking a kernel's file, and checking it.
        "../../components/espix_fs/gz.c"
        "../../components/espix_ota/image.c"
    INCLUDE_DIRS
        "."
    PRIV_INCLUDE_DIRS
        "../../components/espix_fs/include"
        "../../components/espix_kernel/include"
        "../../components/espix_ota/include"
    REQUIRES
        esp_partition
        app_update
        esp_app_format
        bootloader_support
        soc
        mbedtls
        spi_flash
        freertos
        nvs_flash
        joltwallet__littlefs
)

# grow.c mounts littlefs itself, to choose which blocks it may write.
idf_component_get_property(espix_lfs_dir joltwallet__littlefs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${espix_lfs_dir}/src")
set_source_files_properties("grow.c" PROPERTIES COMPILE_DEFINITIONS "LFS_CONFIG=lfs_config.h")
