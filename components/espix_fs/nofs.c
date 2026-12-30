/* The disk filesystems a build leaves out: nothing of theirs is mounted. */
#include "sdkconfig.h"

#include "espix_fs.h"

#if !CONFIG_ESPIX_FS_FAT
esp_err_t espix_fs_mount_fat(const espix_fs_mount_t *m, esp_blockdev_handle_t dev)
{
    (void)m;
    (void)dev;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t espix_fs_unmount_fat(const char *path)
{
    (void)path;
    return ESP_ERR_NOT_FOUND;
}

esp_err_t espix_fs_stat_fat(const char *path, uint64_t *total, uint64_t *free_bytes)
{
    (void)path;
    (void)total;
    (void)free_bytes;
    return ESP_ERR_NOT_FOUND;
}
#endif

#if !CONFIG_ESPIX_FS_EXT4
esp_err_t espix_fs_stat_ext(const char *path, uint64_t *total, uint64_t *free_bytes)
{
    (void)path;
    (void)total;
    (void)free_bytes;
    return ESP_ERR_NOT_FOUND;
}
#endif
