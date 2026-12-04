/* A U-mode thread's TLS block: its size and alignment, and its setup (tls.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef ESPIX_LIBC_SO
/* Every object's TLS, laid out by the kernel (struct espix_dl). */
size_t _tls_size(void);
size_t _tls_align(void);
#else
/* The executable's alone (user/uapp.ld). */
extern char __tls_size[], __tls_align[];

static inline size_t _tls_size(void)  { return (size_t)(uintptr_t)__tls_size; }
static inline size_t _tls_align(void) { return (size_t)(uintptr_t)__tls_align; }
#endif

void _init_tls(void *tls);
void _set_tls(void *tls);
