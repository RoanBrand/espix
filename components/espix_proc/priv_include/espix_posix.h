/*
 * A POSIX app's process in the kernel, with an MMU or without: its descriptor table, sockets,
 * surfaces and streams, and the user-memory access the syscalls make. A U-mode app on the S31
 * (espix_umode.h) has an address space behind it; an app without one passes its own pointers,
 * which are checked for range and used as they are. docs/USER-MODE.md.
 */
#pragma once

#include "sdkconfig.h"

#include <dirent.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "espix_proc_priv.h"
#include "espix_syscall.h"

typedef struct espix_um_as espix_um_as_t;

#define ESPIX_UM_FDS ESPIX_OPEN_MAX

enum { ESPIX_UM_FD_FREE, ESPIX_UM_FD_STD, ESPIX_UM_FD_FILE, ESPIX_UM_FD_DIR, ESPIX_UM_FD_SOCK };

/* A std that is the terminal itself, read and written: /dev/tty. */
#define ESPIX_UM_TTY 3

/* A socket, shared by the descriptors dup made of it. lwIP's is always non-blocking: the app's blocking is ours. */
typedef struct {
    int      kfd;           /* lwIP's, or -1 */
    struct espix_unix *un;  /* or a Unix one */
    struct espix_unix *nl;  /* whose other end is the kernel's: a NETLINK_ROUTE socket, */
    uint32_t nl_port;       /* and its address, */
    bool     is_tun;        /* or an open /dev/net/tun, */
    void    *tun;           /* and the interface it has become */
    bool     creds;         /* SO_PASSCRED */
    int      refs;          /* atomic */
    int      type;          /* SOCK_STREAM, SOCK_DGRAM or SOCK_RAW */
    bool     nonblock;
    bool     connecting;    /* a blocking connect a signal cut short, finished by the next */
    bool     connected;     /* once was, so lwIP's ENOTCONN means the peer has gone */
    int64_t  rcv_us, snd_us;    /* SO_RCVTIMEO, SO_SNDTIMEO; 0 waits for ever */
    uint32_t no;                /* um_sock_no(): fstat()'s st_ino */
} espix_um_sock_t;

/* One of a process's descriptors: a number only it can name, behind which is a kernel object. */
typedef struct {
    uint8_t kind;
    bool    cloexec;
    union {
        int  std;   /* which of the process's three streams, or ESPIX_UM_TTY */
        int  kfd;   /* the kernel's descriptor */
        DIR *dir;
        espix_um_sock_t *sock;
    };
    union {
        char             *dir_path; /* a directory's absolute path, for openat(); this entry's own */
        struct espix_tty *tty;      /* a std's terminal, held, when it came from another process; NULL for the process's */
    };
    int    *refs;       /* a file's: the descriptors sharing kfd, across dup and fork, as Linux's open file */
} espix_um_fd_t;

struct espix_um_text;
struct espix_um_lib;

#define ESPIX_UM_WHY_LEN 112

/* The read-only segments of its own image a process shares with others running it. */
#define ESPIX_UM_TEXTS 2

enum { ESPIX_UM_OBJ_FREE, ESPIX_UM_OBJ_SURFACE, ESPIX_UM_OBJ_AUDIO, ESPIX_UM_OBJ_GFX };

/* A screen or window, a gfx surface or an audio stream the process holds, by handle; a call using it holds a reference. */
typedef struct {
    uint8_t  kind;
    bool     closed;    /* its handle is gone; the last reference ends it */
    int      refs;
    void    *obj;
    uint32_t va;        /* a surface's pixels in the app */
} espix_um_obj_t;

/* Handles come in blocks, made as they are needed: a game keeps a surface for each picture. */
#define ESPIX_UM_OBJ_BLOCK  16
#define ESPIX_UM_OBJ_BLOCKS 32

/* A U-mode process: what its threads share. */
typedef struct {
    espix_um_as_t     *as;
    SemaphoreHandle_t  lock;        /* the descriptor table, the thread count and the exit */
    espix_um_fd_t      fds[ESPIX_UM_FDS];
    int                threads;     /* live, the main one included; a leaving thread notifies the main one */
    bool               exiting;     /* every thread is ending; the main one ends the process */
    int                exit_status;
    uint8_t            exit_sig;    /* the signal behind exit_status, or 0 */
    bool               exec;        /* the exit is an exec: the main thread loads the new image */
    struct espix_um_vfork *vfork;   /* a vfork's child: its parent waits until this process lets go of its memory */
    uint32_t          *amos;        /* each AMO the loader replaced: its pc and the instruction, by pc */
    uint32_t           amo_count;
    espix_um_obj_t    *objs[ESPIX_UM_OBJ_BLOCKS];   /* under lock; a block stays where it is */
    struct espix_um_text *text[ESPIX_UM_TEXTS];
    uint8_t            ntext;
    struct espix_um_lib **libs;     /* the shared libraries it maps, each held */
    uint8_t            nlibs;
    char              *why;         /* why its exec failed, for the message that says so (ESPIX_UM_WHY_LEN) */
} espix_um_proc_t;

/* What the trap exit needs to resume a thread in U-mode; internal RAM, read on the interrupt path. */
typedef struct {
    uint32_t           satp;
    uint32_t           ktp;   /* the task's own tp, which kernel code needs back on every entry */
    espix_um_proc_t   *proc;
    espix_proc_slot_t *slot;
    void              *task;  /* its FreeRTOS task, the FPU owner to compare with */
    bool               diverted;    /* the return to U went to UM_KICK_PC instead of sig_pc */
    bool               gone;        /* the main thread after pthread_exit: takes no signal */
    bool               suspended;   /* in sigsuspend, with sig_saved the mask to go back to */
    bool               sys_intr;    /* the syscall just made returned -EINTR */
    uint32_t           sig_pc;
    espix_sigmask_t    sig_blocked;
    espix_sigmask_t    sig_pending; /* this thread's alone: sent to it, or claimed from the process's; under the table lock */
    espix_sigmask_t    sig_saved;
    struct espix_sigstack altstack; /* where an SA_ONSTACK handler runs; size 0 for none */
    uint32_t           sys_nr, sys_a0;  /* the last syscall, to restart it under SA_RESTART */
    espix_pid_t        tid;
    uint32_t           clear_tid;   /* holds the tid while the thread runs, zeroed and woken when it ends */
    uint32_t           robust;      /* its struct espix_robust_list, or 0 */
    uint32_t           fpu[33];     /* f0-f31 and fcsr, its own, saved on a trap */
    bool               fpu_used;    /* it has run FP code; the FPU state is not zero */
    jmp_buf           *exit_jmp;    /* a thread's way out; NULL for the main thread, which ends the process */
    struct espix_um_start *start;   /* where a new thread enters U */
} espix_um_thread_t;

/* What a pointer is pinned for, as the PTE bits name it; RISC-V's own where they exist. */
#if CONFIG_IDF_TARGET_ARCH_RISCV
#include "riscv/encoding.h"
#else
#define PTE_R     0x002
#define PTE_W     0x004
#define PTE_X     0x008
#endif

/* Before the owned-fd sweep: the process's descriptors, closed while their numbers are still its own. */
void espix_um_close_fds(espix_proc_slot_t *slot);
/* Its surfaces and audio streams, ended once its threads are gone (umode_gfx.c). */
void espix_um_objs_release(espix_um_proc_t *p);
void    espix_um_fds_init(espix_um_proc_t *p);
void    espix_um_fds_redirect(espix_um_proc_t *p, espix_proc_app_t *app);   /* 0-2 as its command line has them */
/* A fork's descriptors: each file its own kernel descriptor, sockets and pipes shared; 0 or -errno. */
int32_t espix_um_fds_fork(espix_um_proc_t *from, espix_um_proc_t *to);
/* Every descriptor of p closed; those marked close-on-exec. */
void    espix_um_fds_drop(espix_um_proc_t *p);
void    espix_um_fds_cloexec(espix_um_proc_t *p);
/*
 * The kernel's pointer to user va, mapping a reserved page on the way; NULL if need is not allowed.
 * The frame stays allocated, even if another thread unmaps it, until espix_um_user_unpin().
 */
void *espix_um_user_pin(espix_um_as_t *as, uint32_t va, uint32_t need);
void  espix_um_user_unpin(espix_um_as_t *as);
/*
 * User memory, a page at a time: 0 or -EFAULT; a string's length, or -EFAULT or -ENAMETOOLONG.
 * A NULL address space is an app without one, whose pointers are range-checked and used as they are.
 */
int espix_um_copyin(espix_um_as_t *as, void *dst, uint32_t uva, size_t n);
int espix_um_copyout(espix_um_as_t *as, uint32_t uva, const void *src, size_t n);
int espix_um_strin(espix_um_as_t *as, char *dst, uint32_t uva, size_t size);

/* Whether a mapping shares the memory at va with other processes. */
bool espix_um_shares(espix_um_as_t *as, uint32_t va);

/* Futexes (umode_futex.c), op with ESPIX_FUTEX_PRIVATE or without: 0, -EAGAIN, -EINTR, -ETIMEDOUT, or -ESRCH without an owner. */
int32_t espix_um_futex_wait(espix_um_proc_t *p, uint32_t uaddr, uint32_t op, uint32_t val, int64_t timeout_us);
/* How many waiters on uaddr were woken, at most n, and how many more, at most move, wait on `to` instead. */
int32_t espix_um_futex_wake(espix_um_proc_t *p, uint32_t uaddr, uint32_t op, int32_t n, int32_t move, uint32_t to);

/* What a thread that ends does with its robust list: each lock it still has is marked, and somebody waiting for it woken. */
void espix_um_futex_robust(espix_um_thread_t *t);

/* A process's syscall state: a U-mode app's main thread, or an M-mode POSIX app's (posix.c); NULL for neither. */
espix_um_thread_t *espix_posix_thread_of(espix_proc_slot_t *slot);
/* The calling M-mode app's, made on its first syscall; NULL without memory or a process. */
espix_um_thread_t *espix_posix_self(void);
/* An M-mode POSIX app's, after its descriptors are closed. */
void               espix_posix_release(espix_proc_slot_t *slot);
/*
 * mmap without an MMU (posix.c): a zeroed block of the process's arena, a file's bytes read into it; a
 * shared writable file's written back by msync, munmap and the process's end. kfd is the mapping's own.
 */
int32_t espix_posix_mmap(espix_um_thread_t *t, uint32_t len, bool shared, bool writable, int kfd, uint64_t off);
int32_t espix_posix_munmap(espix_um_thread_t *t, uint32_t addr, uint32_t len);
/* msync with sync; madvise(DONTNEED) with drop; and with neither, whether the range is mapped. */
int32_t espix_posix_mrange(espix_um_thread_t *t, uint32_t addr, uint32_t len, bool sync, bool drop);
void    espix_posix_unmap_all(espix_um_thread_t *t);

/* exec in place without an MMU: checked and committed, then the old program ends and proc_task() loads the new one. */
int32_t espix_posix_exec_prepare(espix_um_thread_t *t, const char *path, int argc, char **argv, char **envp);
void    espix_posix_exec_go(espix_um_thread_t *t) __attribute__((noreturn));
void    espix_posix_exec_reset(espix_proc_slot_t *slot);

/* vfork without an MMU: the child's state and the parent's resume point; the child on the parent's task; its end. */
int32_t espix_posix_vfork_prepare(espix_um_thread_t *t);
int32_t espix_posix_vfork_enter(espix_um_thread_t *t, uint32_t jb);
void    espix_posix_vfork_exit(espix_proc_slot_t *slot, int status) __attribute__((noreturn));
/* A process's stdio back onto its descriptors 0-2, once proc_task() has made its session streams. */
void    espix_posix_std_reroute(espix_proc_slot_t *slot);

/* The rt_sig* calls, for either kind of process: masks and actions the kernel's (espix_sigbit()), 0 or -errno. */
int32_t  espix_sig_action(espix_um_thread_t *t, int sig, const espix_sigact_t *act, espix_sigact_t *old);
int32_t  espix_sig_procmask(espix_um_thread_t *t, int how, const espix_sigmask_t *set, espix_sigmask_t *old);
espix_sigmask_t espix_sig_pending(espix_um_thread_t *t);
int32_t  espix_sig_suspend(espix_um_thread_t *t, espix_sigmask_t mask);
/* A signal of set taken for one, -EAGAIN after ms (< 0: never), or -EINTR when another came. */
int32_t  espix_sig_timedwait(espix_um_thread_t *t, espix_sigmask_t set, int ms, struct espix_siginfo *info);
/*
 * The lowest pending signal of want, t's own before the process's, no longer pending, and who sent it; 0 with none.
 * t may be NULL. Under the lock.
 */
int espix_sig_take_locked(espix_proc_slot_t *slot, espix_um_thread_t *t, espix_sigmask_t want, espix_sigfrom_t *from);
/* sig made pending for thread `to`, or with NULL the process, from whom; false when a queue it needs is full. */
bool espix_sig_post_locked(espix_proc_slot_t *slot, espix_um_thread_t *to, int sig, const espix_sigfrom_t *from);
/* What waits for thread t is let go of, as it ends; with NULL, all there is for the process. */
void espix_sig_forget_locked(espix_proc_slot_t *slot, const espix_um_thread_t *t);
/* What Linux passes a SA_SIGINFO handler: who sent it, or a fault's address. */
struct espix_siginfo espix_siginfo_from(int sig, const espix_sigfrom_t *from);
struct espix_siginfo espix_siginfo_fault(int sig, uint32_t addr);

/* Descriptor fd's read (or with out, write) of len bytes, for stdio routed through the table; bytes or -errno. */
int32_t espix_posix_rw(espix_um_thread_t *t, int fd, void *buf, size_t len, bool out);
/* The syscall an app without an address space makes: a direct call, the number then a0-a5. */
int32_t espix_posix_syscall(uint32_t nr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
                            uint32_t a5);

/* An app without an address space: whether [va, va + n) is memory it may name; its pointers, checked. */
bool  espix_posix_range_ok(uint32_t va, size_t n);
void *espix_posix_pin(uint32_t va);
int   espix_posix_copyin(void *dst, uint32_t uva, size_t n);
int   espix_posix_copyout(uint32_t uva, const void *src, size_t n);
int   espix_posix_strin(char *dst, uint32_t uva, size_t size);
