/* A U-mode thread's TLS block, set up as picolibc's own would, and errno in it. */
#include "tls.h"
#include <stdint.h>
#include <string.h>

#ifdef ESPIX_LIBC_SO
#include "dl.h"

size_t _tls_size(void)
{
    return __espix_dl->tls_size;
}

size_t _tls_align(void)
{
    return __espix_dl->tls_align;
}

/* Each object's initial TLS at its offset from tp, the rest zero. */
void _init_tls(void *tls)
{
    const struct espix_dl *const dl = __espix_dl;
    memset(tls, 0, dl->tls_size);
    for (uint32_t i = 0; i < dl->nobj; i++) {
        const struct espix_dl_obj *const o = &dl->obj[i];
        const Elf32_Phdr *const ph = (const Elf32_Phdr *)o->phdr;
        for (uint32_t k = 0; k < o->phnum; k++) {
            if (ph[k].p_type == PT_TLS) {
                memcpy((char *)tls + o->tls_offset, (const void *)(o->base + ph[k].p_vaddr), ph[k].p_filesz);
            }
        }
    }
}

/* A TLS variable of the general-dynamic model: every object's block is static, at its offset from tp. */
typedef struct {
    unsigned long module, offset;
} tls_index;

void *__tls_get_addr(tls_index *ti)
{
    char *tp;
    __asm__("mv %0, tp" : "=r"(tp));
    return tp + __espix_dl->obj[ti->module - 1].tls_offset + ti->offset + 0x800;
}
#else
extern char __tdata_source[], __tdata_size[], __tbss_size[], __tbss_offset[];

void _init_tls(void *tls)
{
    memcpy(tls, __tdata_source, (uintptr_t)__tdata_size);
    memset((char *)tls + (uintptr_t)__tbss_offset, 0, (uintptr_t)__tbss_size);
}
#endif

void _set_tls(void *tls)
{
    __asm__ volatile("mv tp, %0" : : "r"(tls));
}

static __thread int t_errno;

/* errno, one per thread: the app's code and its libc reach it through this call. */
int *__errno(void)
{
    return &t_errno;
}
