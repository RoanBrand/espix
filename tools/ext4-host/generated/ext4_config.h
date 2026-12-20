/* espix's lwext4 configuration (sdkconfig.esp32s31), for a host build. */
#ifndef ESP_LWEXT4_GENERATED_CONFIG_H_
#define ESP_LWEXT4_GENERATED_CONFIG_H_

#define CONFIG_EXT_FEATURE_SET_LVL 4
#define CONFIG_JOURNALING_ENABLE 1
#define CONFIG_XATTR_ENABLE 0
#define CONFIG_EXTENTS_ENABLE 1
#define CONFIG_HAVE_OWN_ERRNO 0
#define CONFIG_DEBUG_PRINTF 0
#define CONFIG_DEBUG_ASSERT 1
#define CONFIG_HAVE_OWN_ASSERT 0
#define CONFIG_BLOCK_DEV_ENABLE_STATS 1
#ifndef CONFIG_BLOCK_DEV_CACHE_SIZE
#define CONFIG_BLOCK_DEV_CACHE_SIZE 8
#endif
#define CONFIG_EXT4_MAX_BLOCKDEV_NAME 32
#define CONFIG_EXT4_BLOCKDEVS_COUNT 2
#define CONFIG_EXT4_MAX_MP_NAME 32
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 2
#define CONFIG_HAVE_OWN_OFLAGS 0
#define CONFIG_MAX_TRUNCATE_SIZE 16777216
#define CONFIG_UNALIGNED_ACCESS 0

#include <stddef.h>
void *ext4_user_malloc(size_t size);
void *ext4_user_calloc(size_t count, size_t size);
void *ext4_user_realloc(void *ptr, size_t size);
void ext4_user_free(void *ptr);
#define CONFIG_USE_USER_MALLOC 1

#endif
