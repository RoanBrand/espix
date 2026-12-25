/*
 * The S31's dynamic linker: the shared libraries an executable names (DT_NEEDED), each loaded once
 * and mapped into every process at the same base, its text shared and its data copy-on-write, and
 * every object bound by name at exec, the executable first. docs/USER-MODE.md.
 */
#include "sdkconfig.h"

#if CONFIG_ESPIX_UMODE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "riscv/encoding.h"

#include "espix_kernel.h"
#include "espix_syscall.h"
#include "espix_umode.h"

#define TAG "dl"

#define PG         4096u
#define OBJ_MAX    16           /* objects one process loads: the executable and its libraries */
#define SEG_MAX    4
#define LINGER_MS  30000        /* an unused library is kept this long for the next app */

#define ET_DYN_      3
#define EM_RISCV_    243
#define PF_X_        1
#define PF_W_        2
#define PF_R_        4

#define DT_NULL_     0
#define DT_NEEDED_   1
#define DT_PLTRELSZ_ 2
#define DT_HASH_     4
#define DT_STRTAB_   5
#define DT_SYMTAB_   6
#define DT_RELA_     7
#define DT_RELASZ_   8
#define DT_STRSZ_    10
#define DT_TEXTREL_  22
#define DT_JMPREL_   23
#define DT_FLAGS_    30
#define DT_GNU_HASH_ 0x6ffffef5
#define DF_TEXTREL_  0x4

#define STB_LOCAL_   0
#define STB_WEAK_    2
#define STT_FUNC_    2
#define STT_TLS_     6

#define R_NONE        0
#define R_32          1
#define R_RELATIVE    3
#define R_COPY        4
#define R_JUMP_SLOT   5
#define R_DTPMOD32    6
#define R_DTPREL32    8
#define R_TPREL32     10
#define DTV_OFFSET    0x800     /* RISC-V's bias on a DTPREL value */

typedef struct {
    int32_t  d_tag;
    uint32_t d_val;
} um_dyn_t;

typedef struct {
    uint32_t st_name, st_value, st_size;
    uint8_t  st_info, st_other;
    uint16_t st_shndx;
} um_sym_t;

typedef struct {
    uint32_t r_offset, r_info;
    int32_t  r_addend;
} um_rela_t;

/* An object's dynamic tables, wherever they are held: the executable's file, or a library's copy. */
typedef struct {
    const um_dyn_t  *dyn;
    uint32_t         ndyn;
    const um_sym_t  *sym;
    uint32_t         nsym;
    const char      *str;
    uint32_t         strsz;
    const uint32_t  *gnu_hash, *hash;
    const um_rela_t *rela, *jmprel;
    uint32_t         nrela, njmprel;
} tables_t;

typedef struct espix_um_lib espix_um_lib_t;

/* A library's loaded pages: text shared, data the template each process copies on write. */
typedef struct {
    uint32_t lo, end, flags;    /* its pages, and the region's permissions */
    uint32_t npages;            /* those holding the file's bytes */
    void   **frames;
} seg_t;

struct espix_um_lib {
    struct espix_um_lib *next;
    char           path[ESPIX_PATH_MAX];
    off_t          size;
    time_t         mtime;       /* the file it was read from, to notice a new one */
    bool           stale;       /* the file changed: no new users */
    int            users;       /* processes mapping it */
    TickType_t     idle;        /* when the last went */
    uint32_t       base, span;
    espix_um_as_t *as;          /* the kernel's own, keeping the frames while no process maps them */
    uint32_t       asid, pages;
    seg_t          seg[SEG_MAX];
    uint8_t        nseg;
    um_phdr_t     *ph;
    uint16_t       phnum;
    tables_t       t;
    uint8_t       *info;        /* the copy its tables point into */
    uint32_t      *amos;        /* each AMO the loader replaced: its pc and instruction, by pc */
    uint32_t       amo_count;
};

/* One object of a process: where it is, its tables, and its TLS. */
typedef struct {
    char             name[ESPIX_PATH_MAX];
    uint32_t         base;
    const um_phdr_t *ph;
    uint16_t         phnum;
    tables_t         t;
    const um_phdr_t *tls;
    uint32_t         tls_offset;
    espix_um_lib_t  *lib;       /* NULL for the executable */
} obj_t;

struct espix_um_dl {
    int      nobj;
    uint32_t tls_size, tls_align;
    obj_t    obj[OBJ_MAX];
};

static SemaphoreHandle_t s_lock;        /* the library list, and loading: one load at a time */
static espix_um_lib_t   *s_libs;
static bool              s_lingering;

/* The loaded library an address falls in, for a fault's report; none when another task holds the list. */
bool espix_um_lib_at(uint32_t addr, char *path, size_t len, uint32_t *base)
{
    bool found = false;

    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return false;
    }
    for (const espix_um_lib_t *l = s_libs; l != NULL && !found; l = l->next) {
        if (addr >= l->base && addr < l->base + l->span) {
            if (path != NULL && len > 0) {
                strlcpy(path, l->path, len);
            }
            if (base != NULL) {
                *base = l->base;
            }
            found = true;
        }
    }
    xSemaphoreGive(s_lock);
    return found;
}

void espix_um_dl_init(void)
{
    s_lock = xSemaphoreCreateMutex();
}

/* The linker's records are PSRAM's: malloc puts anything small in internal RAM first. */
static void *ps_calloc(size_t n, size_t size)
{
    return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

/* ------------------------------------------------------------------ */
/* Tables                                                              */
/* ------------------------------------------------------------------ */

/* The file offset of n bytes at va in one of the object's loaded segments, or -1. */
static int32_t va_off(const um_phdr_t *ph, int phnum, uint32_t va, uint32_t n)
{
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_LOAD_ && va >= ph[i].p_vaddr && n <= ph[i].p_filesz &&
            va - ph[i].p_vaddr <= ph[i].p_filesz - n) {
            return (int32_t)(ph[i].p_offset + (va - ph[i].p_vaddr));
        }
    }
    return -1;
}

/* How many symbols a GNU hash table covers: one past the last its chains name. */
static uint32_t gnu_nsym(const uint32_t *h, size_t avail)
{
    const uint32_t nb = h[0], off = h[1], bloom = h[2];
    if (avail < (4 + bloom + nb) * 4) {
        return 0;
    }
    const uint32_t *const buckets = h + 4 + bloom, *const chain = buckets + nb;
    uint32_t last = 0;
    for (uint32_t i = 0; i < nb; i++) {
        last = MAX(last, buckets[i]);
    }
    if (last < off) {
        return off;
    }
    while ((size_t)(4 + bloom + nb + (last - off) + 1) * 4 <= avail && !(chain[last - off] & 1)) {
        last++;
    }
    return last + 1;
}

/*
 * The tables an object's PT_DYNAMIC names, found in its file bytes. With copy, each is copied
 * into one block the caller frees (*copy), since a library's file is not kept.
 */
static const char *tables_read(const uint8_t *file, size_t size, const um_phdr_t *ph, int phnum,
                               tables_t *t, uint8_t **copy)
{
    memset(t, 0, sizeof(*t));
    const um_phdr_t *dp = NULL;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC_) {
            dp = &ph[i];
        }
    }
    if (dp == NULL) {
        return NULL;
    }
    if (dp->p_offset > size || dp->p_filesz > size - dp->p_offset || dp->p_filesz % sizeof(um_dyn_t)) {
        return "a bad dynamic section";
    }
    const um_dyn_t *const dyn = (const um_dyn_t *)(file + dp->p_offset);
    const uint32_t ndyn = dp->p_filesz / sizeof(um_dyn_t);
    uint32_t va[5] = { 0 }, len[5] = { 0 };        /* symtab, strtab, hash, rela, jmprel */
    uint32_t gnu = 0;
    for (uint32_t i = 0; i < ndyn && dyn[i].d_tag != DT_NULL_; i++) {
        switch (dyn[i].d_tag) {
        case DT_SYMTAB_:   va[0] = dyn[i].d_val; break;
        case DT_STRTAB_:   va[1] = dyn[i].d_val; break;
        case DT_STRSZ_:    len[1] = dyn[i].d_val; break;
        case DT_HASH_:     va[2] = dyn[i].d_val; break;
        case DT_GNU_HASH_: gnu = dyn[i].d_val; break;
        case DT_RELA_:     va[3] = dyn[i].d_val; break;
        case DT_RELASZ_:   len[3] = dyn[i].d_val; break;
        case DT_JMPREL_:   va[4] = dyn[i].d_val; break;
        case DT_PLTRELSZ_: len[4] = dyn[i].d_val; break;
        case DT_TEXTREL_:  return "text relocations";
        case DT_FLAGS_:
            if (dyn[i].d_val & DF_TEXTREL_) {
                return "text relocations";
            }
            break;
        }
    }
    if (va[0] == 0 || va[1] == 0 || (va[2] == 0 && gnu == 0)) {
        return "no symbol table";
    }
    /* The hash table first: it says how many symbols there are. */
    const uint32_t hva = gnu ? gnu : va[2];
    const int32_t hoff = va_off(ph, phnum, hva, 16);
    if (hoff < 0) {
        return "a bad hash table";
    }
    const uint32_t *const h = (const uint32_t *)(file + hoff);
    uint32_t nsym, hlen;
    if (gnu) {
        nsym = gnu_nsym(h, size - (size_t)hoff);
        hlen = (4 + h[2] + h[0] + (nsym > h[1] ? nsym - h[1] : 0)) * 4;
    } else {
        nsym = h[1];
        hlen = (2 + h[0] + h[1]) * 4;
    }
    va[2] = hva;
    len[2] = hlen;
    len[0] = nsym * sizeof(um_sym_t);
    int32_t off[5];
    size_t total = 0;
    for (int i = 0; i < 5; i++) {
        off[i] = (len[i] == 0) ? 0 : va_off(ph, phnum, va[i], len[i]);
        if (off[i] < 0) {
            return "a dynamic table outside the file";
        }
        total += (len[i] + 3) & ~3u;
    }
    if (len[1] == 0 || file[off[1] + len[1] - 1] != '\0' || len[3] % sizeof(um_rela_t) ||
        len[4] % sizeof(um_rela_t)) {
        return "bad dynamic tables";
    }
    const uint8_t *src[5];
    uint8_t *blk = NULL;
    if (copy != NULL) {
        total += (dp->p_filesz + 3) & ~3u;
        blk = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (blk == NULL) {
            return "out of memory for its tables";
        }
        uint8_t *at = blk;
        for (int i = 0; i < 5; i++) {
            memcpy(at, file + off[i], len[i]);
            src[i] = at;
            at += (len[i] + 3) & ~3u;
        }
        memcpy(at, dyn, dp->p_filesz);
        t->dyn = (const um_dyn_t *)at;
        *copy = blk;
    } else {
        for (int i = 0; i < 5; i++) {
            src[i] = file + off[i];
        }
        t->dyn = dyn;
    }
    t->ndyn     = ndyn;
    t->sym      = (const um_sym_t *)src[0];
    t->nsym     = nsym;
    t->str      = (const char *)src[1];
    t->strsz    = len[1];
    t->gnu_hash = gnu ? (const uint32_t *)src[2] : NULL;
    t->hash     = gnu ? NULL : (const uint32_t *)src[2];
    t->rela     = (const um_rela_t *)src[3];
    t->nrela    = len[3] / sizeof(um_rela_t);
    t->jmprel   = (const um_rela_t *)src[4];
    t->njmprel  = len[4] / sizeof(um_rela_t);
    return NULL;
}

static const char *sym_name(const tables_t *t, const um_sym_t *s)
{
    return (s->st_name < t->strsz) ? t->str + s->st_name : "";
}

static uint32_t gnu_hash(const char *s)
{
    uint32_t h = 5381;
    for (; *s != '\0'; s++) {
        h = h * 33 + (uint8_t)*s;
    }
    return h;
}

static uint32_t elf_hash(const char *s)
{
    uint32_t h = 0;
    for (; *s != '\0'; s++) {
        h = (h << 4) + (uint8_t)*s;
        const uint32_t g = h & 0xf0000000u;
        h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

/*
 * The object's definition of name: a defined global or weak symbol, or for a reference that is
 * not a PLT call, the executable's canonical PLT entry of a function it takes the address of.
 */
static const um_sym_t *sym_find(const tables_t *t, const char *name, uint32_t gh, uint32_t eh, bool plt_ok)
{
    const um_sym_t *s = NULL;
    if (t->gnu_hash != NULL) {
        const uint32_t *const h = t->gnu_hash;
        const uint32_t nb = h[0], symoff = h[1], nbloom = h[2], shift = h[3];
        const uint32_t *const bloom = h + 4, *const buckets = bloom + nbloom, *const chain = buckets + nb;
        if (nb == 0 || nbloom == 0) {
            return NULL;
        }
        const uint32_t word = bloom[(gh / 32) % nbloom];
        const uint32_t mask = (1u << (gh % 32)) | (1u << ((gh >> shift) % 32));
        if ((word & mask) != mask) {
            return NULL;
        }
        for (uint32_t i = buckets[gh % nb]; i >= symoff && i < t->nsym; i++) {
            const uint32_t ch = chain[i - symoff];
            if ((ch | 1) == (gh | 1) && strcmp(sym_name(t, &t->sym[i]), name) == 0) {
                s = &t->sym[i];
                break;
            }
            if (ch & 1) {
                break;
            }
        }
    } else if (t->hash != NULL) {
        const uint32_t nb = t->hash[0], *const buckets = t->hash + 2, *const chain = buckets + nb;
        for (uint32_t i = nb ? buckets[eh % nb] : 0, n = 0; i != 0 && i < t->nsym && n < t->nsym;
             i = chain[i], n++) {
            if (strcmp(sym_name(t, &t->sym[i]), name) == 0) {
                s = &t->sym[i];
                break;
            }
        }
    }
    if (s == NULL || (s->st_info >> 4) == STB_LOCAL_) {
        return NULL;
    }
    if (s->st_shndx != 0) {
        return s;
    }
    return (plt_ok && s->st_value != 0 && (s->st_info & 0xf) == STT_FUNC_) ? s : NULL;
}

/* ------------------------------------------------------------------ */
/* The library cache                                                   */
/* ------------------------------------------------------------------ */

static void lib_free(espix_um_lib_t *lib)
{
    for (int i = 0; i < lib->nseg; i++) {
        for (uint32_t j = 0; j < lib->seg[i].npages; j++) {
            espix_um_frame_text(lib->seg[i].frames[j], false);
        }
        free(lib->seg[i].frames);
    }
    if (lib->as != NULL && espix_um_as_put(lib->as, &lib->pages)) {
        espix_um_asid_free(lib->asid);
    }
    free(lib->info);
    free(lib->ph);
    free(lib->amos);
    free(lib);
}

/* Drops each library nobody has used for LINGER_MS, or that a newer file replaced. With s_lock held. */
static bool reap(void)
{
    bool waiting = false;
    const TickType_t now = xTaskGetTickCount();
    for (espix_um_lib_t **pp = &s_libs; *pp != NULL;) {
        espix_um_lib_t *const lib = *pp;
        if (lib->users == 0 && (lib->stale || now - lib->idle >= pdMS_TO_TICKS(LINGER_MS))) {
            *pp = lib->next;
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s unloaded", lib->path);
            lib_free(lib);
            continue;
        }
        waiting |= lib->users == 0;
        pp = &lib->next;
    }
    return waiting;
}

static void linger_task(void *arg)
{
    (void)arg;
    bool waiting = true;
    while (waiting) {
        vTaskDelay(pdMS_TO_TICKS(LINGER_MS / 2));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        waiting = reap();
        s_lingering = waiting;
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

/* A base for span bytes and a guard page, top-down in the window, clear of every loaded library. With s_lock held. */
static uint32_t base_find(uint32_t span)
{
    uint32_t top = ESPIX_UM_LIB_HIGH;
    for (;;) {
        if (span + PG > top - ESPIX_UM_LIB_LOW) {
            return 0;
        }
        const uint32_t lo = top - span - PG;
        bool clear = true;
        for (const espix_um_lib_t *l = s_libs; l != NULL; l = l->next) {
            if (lo < l->base + l->span + PG && l->base < top) {
                top = l->base;
                clear = false;
                break;
            }
        }
        if (clear) {
            return lo;
        }
    }
}

#if CONFIG_ESPIX_UM_AMO_TRAP
static int amo_cmp(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
#endif

/* The library in its own file bytes, its pages put in frames at a base of its own. With s_lock held. */
static const char *lib_load(espix_um_lib_t *lib, uint8_t *file, size_t size)
{
    const um_ehdr_t *const eh = (const um_ehdr_t *)file;
    if (size < sizeof(*eh) || memcmp(eh->e_ident, "\x7f" "ELF", 4) != 0 || eh->e_ident[4] != 1 ||
        eh->e_type != ET_DYN_ || eh->e_machine != EM_RISCV_) {
        return "not a RISC-V shared library";
    }
    if (eh->e_phentsize != sizeof(um_phdr_t) || eh->e_phoff > size ||
        (size_t)eh->e_phnum * sizeof(um_phdr_t) > size - eh->e_phoff) {
        return "bad program headers";
    }
    lib->phnum = eh->e_phnum;
    lib->ph = ps_calloc(lib->phnum, sizeof(um_phdr_t));
    if (lib->ph == NULL) {
        return "out of memory";
    }
    memcpy(lib->ph, file + eh->e_phoff, lib->phnum * sizeof(um_phdr_t));

    uint32_t lo = UINT32_MAX, hi = 0;
    for (int i = 0; i < lib->phnum; i++) {
        const um_phdr_t *ph = &lib->ph[i];
        if (ph->p_type != PT_LOAD_ || ph->p_memsz == 0) {
            continue;
        }
        if (lib->nseg == SEG_MAX || ph->p_filesz > ph->p_memsz || ph->p_offset > size ||
            ph->p_filesz > size - ph->p_offset || ph->p_memsz > ESPIX_UM_LIB_HIGH - ESPIX_UM_LIB_LOW ||
            (ph->p_vaddr & (PG - 1)) != (ph->p_offset & (PG - 1))) {
            return "bad segments";
        }
        /* In order, and no page two segments share: each is a region of its own. */
        if ((ph->p_vaddr & ~(PG - 1)) < hi) {
            return "overlapping segments";
        }
        lo = MIN(lo, ph->p_vaddr & ~(PG - 1));
        hi = (ph->p_vaddr + ph->p_memsz + PG - 1) & ~(PG - 1);
        lib->nseg++;
    }
    if (lib->nseg == 0 || lo != 0) {
        return "no segments at its own address 0";
    }
    const char *why = tables_read(file, size, lib->ph, lib->phnum, &lib->t, &lib->info);
    if (why != NULL) {
        return why;
    }
    if (lib->t.dyn == NULL) {
        return "no dynamic section";
    }

#if CONFIG_ESPIX_UM_AMO_TRAP
    const uint32_t n = espix_um_amo_scan(file, size, NULL);
    if (n > 0) {
        lib->amos = ps_calloc(n * 2, sizeof(uint32_t));
        if (lib->amos == NULL) {
            return "out of memory for its AMO table";
        }
        lib->amo_count = espix_um_amo_scan(file, size, lib->amos);
        qsort(lib->amos, lib->amo_count, 2 * sizeof(uint32_t), amo_cmp);
    }
#endif

    lib->span = hi;
    lib->base = base_find(lib->span);
    if (lib->base == 0) {
        return "no room in the library window";
    }
    for (uint32_t i = 0; i < lib->amo_count; i++) {
        lib->amos[2 * i] += lib->base;
    }
    lib->asid = espix_um_asid_alloc();
    lib->as = (lib->asid != 0) ? espix_um_as_new(lib->asid) : NULL;
    if (lib->as == NULL) {
        if (lib->asid != 0) {
            espix_um_asid_free(lib->asid);
        }
        return "out of memory for its pages";
    }
    espix_um_as_count(lib->as, &lib->pages);

    int s = 0;
    for (int i = 0; i < lib->phnum; i++) {
        const um_phdr_t *ph = &lib->ph[i];
        if (ph->p_type != PT_LOAD_ || ph->p_memsz == 0) {
            continue;
        }
        seg_t *const seg = &lib->seg[s++];
        const uint32_t va  = lib->base + ph->p_vaddr;
        seg->lo    = va & ~(PG - 1);
        seg->end   = va + ph->p_memsz;
        seg->flags = ((ph->p_flags & PF_R_) ? PTE_R : 0) | ((ph->p_flags & PF_W_) ? PTE_W : 0) |
                     ((ph->p_flags & PF_X_) ? PTE_X : 0);
        seg->npages = (ph->p_filesz == 0) ? 0 : (va + ph->p_filesz + PG - 1 - seg->lo) / PG;
        seg->frames = ps_calloc(MAX(seg->npages, 1), sizeof(void *));
        if (seg->frames == NULL) {
            return "out of memory";
        }
        for (uint32_t j = 0; j < seg->npages; j++) {
            const uint32_t pva = seg->lo + j * PG;
            uint8_t *const frame = espix_um_map_new(lib->as, pva, PTE_R);
            if (frame == NULL) {
                seg->npages = j;
                return "out of memory for its pages";
            }
            const uint32_t from = MAX(pva, va), to = MIN(pva + PG, va + ph->p_filesz);
            memcpy(frame + (from - pva), file + ph->p_offset + (from - va), to - from);
            if (seg->flags & PTE_X) {
                espix_um_text_sync(frame);
            }
            /* Never written in place: text is shared, and data is each process's copy of it. */
            espix_um_frame_text(frame, true);
            seg->frames[j] = frame;
        }
    }
    return NULL;
}

/* The library at path, loaded now or already, held for a process: NULL, and why. */
static espix_um_lib_t *lib_get(const char *path, const char **why)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        *why = "not found";
        return NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (espix_um_lib_t *l = s_libs; l != NULL; l = l->next) {
        if (strcmp(l->path, path) != 0 || l->stale) {
            continue;
        }
        if (l->size == st.st_size && l->mtime == st.st_mtime) {
            l->users++;
            xSemaphoreGive(s_lock);
            return l;
        }
        l->stale = true;        /* goes when its last user does */
    }
    reap();

    espix_um_lib_t *lib = ps_calloc(1, sizeof(*lib));
    uint8_t *file = (lib != NULL && st.st_size > 0)
                  ? heap_caps_malloc((size_t)st.st_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    FILE *f = (file != NULL) ? fopen(path, "rb") : NULL;
    const bool read = f != NULL && fread(file, 1, (size_t)st.st_size, f) == (size_t)st.st_size;
    if (f != NULL) {
        fclose(f);
    }
    *why = (lib == NULL || file == NULL) ? "out of memory" : !read ? "cannot read it"
         : lib_load(lib, file, (size_t)st.st_size);
    free(file);
    if (*why != NULL) {
        if (lib != NULL) {
            lib_free(lib);
        }
        xSemaphoreGive(s_lock);
        return NULL;
    }
    strlcpy(lib->path, path, sizeof(lib->path));
    lib->size  = st.st_size;
    lib->mtime = st.st_mtime;
    lib->users = 1;
    lib->next  = s_libs;
    s_libs     = lib;
    xSemaphoreGive(s_lock);
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s loaded: %u KB at 0x%08x", path, (unsigned)(lib->span / 1024),
               (unsigned)lib->base);
    return lib;
}

static void lib_put(espix_um_lib_t *lib)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (--lib->users == 0) {
        lib->idle = xTaskGetTickCount();
        if (lib->stale) {
            reap();
        } else if (!s_lingering &&
                   xTaskCreate(linger_task, "dl:linger", 3072, NULL, tskIDLE_PRIORITY + 1, NULL) == pdPASS) {
            s_lingering = true;
        }
    }
    xSemaphoreGive(s_lock);
}

/* The library's pages in a process: text shared, data its template, copied as written, bss zero as touched. */
static bool lib_map(espix_um_as_t *as, const espix_um_lib_t *lib)
{
    for (int i = 0; i < lib->nseg; i++) {
        const seg_t *s = &lib->seg[i];
        if (!espix_um_region_add(as, s->lo, s->end, s->flags)) {
            return false;
        }
        for (uint32_t j = 0; j < s->npages; j++) {
            if (!espix_um_map_frame(as, s->lo + j * PG, s->frames[j], s->flags & ~PTE_W)) {
                return false;
            }
        }
    }
    return true;
}

void espix_um_dl_release(espix_um_proc_t *p)
{
    for (int i = 0; i < p->nlibs; i++) {
        lib_put(p->libs[i]);
    }
    free(p->libs);
    p->libs  = NULL;
    p->nlibs = 0;
}

void espix_um_dl_fork(espix_um_proc_t *p, espix_um_proc_t *cp)
{
    cp->libs = (p->nlibs > 0) ? ps_calloc(p->nlibs, sizeof(*cp->libs)) : NULL;
    if (cp->libs == NULL) {
        return;     /* its table maps them still; it only goes without holding them */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < p->nlibs; i++) {
        p->libs[i]->users++;
        cp->libs[i] = p->libs[i];
    }
    xSemaphoreGive(s_lock);
    cp->nlibs = p->nlibs;
}

bool espix_um_dl_amo(espix_um_proc_t *p, uint32_t pc, uint32_t *insn)
{
    for (int i = 0; i < p->nlibs; i++) {
        const espix_um_lib_t *const l = p->libs[i];
        uint32_t lo = 0, hi = l->amo_count;
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (l->amos[2 * mid] < pc) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < l->amo_count && l->amos[2 * lo] == pc) {
            *insn = l->amos[2 * lo + 1];
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Linking                                                             */
/* ------------------------------------------------------------------ */

/* A word written into the process, the page it is on pinned once for the writes that follow. */
typedef struct {
    espix_um_as_t *as;
    uint32_t       page;
    uint8_t       *k;
} cursor_t;

static void cur_done(cursor_t *c)
{
    if (c->k != NULL) {
        espix_um_user_unpin(c->as);
        c->k = NULL;
    }
}

static bool cur_put(cursor_t *c, uint32_t va, uint32_t v)
{
    if ((va & 3) != 0) {
        cur_done(c);
        return espix_um_copyout(c->as, va, &v, 4) == 0;
    }
    if (c->k == NULL || (va & ~(PG - 1)) != c->page) {
        cur_done(c);
        c->k = espix_um_user_pin(c->as, va & ~(PG - 1), PTE_W);
        if (c->k == NULL) {
            return false;
        }
        c->page = va & ~(PG - 1);
    }
    memcpy(c->k + (va & (PG - 1)), &v, 4);
    return true;
}

static bool copy_user(espix_um_as_t *as, uint32_t dst, uint32_t src, uint32_t n)
{
    uint8_t buf[256];
    while (n > 0) {
        const uint32_t c = MIN(n, sizeof(buf));
        if (espix_um_copyin(as, buf, src, c) != 0 || espix_um_copyout(as, dst, buf, c) != 0) {
            return false;
        }
        dst += c;
        src += c;
        n   -= c;
    }
    return true;
}

/* name's definition, searched from object `from` on in load order: its object, or -1. */
static int lookup(const espix_um_dl_t *dl, int from, const char *name, bool plt_ok, const um_sym_t **out)
{
    const uint32_t gh = gnu_hash(name), eh = elf_hash(name);
    for (int i = from; i < dl->nobj; i++) {
        const um_sym_t *s = sym_find(&dl->obj[i].t, name, gh, eh, plt_ok && i == 0);
        if (s != NULL) {
            *out = s;
            return i;
        }
    }
    return -1;
}

static const char *relocate(espix_um_as_t *as, espix_um_dl_t *dl, int oi, const um_rela_t *r, uint32_t n,
                            char *msg, size_t msglen)
{
    obj_t *const o = &dl->obj[oi];
    cursor_t c = { .as = as };
    for (uint32_t i = 0; i < n; i++, r++) {
        const uint32_t type = r->r_info & 0xff, si = r->r_info >> 8;
        const uint32_t where = o->base + r->r_offset;
        if (type == R_NONE) {
            continue;
        }
        if (type == R_RELATIVE) {
            if (!cur_put(&c, where, o->base + (uint32_t)r->r_addend)) {
                goto fault;
            }
            continue;
        }
        if (si >= o->t.nsym) {
            cur_done(&c);
            return "a relocation names no symbol";
        }
        const um_sym_t *s = &o->t.sym[si];
        int di = oi;
        if (si != 0 && (s->st_info >> 4) != STB_LOCAL_) {
            const char *const name = sym_name(&o->t, s);
            /* A copy's source is a library's: the executable's own symbol is the copy. */
            di = lookup(dl, (type == R_COPY) ? 1 : 0, name, type != R_JUMP_SLOT, &s);
            if (di < 0) {
                if ((o->t.sym[si].st_info >> 4) == STB_WEAK_) {
                    di = oi;
                    s  = NULL;
                } else {
                    cur_done(&c);
                    snprintf(msg, msglen, "symbol %.40s not found (needed by %.48s)", name, o->name);
                    return msg;
                }
            }
        }
        const obj_t *const d = &dl->obj[di];
        const uint32_t S = (s == NULL) ? 0 : (s->st_shndx != 0 ? d->base : 0) + s->st_value;
        uint32_t v;
        switch (type) {
        case R_32:
        case R_JUMP_SLOT:
            v = S + ((type == R_32) ? (uint32_t)r->r_addend : 0);
            break;
        case R_COPY:
            cur_done(&c);
            if (s == NULL || !copy_user(as, where, S, s->st_size)) {
                goto fault;
            }
            continue;
        case R_DTPMOD32:
            v = (uint32_t)di + 1;
            break;
        case R_DTPREL32:
            v = ((s != NULL) ? s->st_value : 0) + (uint32_t)r->r_addend - DTV_OFFSET;
            break;
        case R_TPREL32:
            if (d->tls == NULL) {
                cur_done(&c);
                return "a TLS relocation against an object without TLS";
            }
            v = d->tls_offset + ((s != NULL) ? s->st_value : 0) + (uint32_t)r->r_addend;
            break;
        default:
            cur_done(&c);
            snprintf(msg, msglen, "relocation type %u in %.64s is not supported", (unsigned)type, o->name);
            return msg;
        }
        if (!cur_put(&c, where, v)) {
            goto fault;
        }
    }
    cur_done(&c);
    return NULL;
fault:
    cur_done(&c);
    snprintf(msg, msglen, "a relocation in %.64s writes outside it", o->name);
    return msg;
}

/* A needed name as a path: as it is when it has a slash, else in /lib, then /usr/lib. */
static bool needed_path(const char *name, char *path, size_t len)
{
    if (strchr(name, '/') != NULL) {
        return strlcpy(path, name, len) < len;
    }
    static const char *const dirs[] = { "/lib/", "/usr/lib/" };
    struct stat st;
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if ((size_t)snprintf(path, len, "%s%s", dirs[i], name) < len && stat(path, &st) == 0) {
            return true;
        }
    }
    return (size_t)snprintf(path, len, "/lib/%s", name) < len;
}

/* A message formatted on the stack, kept in the process for the exec's failure to print. */
__attribute__((noinline)) static const char *keep_why(espix_um_proc_t *p, const char *why, const char *msg)
{
    if (why != msg) {
        return why;
    }
    if (p->why == NULL) {
        p->why = heap_caps_malloc(ESPIX_UM_WHY_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (p->why == NULL) {
        return "its libraries do not link";
    }
    strlcpy(p->why, msg, ESPIX_UM_WHY_LEN);
    return p->why;
}

const char *espix_um_dl_link(espix_um_proc_t *p, const char *path, const uint8_t *image, size_t size,
                             uint32_t base, espix_um_dl_t **out)
{
    char msg[ESPIX_UM_WHY_LEN];
    const size_t msglen = sizeof(msg);
    *out = NULL;
    const um_ehdr_t *const eh = (const um_ehdr_t *)image;
    espix_um_dl_t *const dl = ps_calloc(1, sizeof(*dl));
    if (dl == NULL) {
        return "out of memory";
    }
    obj_t *const exe = &dl->obj[0];
    strlcpy(exe->name, path, sizeof(exe->name));
    exe->base  = base;
    exe->ph    = (const um_phdr_t *)(image + eh->e_phoff);
    exe->phnum = eh->e_phnum;
    dl->nobj   = 1;
    const char *why = tables_read(image, size, exe->ph, exe->phnum, &exe->t, NULL);
    if (why != NULL) {
        espix_um_dl_free(dl);
        return why;
    }

    /* Each object's needed libraries, breadth first, each once. */
    for (int oi = 0; why == NULL && oi < dl->nobj; oi++) {
        const tables_t *const t = &dl->obj[oi].t;
        for (uint32_t i = 0; why == NULL && t->dyn != NULL && i < t->ndyn && t->dyn[i].d_tag != DT_NULL_; i++) {
            if (t->dyn[i].d_tag != DT_NEEDED_ || t->dyn[i].d_val >= t->strsz) {
                continue;
            }
            char lpath[ESPIX_PATH_MAX];
            const char *const name = t->str + t->dyn[i].d_val;
            if (!needed_path(name, lpath, sizeof(lpath))) {
                snprintf(msg, msglen, "%.64s: a needed name too long", name);
                why = msg;
                break;
            }
            bool have = false;
            for (int k = 1; k < dl->nobj; k++) {
                have |= strcmp(dl->obj[k].name, lpath) == 0;
            }
            if (have) {
                continue;
            }
            if (dl->nobj == OBJ_MAX) {
                why = "too many libraries";
                break;
            }
            const char *lwhy = NULL;
            espix_um_lib_t *const lib = lib_get(lpath, &lwhy);
            if (lib == NULL) {
                snprintf(msg, msglen, "%.64s: %.40s", lpath, lwhy);
                why = msg;
                break;
            }
            espix_um_lib_t **const libs = heap_caps_realloc(p->libs, (p->nlibs + 1) * sizeof(*libs),
                                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (libs == NULL) {
                lib_put(lib);
                why = "out of memory";
                break;
            }
            p->libs = libs;
            p->libs[p->nlibs++] = lib;
            obj_t *const o = &dl->obj[dl->nobj++];
            strlcpy(o->name, lpath, sizeof(o->name));
            o->base  = lib->base;
            o->ph    = lib->ph;
            o->phnum = lib->phnum;
            o->t     = lib->t;
            o->lib   = lib;
            if (!lib_map(p->as, lib)) {
                why = "out of memory for a library's pages";
            }
        }
    }

    /* The static TLS block: the executable's at tp, then each library's after it. */
    uint32_t off = 0, align = 1;
    for (int i = 0; i < dl->nobj; i++) {
        obj_t *const o = &dl->obj[i];
        for (int k = 0; k < o->phnum; k++) {
            if (o->ph[k].p_type == PT_TLS_ && o->ph[k].p_memsz > 0) {
                const uint32_t a = MAX(o->ph[k].p_align, 1u);
                off = (off + a - 1) & ~(a - 1);
                o->tls = &o->ph[k];
                o->tls_offset = off;
                off += o->ph[k].p_memsz;
                align = MAX(align, a);
            }
        }
    }
    dl->tls_align = align;
    dl->tls_size  = (off + align - 1) & ~(align - 1);

    /* The libraries first, the last loaded first: a copy reads its source's data as relocated. */
    for (int i = dl->nobj - 1; why == NULL && i >= 0; i--) {
        const obj_t *const o = &dl->obj[i];
        why = relocate(p->as, dl, i, o->t.rela, o->t.nrela, msg, msglen);
        if (why == NULL) {
            why = relocate(p->as, dl, i, o->t.jmprel, o->t.njmprel, msg, msglen);
        }
    }
    if (why != NULL) {
        espix_um_dl_free(dl);
        return keep_why(p, why, msg);
    }
    *out = dl;
    return NULL;
}

/* Strings and arrays the start record holds, put below *top. */
static uint32_t push(espix_um_as_t *as, uint32_t *top, const void *src, size_t n, uint32_t align)
{
    const uint32_t at = (*top - (uint32_t)n) & ~(align - 1);
    if (espix_um_copyout(as, at, src, n) != 0) {
        return 0;
    }
    *top = at;
    return at;
}

uint32_t espix_um_dl_put(espix_um_as_t *as, const espix_um_dl_t *dl, uint32_t *top, uint32_t *phdr)
{
    const size_t len = sizeof(struct espix_dl) + dl->nobj * sizeof(struct espix_dl_obj);
    struct espix_dl *const rec = ps_calloc(1, len);
    if (rec == NULL) {
        return 0;
    }
    rec->nobj      = (uint32_t)dl->nobj;
    rec->tls_size  = dl->tls_size;
    rec->tls_align = dl->tls_align;
    bool ok = true;
    for (int i = 0; ok && i < dl->nobj; i++) {
        const obj_t *const o = &dl->obj[i];
        struct espix_dl_obj *const r = &rec->obj[i];
        r->base       = o->base;
        r->phnum      = o->phnum;
        r->tls_offset = o->tls_offset;
        r->name       = push(as, top, o->name, strlen(o->name) + 1, 1);
        r->phdr       = push(as, top, o->ph, o->phnum * sizeof(um_phdr_t), 4);
        for (int k = 0; k < o->phnum; k++) {
            if (o->ph[k].p_type == PT_DYNAMIC_) {
                r->dynamic = o->base + o->ph[k].p_vaddr;
            }
        }
        ok = r->name != 0 && r->phdr != 0;
    }
    *phdr = rec->obj[0].phdr;
    const uint32_t at = ok ? push(as, top, rec, len, 8) : 0;
    free(rec);
    return at;
}

void espix_um_dl_free(espix_um_dl_t *dl)
{
    free(dl);
}

#endif /* CONFIG_ESPIX_UMODE */
