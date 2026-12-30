/* An app's .note.espix; and on the S3, /lib/libc.so and the other libraries apps name: one copy each, kept LINGER_MS after the last. */
/* On the S31 a U-mode app's libraries are the dynamic linker's (umode_dl.c). */

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <sys/lock.h>

#include "esp_attr.h"
#include "esp_elf.h"
#include "esp_heap_caps.h"

#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_proc_priv.h"

#define TAG        "libc"
#define LIBC_PATH  "/lib/libc.so"
#define LINGER_MS  30000

#define SHT_NOTE_  7
#define NOTE_ESPIX 1        /* espix's own: the app ABI and the libc build */
#define NOTE_GNU_ID 3       /* NT_GNU_BUILD_ID */


static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* The descriptor of the first note of `owner` and `type` in a note section's bytes. */
static const uint8_t *note_find(const uint8_t *p, size_t len, const char *owner, uint32_t type,
                                uint32_t *desc_len)
{
    const size_t olen = strlen(owner) + 1;
    while (len >= 12) {
        const uint32_t namesz = rd32(p), descsz = rd32(p + 4), t = rd32(p + 8);
        const size_t name_pad = (namesz + 3) & ~3u, desc_pad = (descsz + 3) & ~3u;
        if (name_pad > len - 12 || desc_pad > len - 12 - name_pad) {
            return NULL;
        }
        if (t == type && namesz == olen && memcmp(p + 12, owner, olen) == 0) {
            *desc_len = descsz;
            return p + 12 + name_pad;
        }
        p   += 12 + name_pad + desc_pad;
        len -= 12 + name_pad + desc_pad;
    }
    return NULL;
}

int espix_app_abi(const uint8_t *img, size_t len, uint8_t libc_id[ESPIX_LIBC_ID_LEN])
{
    if (len < 52) {
        return 0;
    }
    const uint32_t shoff = rd32(img + 0x20);
    const uint16_t shentsize = rd16(img + 0x2E), shnum = rd16(img + 0x30);
    if (shentsize < 40 || shoff > len || (size_t)shnum * shentsize > len - shoff) {
        return 0;
    }
    for (uint16_t i = 0; i < shnum; i++) {
        const uint8_t *const sh = img + shoff + (size_t)i * shentsize;
        const uint32_t off = rd32(sh + 16), size = rd32(sh + 20);
        if (rd32(sh + 4) != SHT_NOTE_ || off > len || size > len - off) {
            continue;
        }
        uint32_t dlen = 0;
        const uint8_t *const d = note_find(img + off, size, "espix", NOTE_ESPIX, &dlen);
        if (d != NULL && dlen == 4 + ESPIX_LIBC_ID_LEN) {
            memcpy(libc_id, d + 4, ESPIX_LIBC_ID_LEN);
            return (int)rd32(d);
        }
    }
    return 0;
}

const char *espix_abi_refusal(int abi)
{
    if (abi == ESPIX_ABI_VERSION) {
        return NULL;
    }
    return (abi == 0) ? "not an espix app: build it with espix-cc, or include cmake/espix-app.cmake"
         : (abi < ESPIX_ABI_VERSION) ? "built for an older espix: rebuild it"
         : "built for a newer espix than this kernel";
}

#if CONFIG_ESPIX_UMODE

void espix_libc_init(void)
{
}

void espix_libc_app_init(espix_proc_slot_t *slot)
{
    (void)slot;
}

const char *espix_libc_acquire(espix_proc_slot_t *slot, const uint8_t id[ESPIX_LIBC_ID_LEN])
{
    (void)slot;
    (void)id;
    return LIBC_PATH ": on this chip it serves U-mode apps only";
}

void espix_libc_release(espix_proc_slot_t *slot)
{
    (void)slot;
}

uintptr_t espix_libc_resolve(const char *name, uintptr_t (*kernel)(const char *name))
{
    return kernel(name);
}

#else

#if !CONFIG_ESPIX_LIBC_BUILTIN
static SemaphoreHandle_t s_lock;
#endif

/* What an app's libc calls in the kernel beyond the rest of the app ABI: errno and its locks (below), and libgcc. */
extern void __ashldi3(void), __ashrdi3(void), __lshrdi3(void), __umoddi3(void), __ffsdi2(void),
            __fixdfdi(void), __fixunsdfdi(void), __fixsfdi(void), __fixunssfdi(void), __floatdisf(void),
            __floatundisf(void), __floatundidf(void), __nedf2(void);
extern _Complex double __muldc3(double, double, double, double);
extern _Complex float  __mulsc3(float, float, float, float);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
extern void __ieee754_sqrtf(void), __xtensa_libgcc_window_spill(void);
/* By another name: the compiler lets its own only be called. */
extern void swap_8(void) __asm__("__atomic_compare_exchange_8");
#if CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND
extern void swap_1(void) __asm__("__atomic_compare_exchange_1"), swap_2(void) __asm__("__atomic_compare_exchange_2"),
            swap_4(void) __asm__("__atomic_compare_exchange_4");
#else
/* IDF's are for PSRAM, where the chip's own instruction does not hold; in internal RAM it does. */
#define SWAP(n, type)                                                                                   \
    static bool swap_##n(volatile void *p, void *expected, type desired, bool weak, int ok, int failed) \
    {                                                                                                   \
        (void)weak, (void)ok, (void)failed;                                                             \
        return __atomic_compare_exchange_n((volatile type *)p, (type *)expected, desired, false,        \
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                         \
    }
SWAP(1, uint8_t)
SWAP(2, uint16_t)
SWAP(4, uint32_t)
#endif
#endif

/* The calling thread's errno: the kernel's picolibc keeps it thread-local, and an app reaches it through this call. */
static int *app_errno(void)
{
    return &errno;
}

/* exit()'s destructors, for an app whose own libc calls __libc_fini_array (libespix). */
static void espix_app_fini(void)
{
    espix_proc_app_fini(espix_proc_self());
}

/*
 * An app's libc locks. Each is a mutex of its process, freed with it, so a process
 * ended while holding one stops no other. The libc-wide lock an app names is a
 * stand-in for its own process's.
 */
struct espix_libc_lock {
    struct espix_libc_lock *next;
    StaticSemaphore_t       sem;
};

static portMUX_TYPE   s_locks_mux = portMUX_INITIALIZER_UNLOCKED;
static struct __lock  s_app_libc_lock;
static SemaphoreHandle_t s_stray;       /* the libc-wide lock for a caller with none of its own */

static struct espix_libc_lock *lock_new(espix_proc_app_t *app, bool recursive)
{
    struct espix_libc_lock *const l = heap_caps_malloc(sizeof(*l), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (l == NULL) {
        return NULL;
    }
    if (recursive) {
        xSemaphoreCreateRecursiveMutexStatic(&l->sem);
    } else {
        xSemaphoreCreateMutexStatic(&l->sem);
    }
    portENTER_CRITICAL(&s_locks_mux);
    l->next = app->libc_locks;
    app->libc_locks = l;
    portEXIT_CRITICAL(&s_locks_mux);
    return l;
}

static void locks_free(espix_proc_app_t *app)
{
    portENTER_CRITICAL(&s_locks_mux);
    struct espix_libc_lock *l = app->libc_locks;
    app->libc_locks = NULL;
    app->libc_mutex = NULL;
    portEXIT_CRITICAL(&s_locks_mux);
    while (l != NULL) {
        struct espix_libc_lock *const next = l->next;
        vSemaphoreDelete((SemaphoreHandle_t)&l->sem);
        free(l);
        l = next;
    }
}

/* The app whose memory the caller runs on, which its libc's locks and its libraries' data go with. */
static espix_proc_app_t *self_app(void)
{
    espix_proc_slot_t *const self = espix_proc_mm_self();
    return self != NULL ? self->app : NULL;
}

static SemaphoreHandle_t lock_of(_LOCK_T lock)
{
    if (lock != (_LOCK_T)&s_app_libc_lock) {
        return (SemaphoreHandle_t)lock;
    }
    espix_proc_app_t *const app = self_app();
    return app != NULL && app->libc_mutex != NULL ? (SemaphoreHandle_t)&app->libc_mutex->sem : s_stray;
}

static void lock_init(_LOCK_T *lock, bool recursive)
{
    espix_proc_app_t *const app = self_app();
    struct espix_libc_lock *const l = app != NULL ? lock_new(app, recursive) : NULL;
    *lock = l != NULL ? (_LOCK_T)&l->sem : NULL;
}

static void app_lock_init(_LOCK_T *lock)           { lock_init(lock, false); }
static void app_lock_init_recursive(_LOCK_T *lock) { lock_init(lock, true); }

static void app_lock_close(_LOCK_T lock)
{
    espix_proc_app_t *const app = self_app();
    if (lock == NULL || lock == (_LOCK_T)&s_app_libc_lock || app == NULL) {
        return;
    }
    struct espix_libc_lock *found = NULL;
    portENTER_CRITICAL(&s_locks_mux);
    for (struct espix_libc_lock **p = &app->libc_locks; *p != NULL; p = &(*p)->next) {
        if ((_LOCK_T)&(*p)->sem == lock) {
            found = *p;
            *p = found->next;
            break;
        }
    }
    portEXIT_CRITICAL(&s_locks_mux);
    if (found != NULL) {
        vSemaphoreDelete((SemaphoreHandle_t)&found->sem);
        free(found);
    }
}

/* A NULL lock is one that could not be made: the app runs unlocked rather than the kernel asserting. */
static void app_lock_acquire(_LOCK_T lock)
{
    SemaphoreHandle_t const s = lock_of(lock);
    if (s != NULL) {
        xSemaphoreTake(s, portMAX_DELAY);
    }
}

static void app_lock_release(_LOCK_T lock)
{
    SemaphoreHandle_t const s = lock_of(lock);
    if (s != NULL) {
        xSemaphoreGive(s);
    }
}

static void app_lock_acquire_recursive(_LOCK_T lock)
{
    SemaphoreHandle_t const s = lock_of(lock);
    if (s != NULL) {
        xSemaphoreTakeRecursive(s, portMAX_DELAY);
    }
}

static void app_lock_release_recursive(_LOCK_T lock)
{
    SemaphoreHandle_t const s = lock_of(lock);
    if (s != NULL) {
        xSemaphoreGiveRecursive(s);
    }
}

void *espix_proc_libdata(const void *key, size_t size);

static const struct esp_elfsym s_libc_hooks[] = {
    ESP_ELFSYM_EXPORT(espix_app_fini),
    ESP_ELFSYM_EXPORT(espix_proc_libdata),
    ESP_ELFSYM_EXPORT_NAMED("__errno", app_errno),
    ESP_ELFSYM_EXPORT_NAMED("__espix_tid", espix_app_tid),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_init", app_lock_init),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_init_recursive", app_lock_init_recursive),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_close", app_lock_close),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_close_recursive", app_lock_close),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_acquire", app_lock_acquire),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_acquire_recursive", app_lock_acquire_recursive),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_release", app_lock_release),
    ESP_ELFSYM_EXPORT_NAMED("__retarget_lock_release_recursive", app_lock_release_recursive),
    ESP_ELFSYM_EXPORT_NAMED("__lock___libc_recursive_mutex", s_app_libc_lock),
    ESP_ELFSYM_EXPORT(__ashldi3),
    ESP_ELFSYM_EXPORT(__ashrdi3),
    ESP_ELFSYM_EXPORT(__lshrdi3),
    ESP_ELFSYM_EXPORT(__umoddi3),
    ESP_ELFSYM_EXPORT(__ffsdi2),
    /* Every 64-bit integer conversion, which an app's own code reaches for as much as libc's. */
    ESP_ELFSYM_EXPORT(__fixdfdi),
    ESP_ELFSYM_EXPORT(__fixunsdfdi),
    ESP_ELFSYM_EXPORT(__fixsfdi),
    ESP_ELFSYM_EXPORT(__fixunssfdi),
    ESP_ELFSYM_EXPORT(__floatdisf),
    ESP_ELFSYM_EXPORT(__floatundisf),
    ESP_ELFSYM_EXPORT(__floatundidf),
    ESP_ELFSYM_EXPORT(__nedf2),
    ESP_ELFSYM_EXPORT(__muldc3),
    ESP_ELFSYM_EXPORT(__mulsc3),
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    ESP_ELFSYM_EXPORT(__ieee754_sqrtf),
    ESP_ELFSYM_EXPORT(__xtensa_libgcc_window_spill),
    /* An app has no atomic instructions of its own: they do not hold in PSRAM. */
    ESP_ELFSYM_EXPORT_NAMED("__atomic_compare_exchange_1", swap_1),
    ESP_ELFSYM_EXPORT_NAMED("__atomic_compare_exchange_2", swap_2),
    ESP_ELFSYM_EXPORT_NAMED("__atomic_compare_exchange_4", swap_4),
    ESP_ELFSYM_EXPORT_NAMED("__atomic_compare_exchange_8", swap_8),
#endif
    ESP_ELFSYM_END
};

/*
 * A library's data for the calling process, without an MMU: one block per library, keyed by an
 * address in it, zeroed and allocated in the process's arena, so it goes with the process.
 */
struct espix_libdata {
    struct espix_libdata *next;
    const void           *key;
};

static portMUX_TYPE s_libdata_mux = portMUX_INITIALIZER_UNLOCKED;

void *espix_proc_libdata(const void *key, size_t size)
{
    espix_proc_app_t *const app = self_app();
    if (app == NULL) {
        return NULL;
    }
    for (struct espix_libdata *d = app->libdata; d != NULL; d = d->next) {
        if (d->key == key) {
            return d + 1;
        }
    }
    struct espix_libdata *const d = espix_abi_calloc(1, sizeof(*d) + size);
    if (d == NULL) {
        return NULL;
    }
    d->key = key;
    portENTER_CRITICAL(&s_libdata_mux);
    struct espix_libdata *have = app->libdata;
    while (have != NULL && have->key != key) {
        have = have->next;
    }
    if (have == NULL) {
        d->next = app->libdata;
        app->libdata = d;
    }
    portEXIT_CRITICAL(&s_libdata_mux);
    if (have != NULL) {
        espix_abi_free(d);      /* another thread of the process made it first */
        return have + 1;
    }
    return d + 1;
}

void espix_libc_init(void)
{
#if !CONFIG_ESPIX_LIBC_BUILTIN
    s_lock = xSemaphoreCreateMutex();
#endif
    s_stray = xSemaphoreCreateRecursiveMutex();
    if (esp_elf_register_symbol(s_libc_hooks) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "libc.so's kernel names not published");
    }
}

void espix_libc_app_init(espix_proc_slot_t *slot)
{
    slot->app->libc_mutex = lock_new(slot->app, true);
}

#if CONFIG_ESPIX_LIBC_BUILTIN
/*
 * The library is in the kernel's image (tools/build-libc.sh): its names, sorted, and which build
 * it is. The names it asks an app's process for are given their own, beside the kernel's libc.
 */
typedef struct {
    const char *name;
    uintptr_t   addr;
} builtin_t;
extern const builtin_t espix_libc_builtin[], espix_libc_builtin_end[];
extern const uint8_t   espix_libc_builtin_id[ESPIX_LIBC_ID_LEN];

int *applibc___errno(void) __attribute__((alias("app_errno")));
void applibc___retarget_lock_init_recursive(_LOCK_T *lock) __attribute__((alias("app_lock_init_recursive")));
void applibc___retarget_lock_acquire_recursive(_LOCK_T lock) __attribute__((alias("app_lock_acquire_recursive")));
void applibc___retarget_lock_release_recursive(_LOCK_T lock) __attribute__((alias("app_lock_release_recursive")));
extern struct __lock applibc___lock___libc_recursive_mutex __attribute__((alias("s_app_libc_lock")));

const char *espix_libc_acquire(espix_proc_slot_t *slot, const uint8_t id[ESPIX_LIBC_ID_LEN])
{
    (void)slot;
    return (memcmp(espix_libc_builtin_id, id, ESPIX_LIBC_ID_LEN) != 0)
        ? "the libc in this kernel is a different build from the one this app was linked against" : NULL;
}

void espix_libc_release(espix_proc_slot_t *slot)
{
    if (slot->app != NULL) {
        locks_free(slot->app);
        slot->app->libdata = NULL;      /* in its arena, which goes with the image */
    }
}

static int by_name(const void *key, const void *entry)
{
    return strcmp(key, ((const builtin_t *)entry)->name);
}

uintptr_t espix_libc_resolve(const char *name, uintptr_t (*kernel)(const char *name))
{
    const builtin_t *const b = bsearch(name, espix_libc_builtin, (size_t)(espix_libc_builtin_end - espix_libc_builtin),
                                       sizeof(*b), by_name);
    return (b != NULL) ? b->addr : kernel(name);
}

#else

static bool              s_loaded;
static uint8_t           s_id[ESPIX_LIBC_ID_LEN];
static bool              s_lingering;
static esp_elf_t         s_elf;
static esp_symtab_t     *s_more;        /* what the loader's table leaves out: data, and weak functions */
static unsigned          s_more_num;
static unsigned          s_refs;

/* libc.so's build ID, read from the file's note sections alone. */
static bool file_build_id(FILE *f, uint8_t id[ESPIX_LIBC_ID_LEN])
{
    uint8_t eh[52], sh[40], notes[64];
    if (fread(eh, 1, sizeof(eh), f) != sizeof(eh) || memcmp(eh, "\177ELF", 4) != 0) {
        return false;
    }
    const uint32_t shoff = rd32(eh + 0x20);
    const uint16_t shentsize = rd16(eh + 0x2E), shnum = rd16(eh + 0x30);
    for (uint16_t i = 0; i < shnum && shentsize >= sizeof(sh); i++) {
        if (fseek(f, (long)(shoff + (uint32_t)i * shentsize), SEEK_SET) != 0 ||
            fread(sh, 1, sizeof(sh), f) != sizeof(sh) || rd32(sh + 4) != SHT_NOTE_) {
            continue;
        }
        const uint32_t size = rd32(sh + 20);
        if (size > sizeof(notes) || fseek(f, (long)rd32(sh + 16), SEEK_SET) != 0 ||
            fread(notes, 1, size, f) != size) {
            continue;
        }
        uint32_t dlen = 0;
        const uint8_t *const d = note_find(notes, size, "GNU", NOTE_GNU_ID, &dlen);
        if (d != NULL && dlen == ESPIX_LIBC_ID_LEN) {
            memcpy(id, d, ESPIX_LIBC_ID_LEN);
            return true;
        }
    }
    return false;
}

/* The loader's table holds global functions only; add a library's data and weak functions from its .dynsym. */
static bool more_symbols(const esp_elf_t *elf, const uint8_t *img, size_t len, esp_symtab_t **out, unsigned *num)
{
    const uint32_t shoff = rd32(img + 0x20);
    const uint16_t shentsize = rd16(img + 0x2E), shnum = rd16(img + 0x30);
    if (shentsize < 40 || shoff > len || (size_t)shnum * shentsize > len - shoff) {
        return false;
    }
    for (uint16_t i = 0; i < shnum; i++) {
        const uint8_t *const sh = img + shoff + (size_t)i * shentsize;
        if (rd32(sh + 4) != 11 /* SHT_DYNSYM */) {
            continue;
        }
        const uint32_t off = rd32(sh + 16), size = rd32(sh + 20), link = rd32(sh + 24);
        const uint8_t *const strsh = img + shoff + (size_t)link * shentsize;
        const uint32_t stroff = rd32(strsh + 16), strsize = rd32(strsh + 20);
        if (link >= shnum || off > len || size > len - off || stroff > len || strsize > len - stroff) {
            return false;
        }
        /* A weak function's executable address is a global one's, moved by their distance in .text. */
        uintptr_t ref_addr = 0;
        uint32_t  ref_value = 0;
        esp_symtab_t *const more = calloc(size / 16, sizeof(*more));
        if (more == NULL) {
            return false;
        }
        *out = more;
        *num = 0;
        for (uint32_t k = 0; k < 2; k++) {
            for (uint32_t at = off; at + 16 <= off + size; at += 16) {
                const uint8_t *const sym = img + at;
                const uint32_t name = rd32(sym), value = rd32(sym + 4);
                const uint8_t bind = sym[12] >> 4, type = sym[12] & 0xf;
                const uint16_t shndx = rd16(sym + 14);
                if (shndx == 0 || name >= strsize || (bind != 1 && bind != 2)) {
                    continue;
                }
                const char *const nm = (const char *)img + stroff + name;
                if (k == 0) {
                    /* Pass one: a global function the loader knows, as the reference. */
                    if (ref_addr == 0 && bind == 1 && type == 2) {
                        for (uint16_t j = 0; j < elf->num; j++) {
                            if (strcmp(elf->symtab[j].name, nm) == 0) {
                                ref_addr  = (uintptr_t)elf->symtab[j].addr;
                                ref_value = value;
                                break;
                            }
                        }
                    }
                    continue;
                }
                if (bind == 1 && type == 2) {
                    continue;                       /* the loader's own */
                }
                const uintptr_t addr = (type == 2) ? ref_addr + (value - ref_value)
                                                   : esp_elf_map_sym((esp_elf_t *)elf, value);
                char *const copy = strdup(nm);
                if (addr == 0 || (type == 2 && ref_addr == 0) || copy == NULL) {
                    free(copy);
                    continue;
                }
                more[*num].name = copy;
                more[*num].addr = (void *)addr;
                (*num)++;
            }
        }
        return true;
    }
    return false;
}

static void more_free(esp_symtab_t **more, unsigned *num)
{
    for (unsigned i = 0; i < *num; i++) {
        free((*more)[i].name);
    }
    free(*more);
    *more = NULL;
    *num  = 0;
}

/* name in a loaded library's table or the names more_symbols() added, or 0. */
static uintptr_t lib_lookup(const esp_elf_t *elf, const esp_symtab_t *more, unsigned more_num, const char *name)
{
    for (uint16_t i = 0; i < elf->num; i++) {
        if (strcmp(elf->symtab[i].name, name) == 0) {
            return (uintptr_t)elf->symtab[i].addr;
        }
    }
    for (unsigned i = 0; i < more_num; i++) {
        if (strcmp(more[i].name, name) == 0) {
            return (uintptr_t)more[i].addr;
        }
    }
    return 0;
}

/* Read, check and load the file, with s_lock held. NULL, or why it could not be had. */
static const char *load(const uint8_t id[ESPIX_LIBC_ID_LEN])
{
    FILE *const f = fopen(LIBC_PATH, "rb");
    if (f == NULL) {
        return LIBC_PATH ": cannot open it";
    }
    const bool have = file_build_id(f, s_id);
    long size = -1;
    if (have && fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
    }
    uint8_t *const buf = (size > 0) ? espix_malloc((size_t)size) : NULL;
    const bool read = buf != NULL && fseek(f, 0, SEEK_SET) == 0 && fread(buf, 1, (size_t)size, f) == (size_t)size;
    fclose(f);

    const char *why = NULL;
    if (!have) {
        why = LIBC_PATH ": it has no build ID";
    } else if (memcmp(s_id, id, ESPIX_LIBC_ID_LEN) != 0) {
        why = LIBC_PATH ": a different build from the one this app was linked against";
    } else if (!read) {
        why = LIBC_PATH ": cannot read it";
    } else {
        if (esp_elf_init(&s_elf) != 0 || esp_elf_relocate(&s_elf, buf, (size_t)size) != 0) {
            esp_elf_deinit(&s_elf);
            why = LIBC_PATH ": it does not load";
        } else if (!more_symbols(&s_elf, buf, (size_t)size, &s_more, &s_more_num)) {
            more_free(&s_more, &s_more_num);
            esp_elf_deinit(&s_elf);
            why = LIBC_PATH ": its symbol table does not read";
        } else {
            s_loaded = true;
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s loaded: %u names", LIBC_PATH,
                       (unsigned)(s_elf.num + s_more_num));
        }
    }
    free(buf);      /* the loaded image is its own copy */
    return why;
}

static void unload(void)
{
    more_free(&s_more, &s_more_num);
    esp_elf_deinit(&s_elf);
    s_loaded = false;
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s unloaded", LIBC_PATH);
}

/*
 * The other libraries an app names (DT_NEEDED), each loaded once and bound before libc.so. Without an
 * MMU a library's data is every process's, so one with state keeps it per process (espix_proc_libdata).
 */
#define LIBS_MAX 4

typedef struct {
    char          name[32];     /* its SONAME, a file in /lib */
    esp_elf_t     elf;
    esp_symtab_t *more;
    unsigned      more_num, refs;
    bool          loaded;
    off_t         size;
    time_t        mtime;
} lib_t;

static EXT_RAM_BSS_ATTR lib_t s_libs[LIBS_MAX];

/* Unused: nothing holds it, so it goes after LINGER_MS, unless an app takes it first. With s_lock held. */
static bool unused(void)
{
    return s_loaded && s_refs == 0;
}

static bool any_unused(void)
{
    bool any = unused();
    for (int i = 0; i < LIBS_MAX; i++) {
        any |= s_libs[i].loaded && s_libs[i].refs == 0;
    }
    return any;
}

static void lib_unload(lib_t *l)
{
    more_free(&l->more, &l->more_num);
    esp_elf_deinit(&l->elf);
    l->loaded = false;
    espix_klog(ESPIX_KLOG_INFO, TAG, "/lib/%s unloaded", l->name);
}

static void linger_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(LINGER_MS));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (unused()) {
        unload();
    }
    for (int i = 0; i < LIBS_MAX; i++) {
        if (s_libs[i].loaded && s_libs[i].refs == 0) {
            lib_unload(&s_libs[i]);
        }
    }
    s_lingering = false;
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);
}

/* Linger, once nothing holds one of them. With s_lock held. */
static void linger_if_unused(void)
{
    if (any_unused() && !s_lingering &&
        xTaskCreate(linger_task, "libc:linger", 3072, NULL, tskIDLE_PRIORITY + 1, NULL) == pdPASS) {
        s_lingering = true;
    }
}

/* The loaded copy, if it is the build id names; a lingering copy nobody uses gives way to the file. With s_lock held. */
static const char *have(const uint8_t id[ESPIX_LIBC_ID_LEN])
{
    if (unused() && memcmp(s_id, id, ESPIX_LIBC_ID_LEN) != 0) {
        unload();
    }
    if (!s_loaded) {
        return load(id);
    }
    return (memcmp(s_id, id, ESPIX_LIBC_ID_LEN) != 0)
        ? LIBC_PATH ": a different build from the one this app was linked against" : NULL;
}

/* The file offset of n bytes at va in one of an image's loaded segments, or 0. */
static uint32_t va_off(const uint8_t *img, size_t len, uint32_t va, uint32_t n)
{
    const uint32_t phoff = rd32(img + 0x1C);
    const uint16_t phentsize = rd16(img + 0x2A), phnum = rd16(img + 0x2C);
    for (uint16_t i = 0; phentsize >= 32 && i < phnum && phoff + (size_t)(i + 1) * phentsize <= len; i++) {
        const uint8_t *const ph = img + phoff + (size_t)i * phentsize;
        const uint32_t off = rd32(ph + 4), vaddr = rd32(ph + 8), filesz = rd32(ph + 16);
        if (rd32(ph) == 1 && va >= vaddr && n <= filesz && va - vaddr <= filesz - n && off + filesz <= len) {
            return off + (va - vaddr);
        }
    }
    return 0;
}

/* The libraries an app names besides libc.so, as pointers into its image: how many, at most max. */
static int needed_libs(const uint8_t *img, size_t len, const char **names, int max)
{
    if (len < 52 || memcmp(img, "\177ELF", 4) != 0) {
        return 0;
    }
    const uint32_t phoff = rd32(img + 0x1C);
    const uint16_t phentsize = rd16(img + 0x2A), phnum = rd16(img + 0x2C);
    uint32_t dyn = 0, dynsz = 0;
    for (uint16_t i = 0; phentsize >= 32 && i < phnum && phoff + (size_t)(i + 1) * phentsize <= len; i++) {
        const uint8_t *const ph = img + phoff + (size_t)i * phentsize;
        if (rd32(ph) == 2) {                    /* PT_DYNAMIC */
            dyn = rd32(ph + 4);
            dynsz = rd32(ph + 16);
        }
    }
    if (dyn == 0 || dyn > len || dynsz > len - dyn) {
        return 0;
    }
    uint32_t strtab = 0, strsz = 0;
    for (uint32_t at = dyn; at + 8 <= dyn + dynsz && rd32(img + at) != 0; at += 8) {
        if (rd32(img + at) == 5) {
            strtab = rd32(img + at + 4);
        } else if (rd32(img + at) == 10) {
            strsz = rd32(img + at + 4);
        }
    }
    const uint32_t str = (strtab != 0 && strsz != 0) ? va_off(img, len, strtab, strsz) : 0;
    if (str == 0 || img[str + strsz - 1] != '\0') {
        return 0;
    }
    int n = 0;
    for (uint32_t at = dyn; at + 8 <= dyn + dynsz && rd32(img + at) != 0 && n < max; at += 8) {
        const uint32_t name = rd32(img + at + 4);
        if (rd32(img + at) == 1 && name < strsz && strcmp((const char *)img + str + name, "libc.so") != 0) {
            names[n++] = (const char *)img + str + name;
        }
    }
    return n;
}

/* The library of that name, loaded or loaded now, held for an app: its index, or -1. With s_lock held. */
static int lib_acquire(const char *name, const char **why)
{
    char path[48];
    struct stat st;
    if (strlen(name) >= sizeof(s_libs[0].name) ||
        (size_t)snprintf(path, sizeof(path), "/lib/%s", name) >= sizeof(path) || stat(path, &st) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "/lib/%s: not found", name);
        *why = "a library it needs is not in /lib (dmesg names it)";
        return -1;
    }
    int free_at = -1;
    for (int i = 0; i < LIBS_MAX; i++) {
        lib_t *const l = &s_libs[i];
        if (l->loaded && strcmp(l->name, name) == 0) {
            if (l->refs == 0 && (l->size != st.st_size || l->mtime != st.st_mtime)) {
                lib_unload(l);          /* a new file, and nobody on the old one */
            } else {
                l->refs++;
                return i;
            }
        }
        if (!l->loaded && free_at < 0) {
            free_at = i;
        }
    }
    if (free_at < 0) {
        *why = "too many libraries loaded";
        return -1;
    }
    lib_t *const l = &s_libs[free_at];
    uint8_t *const buf = espix_malloc((size_t)st.st_size);
    FILE *const f = (buf != NULL) ? fopen(path, "rb") : NULL;
    const bool read = f != NULL && fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size;
    if (f != NULL) {
        fclose(f);
    }
    *why = NULL;
    if (!read) {
        *why = "a library it needs cannot be read";
    } else if (esp_elf_init(&l->elf) != 0 || esp_elf_relocate(&l->elf, buf, (size_t)st.st_size) != 0) {
        esp_elf_deinit(&l->elf);
        *why = "a library it needs does not load (dmesg says why)";
    } else if (!more_symbols(&l->elf, buf, (size_t)st.st_size, &l->more, &l->more_num)) {
        more_free(&l->more, &l->more_num);
        esp_elf_deinit(&l->elf);
        *why = "a library it needs has no symbol table";
    }
    free(buf);
    if (*why != NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: %s", path, *why);
        return -1;
    }
    strlcpy(l->name, name, sizeof(l->name));
    l->size   = st.st_size;
    l->mtime  = st.st_mtime;
    l->refs   = 1;
    l->loaded = true;
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s loaded: %u names", path, (unsigned)(l->elf.num + l->more_num));
    return free_at;
}

const char *espix_libc_acquire(espix_proc_slot_t *slot, const uint8_t id[ESPIX_LIBC_ID_LEN])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const char *why = have(id);
    if (why == NULL) {
        s_refs++;
        slot->app->libc_held = true;
        const char *names[LIBS_MAX];
        const int n = needed_libs(slot->app->image, slot->info.image_bytes, names, LIBS_MAX);
        for (int i = 0; i < n && why == NULL; i++) {
            const int at = lib_acquire(names[i], &why);
            if (at >= 0) {
                slot->app->libs_held |= 1u << at;
            }
        }
    }
    xSemaphoreGive(s_lock);
    return why;
}

void espix_libc_release(espix_proc_slot_t *slot)
{
    if (slot->app == NULL) {
        return;
    }
    locks_free(slot->app);
    slot->app->libdata = NULL;      /* in its arena, which goes with the image */
    if (!slot->app->libc_held && slot->app->libs_held == 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < LIBS_MAX; i++) {
        if (slot->app->libs_held & (1u << i)) {
            s_libs[i].refs--;
        }
    }
    slot->app->libs_held = 0;
    if (slot->app->libc_held) {
        slot->app->libc_held = false;
        s_refs--;
    }
    linger_if_unused();
    xSemaphoreGive(s_lock);
}

uintptr_t espix_libc_resolve(const char *name, uintptr_t (*kernel)(const char *name))
{
    /* Stable while it runs: the app being relocated holds a reference to each. Its libraries first. */
    const espix_proc_app_t *const app = self_app();
    for (int i = 0; app != NULL && i < LIBS_MAX; i++) {
        const uintptr_t a = (app->libs_held & (1u << i))
                          ? lib_lookup(&s_libs[i].elf, s_libs[i].more, s_libs[i].more_num, name) : 0;
        if (a != 0) {
            return a;
        }
    }
    const uintptr_t a = s_loaded ? lib_lookup(&s_elf, s_more, s_more_num, name) : 0;
    return (a != 0) ? a : kernel(name);
}

#endif
#endif
