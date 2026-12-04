/* A U-mode app's start: TLS, the standard streams, constructors, then main(). */
#include "dl.h"
#include "tls.h"
#include <stdio-bufio.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>


static char s_inbuf[64], s_outbuf[256], s_errbuf[64];
static struct __file_bufio s_stdin  = FDEV_SETUP_BUFIO(0, s_inbuf, sizeof(s_inbuf), read, write,
                                                       lseek, close, _FDEV_SETUP_READ, 0);
static struct __file_bufio s_stdout = FDEV_SETUP_BUFIO(1, s_outbuf, sizeof(s_outbuf), read, write,
                                                       lseek, close, _FDEV_SETUP_WRITE, __BLBF);
static struct __file_bufio s_stderr = FDEV_SETUP_BUFIO(2, s_errbuf, sizeof(s_errbuf), read, write,
                                                       lseek, close, _FDEV_SETUP_WRITE, __BLBF);
FILE *stdin  = &s_stdin.xfile.cfile.file;
FILE *stdout = &s_stdout.xfile.cfile.file;
FILE *stderr = &s_stderr.xfile.cfile.file;

char **environ;

static void flush_std(void)
{
    fflush(stdout);
    fflush(stderr);
}

#ifdef ESPIX_LIBC_SO

typedef void (*fn_t)(void);

/* libc.so's own dynamic section: its destructors are exit()'s to run. */
extern const Elf32_Dyn _DYNAMIC[] __attribute__((visibility("hidden")));

static uint32_t dyn_val(const struct espix_dl_obj *o, int32_t tag)
{
    for (const Elf32_Dyn *d = (const Elf32_Dyn *)o->dynamic; d != NULL && d->d_tag != DT_NULL; d++) {
        if (d->d_tag == tag) {
            return d->d_un.d_val;
        }
    }
    return 0;
}

static void run(const struct espix_dl_obj *o, int32_t array, int32_t size, int backwards)
{
    const uint32_t at = dyn_val(o, array), n = dyn_val(o, size) / sizeof(fn_t);
    fn_t *const f = (fn_t *)(o->base + at);
    for (uint32_t i = 0; at != 0 && i < n; i++) {
        f[backwards ? n - 1 - i : i]();
    }
}

/* exit()'s: libc.so's own destructors, atexit's runner among them. */
void __libc_fini_array(void)
{
    for (uint32_t i = 0; i < __espix_dl->nobj; i++) {
        if ((const Elf32_Dyn *)__espix_dl->obj[i].dynamic == _DYNAMIC) {
            run(&__espix_dl->obj[i], DT_FINI_ARRAY, DT_FINI_ARRAYSZ, 1);
        }
    }
}

/* At exit: the executable's destructors, then each library's in load order. */
static void fini_all(void)
{
    for (uint32_t i = 0; i < __espix_dl->nobj; i++) {
        if ((const Elf32_Dyn *)__espix_dl->obj[i].dynamic != _DYNAMIC) {
            run(&__espix_dl->obj[i], DT_FINI_ARRAY, DT_FINI_ARRAYSZ, 1);
        }
    }
}

/* What a dynamic executable's start calls (user/crt1.c): constructors run last-loaded first, the executable's last. */
void __libc_start_main(int (*main)(int, char **, char **), int argc, char **argv, char **envp)
{
    __espix_dl_init(envp);
    const struct espix_dl *const dl = __espix_dl;
    const size_t align = (dl->tls_align > 16) ? dl->tls_align : 16;
    char block[dl->tls_size + align];       /* the main thread's TLS, for as long as main() runs */
    void *const tls = (void *)(((uintptr_t)block + align - 1) & ~(uintptr_t)(align - 1));
    _init_tls(tls);
    _set_tls(tls);
    environ = envp;
    run(&dl->obj[0], DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, 0);
    for (uint32_t i = dl->nobj; i-- > 0;) {
        run(&dl->obj[i], DT_INIT_ARRAY, DT_INIT_ARRAYSZ, 0);
    }
    atexit(flush_std);
    atexit(fini_all);
    exit(main(argc, argv, envp));
}

#else

/* The main thread's TLS block; libespix keeps errno there (tls.c). */
static char s_tls[256] __attribute__((aligned(16)));

int main(int argc, char **argv, char **envp);
void __libc_init_array(void);

void __espix_start(int argc, char **argv, char **envp)
{
    __espix_dl_init(envp);
    if (_tls_size() > sizeof(s_tls)) {
        static const char msg[] = "libespix: TLS larger than the main thread's block\n";
        write(2, msg, sizeof(msg) - 1);
        _exit(127);
    }
    _init_tls(s_tls);
    _set_tls(s_tls);
    environ = envp;
    __libc_init_array();
    atexit(flush_std);
    exit(main(argc, argv, envp));
}

#endif
