#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_flash_partitions.h"
#include "nvs.h"

/* The partitions in the flash's table, read into memory to change there; 0 when it is not one we know. */
size_t table_read(esp_partition_info_t **table);

/* Write it back, if it verifies. False when it did not take. */
bool table_write(void);

/* Give the kernel the slot it asked for; restarts when it did. */
void grow_slot(nvs_handle_t nvs);
