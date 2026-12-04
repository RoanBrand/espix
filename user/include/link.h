/* The objects a process was loaded with, as glibc's and musl's <link.h> list them. */
#pragma once
#include <elf.h>
#include <stddef.h>

#define ElfW(type) Elf32_##type

#ifdef __cplusplus
extern "C" {
#endif

struct dl_phdr_info {
    Elf32_Addr        dlpi_addr;    /* added to the object's own addresses */
    const char       *dlpi_name;
    const Elf32_Phdr *dlpi_phdr;
    Elf32_Half        dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t            dlpi_tls_modid;
    void             *dlpi_tls_data;
};

/* Calls cb for each object, the executable first, until it returns nonzero; that value, or 0. */
int dl_iterate_phdr(int (*cb)(struct dl_phdr_info *info, size_t size, void *data), void *data);

#ifdef __cplusplus
}
#endif
