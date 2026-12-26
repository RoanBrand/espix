#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "nvs.h"

#define TABLE_OFFSET 0x8000             /* CONFIG_PARTITION_TABLE_OFFSET */

/* Replace the partition table, if the new one verifies. False when it did not take. */
bool table_write(const void *data, size_t len);

/* Give the kernel the slot it asked for; restarts when it did. */
void grow_slot(nvs_handle_t nvs);
