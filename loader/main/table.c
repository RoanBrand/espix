/* The partition table: read, checked, and written back with its checksum. */
#include <string.h>

#include "esp_flash.h"
#include "esp_flash_partitions.h"
#include "esp_log.h"
#include "esp_rom_md5.h"

#include "loader.h"

#define TAG          "loader"
#define TABLE_OFFSET 0x8000             /* CONFIG_PARTITION_TABLE_OFFSET */

static union {
    uint8_t              raw[ESP_PARTITION_TABLE_MAX_LEN];
    esp_partition_info_t e[ESP_PARTITION_TABLE_MAX_ENTRIES];
} s_table;
static esp_partition_info_t *s_md5;     /* what follows the last partition */

size_t table_read(esp_partition_info_t **table)
{
    s_md5 = NULL;
    if (esp_flash_read(esp_flash_default_chip, s_table.raw, TABLE_OFFSET, sizeof(s_table)) != ESP_OK) {
        return 0;
    }
    size_t n = 0;
    while (n < ESP_PARTITION_TABLE_MAX_ENTRIES && s_table.e[n].magic == ESP_PARTITION_MAGIC) {
        n++;
    }
    if (n == ESP_PARTITION_TABLE_MAX_ENTRIES || s_table.e[n].magic != ESP_PARTITION_MAGIC_MD5) {
        return 0;
    }
    s_md5  = &s_table.e[n];
    *table = s_table.e;
    return n;
}

bool table_write(void)
{
    static uint8_t back[ESP_PARTITION_TABLE_MAX_LEN];
    int count = 0;
    md5_context_t ctx;

    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, s_table.raw, (uint32_t)((uint8_t *)s_md5 - s_table.raw));
    esp_rom_md5_final((uint8_t *)s_md5 + ESP_PARTITION_MD5_OFFSET, &ctx);

    if (esp_partition_table_verify(s_table.e, true, &count) != ESP_OK) {
        ESP_LOGE(TAG, "refusing to write a partition table that does not verify");
        return false;
    }
    /* Not left half written while there is a try left: without a table nothing boots. */
    for (int tries = 0; tries < 5; tries++) {
        if (esp_flash_erase_region(esp_flash_default_chip, TABLE_OFFSET, 0x1000) == ESP_OK &&
            esp_flash_write(esp_flash_default_chip, s_table.raw, TABLE_OFFSET, sizeof(s_table)) == ESP_OK &&
            esp_flash_read(esp_flash_default_chip, back, TABLE_OFFSET, sizeof(back)) == ESP_OK &&
            memcmp(back, s_table.raw, sizeof(back)) == 0) {
            return true;
        }
    }
    ESP_LOGE(TAG, "the partition table did not take");
    return false;
}
