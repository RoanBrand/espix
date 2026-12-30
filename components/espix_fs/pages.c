/*
 * A mapped file's pages: one copy in memory, which every mapping of the file shares and read(), write() and
 * truncate() keep to, as Linux's page cache does.
 *
 * They hang off the file's node, a page while a mapping holds it. One a mapping could write is compared
 * with the file and written back where it differs: when its last mapping goes, at msync() and at fsync().
 * A removed file's stay in memory until its last close instead, so what is only shared never reaches the disk.
 * With an MMU each page is memory of its own, mapped as it is touched; without one a mapping is one block.
 *
 * A file on /run is nothing but its pages: written straight into them, and never written back or let go.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "sdkconfig.h"
#include "esp_heap_caps.h"

#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_proc.h"

#include "espix_vfs_priv.h"

#define TAG "fs"
#define PG  4096u

/* A removed file keeps up to this many in memory; more are written back, for a file mapped piece by piece. */
#define REMOVED_PAGES 64u

struct espix_file_part {
    uint8_t *mem;               /* counted: once for the node, once for each mapping */
    uint32_t first, count;      /* pages of the file */
    uint32_t lo, hi;            /* those a flush under way found to differ from it */
    bool     dirty;             /* a mapping may have written it */
    bool     flushed;           /* that flush looked at it */
};
typedef struct espix_file_part part_t;

static size_t part_size(const part_t *p)
{
    return (size_t)p->count * PG;
}

/* Only the node has it. */
static bool part_idle(const part_t *p)
{
    return espix_proc_page_refs(p->mem, part_size(p)) == 1;
}

/* The first part that ends past a page of the file; they are in order and disjoint. */
static int part_from(const node_t *n, uint64_t page)
{
    int lo = 0, hi = n->nparts;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if ((uint64_t)n->parts[mid].first + n->parts[mid].count <= page) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

uint8_t *espix_pages_at(const node_t *n, off_t at, size_t *run)
{
    const int i = (n->nparts > 0) ? part_from(n, (uint64_t)at / PG) : 0;
    if (i >= n->nparts) {
        return NULL;
    }
    const part_t *const p = &n->parts[i];
    const off_t start = (off_t)p->first * PG;
    if (at < start) {
        *run = (size_t)MIN((off_t)*run, start - at);
        return NULL;
    }
    *run = MIN(*run, part_size(p) - (size_t)(at - start));
    return p->mem + (at - start);
}

void espix_pages_wrote(node_t *n, const void *src, size_t size, off_t at)
{
    for (size_t done = 0; n->nparts > 0 && done < size;) {
        size_t run = size - done;
        uint8_t *const mem = espix_pages_at(n, at + (off_t)done, &run);
        if (mem != NULL && mem != (const uint8_t *)src + done) {
            memmove(mem, (const uint8_t *)src + done, run);
        }
        done += run;
    }
}

void espix_pages_cut(node_t *n, off_t len, bool let_go)
{
    int kept = part_from(n, (uint64_t)len / PG);
    for (int i = kept; i < n->nparts; i++) {
        const part_t p = n->parts[i];
        const off_t start = (off_t)p.first * PG;
        const size_t keep = (len > start) ? (size_t)(len - start) : 0;
        if (let_go && keep == 0 && part_idle(&p)) {
            espix_proc_page_put(p.mem, part_size(&p));
            continue;
        }
        if (keep < part_size(&p)) {
            memset(p.mem + keep, 0, part_size(&p) - keep);
        }
        n->parts[kept++] = p;
    }
    n->nparts = kept;
}

/* Which of p's pages in [from, to) differ from the file, as a range; all, without `was` to read a page of it into. */
static void part_compare(const lower_t *l, node_t *n, part_t *p, uint64_t from, uint64_t to, uint8_t *was)
{
    from = MAX(from, p->first) - p->first;
    to   = MIN(to, (uint64_t)p->first + p->count) - p->first;
    for (uint32_t g = (uint32_t)from; g < to; g++) {
        const off_t at = (off_t)(p->first + (uint64_t)g) * PG;
        if (at >= n->size) {
            break;
        }
        const size_t len = (size_t)MIN((off_t)PG, n->size - at);
        if (was == NULL || espix_node_get(l, n, was, len, at) != (ssize_t)len || memcmp(was, p->mem + g * PG, len) != 0) {
            p->lo = (p->hi == 0) ? g : p->lo;
            p->hi = g + 1;
        }
    }
}

size_t espix_pages_room(void)
{
    static size_t s_eighth;
    if (s_eighth == 0) {
        s_eighth = heap_caps_get_total_size(ESPIX_RAM) / 8;
    }
    /* Without PSRAM an eighth is all that files get, or two logins would leave them nothing. */
    const size_t keep = ESPIX_SIZE(s_eighth, 24 * 1024), most = ESPIX_SIZE(SIZE_MAX, s_eighth);
    const size_t left = heap_caps_get_free_size(ESPIX_RAM), used = espix_proc_pages_bytes();
    return MIN((left > keep) ? left - keep : 0, (most > used) ? most - used : 0);
}

/* Every page is compared before any is written: LittleFS copies the rest of the file at each turn from one to the other. */
static bool parts_flush(const lower_t *l, node_t *n, uint64_t from, uint64_t to, bool idle_only)
{
    if (l->memory) {
        return true;
    }
    uint8_t *was = NULL;
    const int start = part_from(n, from);
    int end = start;
    for (; end < n->nparts && n->parts[end].first < to; end++) {
        part_t *const p = &n->parts[end];
        p->lo = p->hi = 0;
        p->flushed = p->dirty && (!idle_only || part_idle(p));
        if (p->flushed) {
            was = (was != NULL) ? was : espix_malloc(PG);
            part_compare(l, n, p, from, to, was);
        }
    }
    heap_caps_free(was);
    bool ok = true;
    int why = errno;
    for (int i = start; i < end; i++) {
        const part_t *const p = &n->parts[i];
        const off_t at = (off_t)(p->first + (uint64_t)p->lo) * PG;
        if (p->hi == 0) {
            continue;
        }
        const size_t len = (size_t)MIN((off_t)(p->hi - p->lo) * PG, n->size - at);
        if (espix_vfs_refuse_ro(l) || espix_node_write(l, n, p->mem + p->lo * PG, len, at) != (ssize_t)len) {
            why = errno;
            ok  = false;
        }
    }
    errno = why;
    return ok;
}

bool espix_pages_flush(const lower_t *l, node_t *n, uint64_t off, uint64_t len)
{
    return parts_flush(l, n, off / PG, (off + len + PG - 1) / PG, false);
}

void espix_pages_trim(const lower_t *l, node_t *n)
{
    uint32_t held = 0;
    for (int i = 0; i < n->nparts; i++) {
        held += n->parts[i].count;
    }
    if (l->memory || (n->unlinked && held <= REMOVED_PAGES)) {
        return;
    }
    if (!parts_flush(l, n, 0, UINT64_MAX, true)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: a mapping's pages could not be written back: errno %d", n->path, errno);
    }
    int kept = 0;
    for (int i = 0; i < n->nparts; i++) {
        const part_t p = n->parts[i];
        /* One let go of since the flush looked at it waits for the next. */
        if (part_idle(&p) && (!p.dirty || p.flushed)) {
            espix_proc_page_put(p.mem, part_size(&p));
        } else {
            n->parts[kept++] = p;
        }
    }
    n->nparts = kept;
    if (kept == 0) {
        espix_pages_drop(n);
    }
}

void espix_pages_drop(node_t *n)
{
    for (int i = 0; i < n->nparts; i++) {
        espix_proc_page_put(n->parts[i].mem, part_size(&n->parts[i]));
    }
    heap_caps_free(n->parts);
    n->parts    = NULL;
    n->nparts   = 0;
    n->capparts = 0;
}

static bool part_room(node_t *n)
{
    if (n->nparts < n->capparts) {
        return true;
    }
    const int cap = n->capparts ? n->capparts * 2 : 8;
    part_t *const p = espix_realloc(n->parts, (size_t)cap * sizeof(*p));
    if (p != NULL) {
        n->parts    = p;
        n->capparts = cap;
    }
    return p != NULL;
}

/* Whether a part has what a mapping asks for: with an MMU, exactly that page; without, a block holding it all. */
static bool part_holds(const part_t *p, uint32_t first, uint32_t count)
{
#if CONFIG_ESPIX_UMODE
    return p->first == first && p->count == count;
#else
    return p->first <= first && count <= p->count - (first - p->first);
#endif
}

/* A new part, in its place among the others; zeros. NULL with errno. */
static part_t *part_new(node_t *n, uint32_t first, uint32_t count)
{
    const int i = part_from(n, first);
    part_t p = { .first = first, .count = count };
    p.mem = part_room(n) ? espix_proc_page_new(part_size(&p)) : NULL;
    if (p.mem == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    memmove(&n->parts[i + 1], &n->parts[i], (size_t)(n->nparts - i) * sizeof(p));
    n->parts[i] = p;
    n->nparts++;
    return &n->parts[i];
}

ssize_t espix_pages_put_at(node_t *n, const void *src, size_t size, off_t at)
{
    size_t done = 0;
    while (done < size) {
        size_t run = size - done;
        uint8_t *mem = espix_pages_at(n, at + (off_t)done, &run);
        if (mem == NULL) {
            const uint32_t page = (uint32_t)((at + (off_t)done) / PG);
            const part_t *const p = (espix_pages_room() >= PG) ? part_new(n, page, 1) : NULL;
            if (p == NULL) {
                errno = ENOSPC;
                break;
            }
            continue;
        }
        memmove(mem, (const uint8_t *)src + done, run);
        done += run;
    }
    if (done > 0) {
        n->size = MAX(n->size, at + (off_t)done);
    }
    return (done > 0) ? (ssize_t)done : -1;
}

#if !CONFIG_ESPIX_UMODE
/* A file in memory that was written page by page has to be one block to be mapped: those no mapping holds, joined. */
static bool parts_join(node_t *n, uint32_t first, uint32_t count)
{
    uint32_t from = first, to = first + count;
    const int i = part_from(n, first);
    int end = i;
    for (; end < n->nparts && n->parts[end].first < to; end++) {
        const part_t *const p = &n->parts[end];
        if (!part_idle(p)) {
            return false;
        }
        from = MIN(from, p->first);
        to   = MAX(to, p->first + p->count);
    }
    part_t all = { .first = from, .count = to - from };
    all.mem = (espix_pages_room() >= part_size(&all)) ? espix_proc_page_new(part_size(&all)) : NULL;
    if (all.mem == NULL) {
        return false;
    }
    for (int k = i; k < end; k++) {
        const part_t *const p = &n->parts[k];
        memcpy(all.mem + (size_t)(p->first - from) * PG, p->mem, part_size(p));
        espix_proc_page_put(p->mem, part_size(p));
    }
    n->parts[i] = all;
    memmove(&n->parts[i + 1], &n->parts[end], (size_t)(n->nparts - end) * sizeof(all));
    n->nparts -= end - i - 1;
    return true;
}
#endif

void *espix_pages_get(const lower_t *l, node_t *n, uint64_t off, size_t len, bool write)
{
    if (len == 0 || len > INT32_MAX - PG || off / PG > UINT32_MAX - len / PG - 1) {
        errno = ENOMEM;
        return NULL;
    }
    const uint32_t first = (uint32_t)(off / PG), count = (uint32_t)((len + PG - 1) / PG);
    const int i = part_from(n, first);
    if (i < n->nparts && n->parts[i].first < first + count) {
#if !CONFIG_ESPIX_UMODE
        if (l->memory && !part_holds(&n->parts[i], first, count)) {
            (void)parts_join(n, first, count);
        }
#endif
        part_t *const p = &n->parts[i];
        /* A block in the way of another shape is refused, as on Linux without an MMU. */
        if (!part_holds(p, first, count) || !espix_proc_page_get(p->mem, part_size(p))) {
            errno = EINVAL;
            return NULL;
        }
        p->dirty |= write;
        return p->mem + (size_t)(first - p->first) * PG;
    }

    if (l->memory && espix_pages_room() < (size_t)count * PG) {
        errno = ENOMEM;
        return NULL;
    }
    part_t *const p = part_new(n, first, count);
    if (p == NULL) {
        return NULL;
    }
    p->dirty = write;
    ssize_t got = 1;
    for (size_t at = 0; !l->memory && got > 0 && at < part_size(p); at += (size_t)MAX(got, 0)) {
        got = espix_node_get(l, n, p->mem + at, part_size(p) - at, (off_t)off + (off_t)at);
    }
    /* Never counts too many: it is new. */
    if (got < 0 || !espix_proc_page_get(p->mem, part_size(p))) {
        const int why = errno;
        espix_proc_page_put(p->mem, part_size(p));
        memmove(p, p + 1, (size_t)(&n->parts[n->nparts] - (p + 1)) * sizeof(*p));
        n->nparts--;
        errno = why;
        return NULL;
    }
    return p->mem;
}

void espix_pages_put(const lower_t *l, node_t *n, uint64_t off)
{
    const int i = part_from(n, off / PG);
    if (i < n->nparts && n->parts[i].first <= off / PG) {
        espix_proc_page_put(n->parts[i].mem, part_size(&n->parts[i]));
        espix_pages_trim(l, n);
    }
}
