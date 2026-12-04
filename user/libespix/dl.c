/* getauxval() and dl_iterate_phdr(), from the auxv and the kernel's start record. */
#include "dl.h"
#include <errno.h>
#include <link.h>
#include <sys/auxv.h>

const struct espix_dl *__espix_dl;
static const unsigned long *s_auxv;

static const unsigned long *aux_find(unsigned long type)
{
    for (const unsigned long *a = s_auxv; a != NULL && a[0] != AT_NULL; a += 2) {
        if (a[0] == type) {
            return a;
        }
    }
    return NULL;
}

/* Before TLS is set up: nothing here touches errno. */
void __espix_dl_init(char **envp)
{
    char **e = envp;
    while (*e != NULL) {
        e++;
    }
    s_auxv = (const unsigned long *)(e + 1);
    const unsigned long *const a = aux_find(ESPIX_AT_DL);
    __espix_dl = (a != NULL) ? (const struct espix_dl *)a[1] : NULL;
}

unsigned long getauxval(unsigned long type)
{
    const unsigned long *const a = aux_find(type);
    if (a == NULL) {
        errno = ENOENT;
        return 0;
    }
    return a[1];
}

int dl_iterate_phdr(int (*cb)(struct dl_phdr_info *info, size_t size, void *data), void *data)
{
    char *tp;
    __asm__("mv %0, tp" : "=r"(tp));
    for (uint32_t i = 0; __espix_dl != NULL && i < __espix_dl->nobj; i++) {
        const struct espix_dl_obj *const o = &__espix_dl->obj[i];
        const Elf32_Phdr *const ph = (const Elf32_Phdr *)o->phdr;
        struct dl_phdr_info info = {
            .dlpi_addr  = o->base,
            .dlpi_name  = (i == 0) ? "" : (const char *)o->name,
            .dlpi_phdr  = ph,
            .dlpi_phnum = (Elf32_Half)o->phnum,
            .dlpi_adds  = __espix_dl->nobj,
        };
        for (uint32_t k = 0; k < o->phnum; k++) {
            if (ph[k].p_type == PT_TLS) {
                info.dlpi_tls_modid = i + 1;
                info.dlpi_tls_data  = tp + o->tls_offset;
            }
        }
        const int r = cb(&info, sizeof(info), data);
        if (r != 0) {
            return r;
        }
    }
    return 0;
}
