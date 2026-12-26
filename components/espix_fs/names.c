/*
 * What stat() said of a path, kept until something changes the file: LittleFS walks its
 * directories from the root for every lookup, some 5 ms each, and an open or an exec makes
 * several. A path that is not there is kept too, which a search of $PATH asks for.
 *
 * Whoever changes a file forgets its path once the change is made. A lookup that was under
 * way then is not kept: it began before the last forgetting.
 */
#include <string.h>

#include "freertos/FreeRTOS.h"

#include "esp_heap_caps.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"

#define NAMES    256        /* one entry a slot; two paths that share one take turns */
#define NAME_LEN 80         /* a longer path is not kept */
#define LINK_LEN 48         /* nor a longer target */

typedef struct {
    char        path[NAME_LEN];     /* "" while free */
    int         err;                /* 0, or ENOENT */
    struct stat st;
    char        link[LINK_LEN];     /* a symbolic link's target, "" until it is read */
} name_t;

static name_t      *s_names;
static uint32_t     s_gen;
/* A spinlock, so a process killed in here cannot keep it. */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static name_t *slot_of(const char *path, size_t len)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (uint8_t)path[i]) * 16777619u;
    }
    return &s_names[(h ^ (h >> 16)) % NAMES];
}

void espix_names_init(void)
{
    s_names = heap_caps_calloc(NAMES, sizeof(*s_names), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

bool espix_names_get(const char *path, struct stat *st, int *err, uint32_t *gen)
{
    const size_t len = strlen(path);
    bool hit = false;

    *gen = __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE);
    if (s_names == NULL || len >= NAME_LEN) {
        return false;
    }
    const name_t *const n = slot_of(path, len);
    portENTER_CRITICAL(&s_mux);
    if (strcmp(n->path, path) == 0) {
        *st  = n->st;
        *err = n->err;
        hit  = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return hit;
}

void espix_names_put(const char *path, const struct stat *st, int err, uint32_t gen)
{
    const size_t len = strlen(path);

    if (s_names == NULL || len == 0 || len >= NAME_LEN) {
        return;
    }
    name_t *const n = slot_of(path, len);
    portENTER_CRITICAL(&s_mux);
    if (s_gen == gen) {
        memcpy(n->path, path, len + 1);
        n->err     = err;
        n->link[0] = '\0';
        if (err == 0) {
            n->st = *st;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

bool espix_names_link_get(const char *path, char *target, size_t len, uint32_t *gen)
{
    const size_t n = strlen(path);
    bool hit = false;

    *gen = __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE);
    if (s_names == NULL || n >= NAME_LEN) {
        return false;
    }
    const name_t *const e = slot_of(path, n);
    portENTER_CRITICAL(&s_mux);
    if (strcmp(e->path, path) == 0 && e->link[0] != '\0') {
        hit = strlcpy(target, e->link, len) < len;
    }
    portEXIT_CRITICAL(&s_mux);
    return hit;
}

void espix_names_link_put(const char *path, const char *target, uint32_t gen)
{
    const size_t n = strlen(path);

    if (s_names == NULL || n >= NAME_LEN || strlen(target) >= LINK_LEN) {
        return;
    }
    name_t *const e = slot_of(path, n);
    portENTER_CRITICAL(&s_mux);
    if (s_gen == gen && strcmp(e->path, path) == 0) {
        strlcpy(e->link, target, sizeof(e->link));
    }
    portEXIT_CRITICAL(&s_mux);
}

static void forget(const char *path, size_t len)
{
    name_t *const n = (s_names != NULL && len > 0 && len < NAME_LEN) ? slot_of(path, len) : NULL;

    portENTER_CRITICAL(&s_mux);
    s_gen++;
    if (n != NULL && strncmp(n->path, path, len) == 0 && n->path[len] == '\0') {
        n->path[0] = '\0';
    }
    portEXIT_CRITICAL(&s_mux);
}

void espix_names_forget_file(const char *path)
{
    forget(path, strlen(path));
}

void espix_names_forget(const char *path)
{
    const char *const slash = strrchr(path, '/');

    forget(path, strlen(path));
    if (slash != NULL) {
        forget(path, (slash == path) ? 1 : (size_t)(slash - path));
    }
}

void espix_fs_forget_names(void)
{
    portENTER_CRITICAL(&s_mux);
    s_gen++;
    portEXIT_CRITICAL(&s_mux);
    for (int i = 0; s_names != NULL && i < NAMES; i++) {
        portENTER_CRITICAL(&s_mux);
        s_names[i].path[0] = '\0';
        portEXIT_CRITICAL(&s_mux);
    }
}
