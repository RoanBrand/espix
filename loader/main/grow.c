/*
 * A larger kernel slot: the partitions behind it move up, `/` with its contents.
 *
 * The kernel asks for one (NVS "slot") when an update does not fit. `/` is emptied
 * above its new size and shrunk, by littlefs's own power-safe commits. Then it is
 * copied up from its end down, so it only overwrites what has been copied. NVS "moved"
 * says how far it is: a power cut goes on from there. The partition table comes last.
 * See docs/OTA.md.
 */
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_flash.h"
#include "esp_flash_partitions.h"
#include "esp_log.h"
#include "esp_rom_md5.h"
#include "esp_system.h"

#include "littlefs/lfs.h"

#include "loader.h"

#define TAG    "loader"
#define BLOCK  4096u
#define ALIGN  0x10000u                 /* app partitions', and a fast erase */

typedef struct {
    uint32_t fs;                        /* where `/` is now */
    uint32_t fs_size;                   /* and its size once moved */
    uint32_t shift;
    uint32_t gap, gap_size;             /* partitions between slot and `/`, moved without contents */
} plan_t;

static union {
    uint8_t              raw[ESP_PARTITION_TABLE_MAX_LEN];
    esp_partition_info_t e[ESP_PARTITION_TABLE_MAX_ENTRIES];
} s_table;

/* Turn s_table into the table with a slot of `size`. */
static const char *make_plan(uint32_t size, plan_t *p)
{
    if (esp_flash_read(esp_flash_default_chip, s_table.raw, TABLE_OFFSET, sizeof(s_table)) != ESP_OK) {
        return "cannot read the partition table";
    }

    esp_partition_info_t *slot = NULL, *fs = NULL, *md5 = NULL;
    for (size_t i = 0; i < ESP_PARTITION_TABLE_MAX_ENTRIES && md5 == NULL; i++) {
        esp_partition_info_t *e = &s_table.e[i];
        if (e->magic == ESP_PARTITION_MAGIC_MD5) {
            md5 = e;
        } else if (e->magic != ESP_PARTITION_MAGIC) {
            break;
        } else if (e->type == PART_TYPE_APP && e->subtype == PART_SUBTYPE_OTA_FLAG + 1) {
            slot = e;
        } else if (strncmp((const char *)e->label, "storage", sizeof(e->label)) == 0) {
            fs = e;
        }
    }
    if (slot == NULL || fs == NULL || md5 == NULL) {
        return "the partition table is not one this loader knows";
    }

    const uint32_t end = slot->pos.offset + slot->pos.size;
    p->shift = (size > slot->pos.size) ? size - slot->pos.size : 0;
    if (p->shift == 0) {
        return NULL;
    }
    if (p->shift % ALIGN != 0 || (fs->pos.offset | fs->pos.size) % ALIGN != 0 ||
        fs->pos.offset < end || p->shift >= fs->pos.size / 2) {
        return "the slot asked for does not fit the flash";
    }

    p->fs       = fs->pos.offset;
    p->fs_size  = fs->pos.size - p->shift;
    p->gap      = end + p->shift;
    p->gap_size = fs->pos.offset - end;

    for (esp_partition_info_t *e = s_table.e; e < md5; e++) {
        if (e->pos.offset >= end) {
            e->pos.offset += p->shift;
        }
    }
    fs->pos.size   = p->fs_size;
    slot->pos.size = size;

    md5_context_t ctx;
    esp_rom_md5_init(&ctx);
    esp_rom_md5_update(&ctx, s_table.raw, (uint32_t)((uint8_t *)md5 - s_table.raw));
    esp_rom_md5_final((uint8_t *)md5 + ESP_PARTITION_MD5_OFFSET, &ctx);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Emptying the end of `/`                                             */
/* ------------------------------------------------------------------ */

static lfs_t             s_lfs;
static uint32_t          s_fs;
static lfs_block_t       s_limit;       /* blocks from here on take no writes */
static char              s_path[LFS_NAME_MAX * 2];
static struct lfs_info   s_info;

static int bd_read(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, void *buf, lfs_size_t n)
{
    return esp_flash_read(esp_flash_default_chip, buf, s_fs + b * BLOCK + off, n) == ESP_OK
               ? 0 : LFS_ERR_IO;
}

/* littlefs answers LFS_ERR_CORRUPT by putting the data in another block. */
static int bd_prog(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, const void *buf,
                   lfs_size_t n)
{
    if (b >= s_limit) {
        return LFS_ERR_CORRUPT;
    }
    return esp_flash_write(esp_flash_default_chip, buf, s_fs + b * BLOCK + off, n) == ESP_OK
               ? 0 : LFS_ERR_IO;
}

static int bd_erase(const struct lfs_config *c, lfs_block_t b)
{
    if (b >= s_limit) {
        return LFS_ERR_CORRUPT;
    }
    return esp_flash_erase_region(esp_flash_default_chip, s_fs + b * BLOCK, BLOCK) == ESP_OK
               ? 0 : LFS_ERR_IO;
}

static int bd_sync(const struct lfs_config *c)
{
    return 0;
}

static struct lfs_config s_cfg = {
    .read           = bd_read,
    .prog           = bd_prog,
    .erase          = bd_erase,
    .sync           = bd_sync,
    .read_size      = CONFIG_LITTLEFS_READ_SIZE,
    .prog_size      = CONFIG_LITTLEFS_WRITE_SIZE,
    .block_size     = BLOCK,
    .cache_size     = CONFIG_LITTLEFS_CACHE_SIZE,
    .lookahead_size = CONFIG_LITTLEFS_LOOKAHEAD_SIZE,
    .block_cycles   = CONFIG_LITTLEFS_BLOCK_CYCLES,
};

/*
 * Where in a file its first block above the limit starts, or its size. A file is a
 * list from its last block back: block i > 0 starts with ctz(i) + 1 pointers, the
 * first to block i - 1.
 */
static int first_above(const lfs_file_t *f, lfs_off_t *from)
{
    const uint32_t data = BLOCK - 8;

    *from = f->ctz.size;
    if ((f->flags & LFS_F_INLINE) != 0 || f->ctz.size == 0) {
        return 0;
    }
    uint32_t i = (f->ctz.size - 1) / data;
    if (i > 0) {
        i = (f->ctz.size - 1 - 4 * (__builtin_popcount(i - 1) + 2)) / data;
    }
    for (lfs_block_t b = f->ctz.head;; i--) {
        if (b >= s_limit) {
            *from = (i == 0) ? 0 : data * i + 4 * (__builtin_popcount(i) + __builtin_ctz(i) + 1);
        }
        if (i == 0) {
            return 0;
        }
        const int err = bd_read(&s_cfg, b, 0, &b, sizeof(b));
        if (err != 0) {
            return err;
        }
    }
}

static int clear_file(void)
{
    static lfs_file_t f;
    lfs_off_t from;

    int err = lfs_file_open(&s_lfs, &f, s_path, LFS_O_RDWR);
    if (err != 0) {
        return err;
    }
    const lfs_off_t size = f.ctz.size;
    err = first_above(&f, &from);

    /* The kernel puts its own copy back when it boots. */
    const bool drop = err == 0 && from < size && strncmp(s_path, "/boot/espix-", 12) == 0;

    if (err == 0 && from < size && !drop) {
        /* One byte written over itself: littlefs copies the file from there on. */
        uint8_t byte;
        err = lfs_file_seek(&s_lfs, &f, (lfs_soff_t)from, LFS_SEEK_SET);
        err = (err < 0) ? err : lfs_file_read(&s_lfs, &f, &byte, 1);
        err = (err < 0) ? err : lfs_file_seek(&s_lfs, &f, (lfs_soff_t)from, LFS_SEEK_SET);
        err = (err < 0) ? err : lfs_file_write(&s_lfs, &f, &byte, 1);
        ESP_LOGI(TAG, "moved %s, %u KB", s_path, (unsigned)((size - from) / 1024));
        vTaskDelay(1);
    }
    const int cerr = lfs_file_close(&s_lfs, &f);
    err = (err < 0) ? err : cerr;
    if (err == 0 && drop) {
        ESP_LOGI(TAG, "dropped %s", s_path);
        err = lfs_remove(&s_lfs, s_path);
    }
    return err;
}

/* Every file under s_path. */
static int clear_dir(void)
{
    const size_t len = strlen(s_path);
    lfs_dir_t d;

    int err = lfs_dir_open(&s_lfs, &d, (len > 0) ? s_path : "/");
    if (err != 0) {
        return err;
    }
    while ((err = lfs_dir_read(&s_lfs, &d, &s_info)) > 0) {
        if (strcmp(s_info.name, ".") == 0 || strcmp(s_info.name, "..") == 0) {
            continue;
        }
        if (len + 1 + strlen(s_info.name) >= sizeof(s_path)) {
            err = LFS_ERR_NAMETOOLONG;
            break;
        }
        s_path[len] = '/';
        strcpy(s_path + len + 1, s_info.name);
        err = (s_info.type == LFS_TYPE_DIR) ? clear_dir() : clear_file();
        if (err < 0) {
            break;
        }
        s_path[len] = 0;
    }
    lfs_dir_close(&s_lfs, &d);
    return err;
}

static int above(void *ctx, lfs_block_t b)
{
    return b >= s_limit;
}

static const char *shrink(const plan_t *p)
{
    const char *why = NULL;

    s_fs    = p->fs;
    s_limit = UINT32_MAX;
    s_cfg.compact_thresh = 0;
    if (lfs_mount(&s_lfs, &s_cfg) != 0) {
        return "/ does not mount";
    }
    const lfs_size_t blocks = p->fs_size / BLOCK;
    if (s_lfs.block_count > blocks) {
        s_limit   = blocks;
        s_path[0] = 0;
        int err = clear_dir();

        /* Then the directories: each pass writes the older of a directory's two blocks anew. */
        s_cfg.compact_thresh = 1;
        for (int i = 0; err == 0 && i < 4 && (err = lfs_fs_traverse(&s_lfs, above, NULL)) > 0; i++) {
            err = lfs_fs_gc(&s_lfs);
        }
        if (err == 0) {
            err = lfs_fs_grow(&s_lfs, blocks);
        }
        if (err != 0) {
            ESP_LOGE(TAG, "littlefs %d at %s", err, s_path);
            why = (err == LFS_ERR_NOSPC) ? "/ is too full" : "/ could not be made smaller";
        }
    }
    lfs_unmount(&s_lfs);
    return why;
}

/* ------------------------------------------------------------------ */
/* Moving it                                                           */
/* ------------------------------------------------------------------ */

static bool same(uint32_t a, uint32_t b, uint32_t n, uint8_t *buf)
{
    for (uint32_t off = 0; off < n; off += BLOCK) {
        if (esp_flash_read(esp_flash_default_chip, buf, a + off, BLOCK) != ESP_OK ||
            esp_flash_read(esp_flash_default_chip, buf + BLOCK, b + off, BLOCK) != ESP_OK ||
            memcmp(buf, buf + BLOCK, BLOCK) != 0) {
            return false;
        }
    }
    return true;
}

/* False when the flash reports an error; it may take nothing more until a restart. What it only
 * stores badly, three times over, stays. */
static bool copy(uint32_t from, uint32_t to, uint32_t n, uint8_t *buf)
{
    for (int tries = 0; tries < 3; tries++) {
        if (esp_flash_erase_region(esp_flash_default_chip, to, n) != ESP_OK) {
            return false;
        }
        for (uint32_t off = 0; off < n; off += BLOCK) {
            if (esp_flash_read(esp_flash_default_chip, buf, from + off, BLOCK) != ESP_OK ||
                esp_flash_read(esp_flash_default_chip, buf + BLOCK, from + off, BLOCK) != ESP_OK) {
                return false;
            }
            /* A worn cell that holds a 0 reads as 1 now and then. */
            for (uint32_t i = 0; i < BLOCK; i++) {
                buf[i] &= buf[BLOCK + i];
            }
            if (esp_flash_write(esp_flash_default_chip, buf, to + off, BLOCK) != ESP_OK) {
                return false;
            }
        }
        vTaskDelay(1);
        if (same(from, to, n, buf)) {
            return true;
        }
        ESP_LOGW(TAG, "0x%06x reads back different", (unsigned)to);
    }
    return true;
}

static bool save(nvs_handle_t nvs, uint32_t unit, uint32_t sector, uint32_t tries)
{
    return nvs_set_u32(nvs, "moved", unit << 16 | sector << 8 | tries) == ESP_OK &&
           nvs_commit(nvs) == ESP_OK;
}

/*
 * 64 KB at a time, from the end down. A bad sector stops the flash until a restart, so starts
 * are counted: after two without progress the unit is copied by sector, and after two more the
 * sector is left out. No more, as each try costs its neighbours bits.
 */
static bool move(nvs_handle_t nvs, const plan_t *p, uint32_t moved)
{
    const uint32_t units  = p->fs_size / ALIGN;
    const uint32_t behind = p->shift / ALIGN;
    uint32_t unit = moved >> 16, sector = moved >> 8 & 0xff, tries = (moved & 0xff) + 1;
    uint8_t by_sector[64] = { 0 };              /* a bit a unit; 32 MB at most */
    size_t len = sizeof(by_sector);
    uint8_t *buf = malloc(2 * BLOCK);

    (void)nvs_get_blob(nvs, "by_sector", by_sector, &len);
    if (tries > 2) {
        sector++;
        tries = 1;
    }
    bool ok = buf != NULL && save(nvs, unit, sector, tries);

    for (; ok && unit < units + behind - 1; unit++) {
        const uint32_t from = p->fs + p->fs_size - (unit + 1) * ALIGN;
        const uint32_t to   = from + p->shift;

        if (unit % 8 == 0) {
            ESP_LOGI(TAG, "moving /: %u%%", (unsigned)(unit * 100 / (units + behind)));
        }
        if (unit < units && sector == 0) {
            ok = copy(from, to, ALIGN, buf);
        } else if (unit < units) {
            ESP_LOGW(TAG, "0x%06x by sector, from %u", (unsigned)to, (unsigned)sector - 1);
            by_sector[unit / 8] |= 1 << unit % 8;
            ok = nvs_set_blob(nvs, "by_sector", by_sector, sizeof(by_sector)) == ESP_OK;
            for (; ok && sector <= ALIGN / BLOCK; sector++) {
                const uint32_t off = (sector - 1) * BLOCK;
                ok = copy(from + off, to + off, BLOCK, buf) && save(nvs, unit, sector + 1, 0);
            }
        }
        /* The next one overwrites an earlier unit's original. Its copy read back right, but worn
         * flash loses bits later too. */
        const uint32_t old  = unit + 1 - behind;
        const uint32_t next = to - ALIGN;
        if (ok && sector == 0 && unit + 1 >= behind && !(by_sector[old / 8] & 1 << old % 8) &&
            !same(next, next + p->shift, ALIGN, buf)) {
            ok = copy(next, next + p->shift, ALIGN, buf);
        }
        ok = ok && save(nvs, unit + 1, 0, 0);
        sector = 0;
    }
    free(buf);
    if (ok && p->gap_size != 0) {
        (void)esp_flash_erase_region(esp_flash_default_chip, p->gap, p->gap_size);
    }
    return ok;
}

void grow_slot(nvs_handle_t nvs)
{
    uint32_t want, moved;
    plan_t p = { 0 };

    if (nvs_get_u32(nvs, "slot", &want) != ESP_OK) {
        return;
    }
    bool started = nvs_get_u32(nvs, "moved", &moved) == ESP_OK;
    const char *why = make_plan(want, &p);

    if (why == NULL && p.shift != 0) {
        ESP_LOGW(TAG, "a kernel slot of %u KB: / moves up by %u KB", (unsigned)(want / 1024),
                 (unsigned)(p.shift / 1024));
        if (!started) {
            moved = 0;
            why   = shrink(&p);
            if (why == NULL && !save(nvs, 0, 0, 0)) {
                why = "NVS takes no writes";
            }
        }
        if (why == NULL && move(nvs, &p, moved) && table_write(s_table.raw, sizeof(s_table))) {
            ESP_LOGW(TAG, "/ moved; restarting");
            esp_restart();
        }
        started = started || why == NULL;
    }

    if (started && (why != NULL || p.shift != 0)) {
        /* `/` is between two places: only going on helps. */
        ESP_LOGE(TAG, "the flash failed; going on after a restart");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    if (why != NULL) {
        ESP_LOGE(TAG, "the kernel slot stays as it is: %s", why);
        nvs_set_str(nvs, "slot_err", why);
    }
    nvs_erase_key(nvs, "moved");
    nvs_erase_key(nvs, "by_sector");
    nvs_erase_key(nvs, "slot");
    nvs_commit(nvs);
}
