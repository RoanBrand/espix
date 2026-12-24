/*
 * The kernel's own programs in /bin.
 *
 * Each has an entry there wherever no file has its name, as a file of overlayfs's lower layer shows through
 * until the upper one has it too: a file put at the same path is used instead, and removing it brings the
 * kernel's back. An entry is 0 bytes long in a listing, as /proc's files are, and reads as a line of help.
 * vfs.c asks here only once the filesystem has said a name is not there; espix_proc runs them.
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"

#define BIN_DIR     "/bin"
#define BIN_DIR_LEN (sizeof(BIN_DIR) - 1)

/* Filled at boot, before anything else reads it, and never changed after. */
static synth_node_t *s_nodes;
static int           s_count;

esp_err_t espix_fs_bin_add(const char *name, espix_fs_bin_text_t text, int32_t key)
{
    if (name == NULL || text == NULL || strchr(name, '/') != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_nodes == NULL) {
        s_nodes = heap_caps_calloc(ESPIX_FS_BIN_MAX, sizeof(*s_nodes), MALLOC_CAP_SPIRAM);
    }
    const size_t len  = BIN_DIR_LEN + 1 + strlen(name) + 1;
    char *const  path = (s_nodes != NULL && s_count < ESPIX_FS_BIN_MAX) ? heap_caps_malloc(len, MALLOC_CAP_SPIRAM)
                                                                        : NULL;
    if (path == NULL) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(path, len, BIN_DIR "/%s", name);
    s_nodes[s_count++] = (synth_node_t){
        .path = path, .kind = SYNTH_TEXT, .mode = S_IFREG | 0755, .gen_key = text, .key = key,
    };
    return ESP_OK;
}

static int index_of(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_nodes[i].path + BIN_DIR_LEN + 1, name) == 0) {
            return i;
        }
    }
    return -1;
}

const synth_node_t *espix_bin_lookup(const char *abs_path)
{
    if (strncmp(abs_path, BIN_DIR "/", BIN_DIR_LEN + 1) != 0) {
        return NULL;
    }
    const int i = index_of(abs_path + BIN_DIR_LEN + 1);
    return (i >= 0) ? &s_nodes[i] : NULL;
}

void espix_bin_stat(const synth_node_t *n, struct stat *st)
{
    espix_synth_stat(n, st);
    st->st_rdev = ESPIX_FS_RDEV_KERNEL;
}

bool espix_fs_is_kernel(const struct stat *st)
{
    return st != NULL && S_ISREG(st->st_mode) && st->st_rdev == ESPIX_FS_RDEV_KERNEL;
}

/* ------------------------------------------------------------------ */
/* Listing: the directory's files, then the names none of them has       */
/* ------------------------------------------------------------------ */

/* A position past the files is this plus the cursor. */
#define TELL_BASE 0x40000000L

struct espix_bin_dir {
    uint8_t       seen[(ESPIX_FS_BIN_MAX + 7) / 8];    /* names a file has */
    bool          files_done;
    int           cursor;
    struct dirent ent;
};

espix_bin_dir_t *espix_bin_dir_open(const char *abs_path)
{
    return (s_count > 0 && strcmp(abs_path, BIN_DIR) == 0)
               ? heap_caps_calloc(1, sizeof(espix_bin_dir_t), MALLOC_CAP_SPIRAM) : NULL;
}

void espix_bin_dir_seen(espix_bin_dir_t *d, const char *name)
{
    const int i = index_of(name);
    if (i >= 0) {
        d->seen[i / 8] |= (uint8_t)(1u << (i % 8));
    }
}

bool espix_bin_dir_files_done(const espix_bin_dir_t *d)
{
    return d->files_done;
}

struct dirent *espix_bin_dir_next(espix_bin_dir_t *d)
{
    d->files_done = true;
    while (d->cursor < s_count) {
        const int i = d->cursor++;
        if ((d->seen[i / 8] & (1u << (i % 8))) == 0) {
            memset(&d->ent, 0, sizeof(d->ent));
            d->ent.d_type = DT_REG;
            strlcpy(d->ent.d_name, s_nodes[i].path + BIN_DIR_LEN + 1, sizeof(d->ent.d_name));
            return &d->ent;
        }
    }
    return NULL;
}

long espix_bin_dir_tell(const espix_bin_dir_t *d)
{
    return d->files_done ? TELL_BASE + d->cursor : -1;
}

bool espix_bin_dir_seek(espix_bin_dir_t *d, long offset)
{
    d->files_done = offset >= TELL_BASE;
    d->cursor     = d->files_done ? (int)(offset - TELL_BASE) : 0;
    if (offset == 0) {
        memset(d->seen, 0, sizeof(d->seen));
    }
    return d->files_done;
}
