/* The kernel's start record (struct espix_dl) and the auxv it came in. */
#pragma once
#include <elf.h>
#include "espix_syscall.h"

extern const struct espix_dl *__espix_dl __attribute__((visibility("hidden")));

/* Before anything reads them: the auxv follows envp's NULL. */
void __espix_dl_init(char **envp) __attribute__((visibility("hidden")));
