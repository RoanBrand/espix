/*
 * U-mode apps on the S31: address spaces, the trap hooks, syscalls, exec. docs/USER-MODE.md.
 */
#pragma once

#include "sdkconfig.h"

#if CONFIG_ESPIX_UMODE

#include "riscv/rvruntime-frames.h"

#include "espix_posix.h"

void espix_um_init(void);

/* Whether an image is a U-mode executable (ET_EXEC) rather than a relocatable M-mode app. */
bool espix_um_is_exec(const uint8_t *image, size_t size);
/* The same question of a file, from its header alone. */
bool espix_um_file_is_exec(const char *path);

/* Loads and enters the app; returns only on failure to start, with a message for the session. */
const char *espix_um_exec(espix_proc_slot_t *slot);

/* proc_task()'s exit_jmp value for an exec in place: the old image is released and the new one loaded. */

/* fork and vfork from thread t at its syscall's frame f, the child on stack if it is not 0: its pid, or -errno. */
int32_t     espix_um_fork(espix_um_thread_t *t, const RvExcFrame *f, uint32_t stack, bool vfork);
/* A fork's child entering U where its parent's syscall returns; only a failure to start returns. */
const char *espix_um_fork_run(espix_proc_slot_t *slot);
/* exec's first half: path checked, and its program, arguments and environment the process's next; 0 or -errno. */
int32_t     espix_um_exec_prepare(espix_um_thread_t *t, const char *path, int argc, char **argv, char **envp);
/* The second: the process becomes that program. */
void        espix_um_exec_go(espix_um_thread_t *t) __attribute__((noreturn));
/* After an exec's jump home: the old image gone, close-on-exec descriptors closed, caught signals default. */
void        espix_um_exec_reset(espix_proc_slot_t *slot);


void espix_um_release(espix_proc_slot_t *slot);

/* The loaded library an address falls in (a fault's map): its path, copied into path, and its base. */
bool espix_um_lib_at(uint32_t addr, char *path, size_t len, uint32_t *base);

/* Ends the process with status: the calling thread leaves, and the main one tears the process down. */
void espix_um_exit_group(espix_um_thread_t *t, int status) __attribute__((noreturn));
/* The same for a signal: status 128 + sig, and wait() sees the signal. */
void espix_um_exit_sig(espix_um_thread_t *t, int sig) __attribute__((noreturn));
/* Ends the calling thread only; the main thread waits for the others first, and status is then the process's. */
void espix_um_thread_exit(espix_um_thread_t *t, int status) __attribute__((noreturn));
/* A new thread of t's process, returning 0 from the syscall at f on stack, with *tls its tp; its tid, or -errno. Its
 * tid is at ptid and at ctid before it runs, and the word at clear is zeroed and woken when it ends; each if not 0. */
int32_t espix_um_thread_create(espix_um_thread_t *t, const RvExcFrame *f, uint32_t stack, const uint32_t *tls,
                               uint32_t ptid, uint32_t ctid, uint32_t clear);

/* After an unmap: every other core drops asid's translations before the frames go. */
void espix_um_asid_shoot(uint32_t asid);
/* A thread of the address space satp, in U on the other core, takes a signal now rather than at its next tick. */
void espix_um_sig_nudge(uint32_t satp);

/* Futexes (umode_futex.c), private to a process: 0, -EAGAIN, -EINTR or -ETIMEDOUT. */
int32_t espix_um_futex_wait(espix_um_proc_t *p, uint32_t uaddr, uint32_t val, int64_t timeout_us);
/* How many waiters on uaddr were woken, at most n. */
int32_t espix_um_futex_wake(espix_um_proc_t *p, uint32_t uaddr, int32_t n);
/* The same, and at most move of those left wait on to instead; how many of both. */
int32_t espix_um_futex_requeue(espix_um_proc_t *p, uint32_t uaddr, int32_t n, int32_t move, uint32_t to);

/* Signals (umode_sig.c). Run on the thread's own task, in the trap a diverted return to U takes. */
void espix_um_sig_deliver(espix_um_thread_t *t, RvExcFrame *u);
void espix_um_sig_return(espix_um_thread_t *t, RvExcFrame *u);
/* A fault's signal to its handler; false when it is blocked or not caught, and ends the process. */
bool espix_um_sig_fault(espix_um_thread_t *t, RvExcFrame *u, int sig);
/* For proc.c's blocking calls: what ends the caller's wait, claimed from the process's pending set. */
espix_sigmask_t espix_um_sig_claim(espix_proc_slot_t *slot);
int      espix_um_termsig(const espix_proc_slot_t *slot);
/* Whether the calling thread blocks sig. */
bool     espix_um_sig_blocks(const espix_proc_slot_t *slot, int sig);
/* sig, which now does nothing, is no longer pending; under the table lock. */
void     espix_um_sig_discard(espix_um_thread_t *t, int sig);
int32_t  espix_um_sigsuspend(espix_um_thread_t *t, espix_sigmask_t mask);
int32_t  espix_um_raise(espix_um_thread_t *t, int sig);
/* sig to thread tid of t's process; -ESRCH when there is none. */
int32_t  espix_um_tkill(espix_um_thread_t *t, espix_pid_t tid, int sig);
/* sp is the caller's: its stack is not changed while it runs on it. */
int32_t  espix_um_sigaltstack(espix_um_thread_t *t, uint32_t sp, const struct espix_sigstack *set,
                              struct espix_sigstack *old);

/* The FPU's registers and fcsr, 33 words. */
void espix_um_fpu_save(void *area);
void espix_um_fpu_restore(const void *area);

/* Syscalls (umode_sys.c): the result for a0. */
int32_t espix_um_syscall(espix_um_thread_t *t, RvExcFrame *f);

/* Where a signal handler returns: an address never mapped, whose fault does rt_sigreturn, as Linux's vdso does it by a call. */
#define ESPIX_UM_SIGRET_PC 0x00000ff8u

/* The heap grows by brk up to here; lent memory, and mmap, live above it. */
#define ESPIX_UM_BRK_MAX 0x60000000u

/* The main thread's stack: 8 MB reserved under the top, mapped as touched; Linux's ulimit -s. */
#define ESPIX_UM_STACK_TOP  0x80000000u
#define ESPIX_UM_STACK_MAX  (8u * 1024u * 1024u)

/* Shared libraries' window, under the main stack and above every mmap: each library sits at one base in every process. */
#define ESPIX_UM_LIB_LOW    0x7B000000u
#define ESPIX_UM_LIB_HIGH   0x7F000000u

/* An ELF file's headers, as the loader reads them. */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} um_ehdr_t;

typedef struct {
    uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} um_phdr_t;

#define PT_LOAD_    1
#define PT_DYNAMIC_ 2
#define PT_TLS_     7

uint32_t espix_um_asid_alloc(void);
void     espix_um_asid_free(uint32_t asid);
/* Frames just written that the I-cache will fetch: written back, and its old lines dropped. */
void     espix_um_text_sync(void *frame);
/* The AMOs in an image's code, counted; with table, recorded (pc relative to the image, insn) and replaced. */
uint32_t espix_um_amo_scan(uint8_t *image, size_t size, uint32_t *table);

/* The dynamic linker (umode_dl.c): the libraries an executable names, loaded once and bound by name. */
typedef struct espix_um_dl espix_um_dl_t;
void        espix_um_dl_init(void);
/* p's libraries mapped and every object relocated, the executable at base (a PIE's); *dl is the start record. NULL, or why not. */
const char *espix_um_dl_link(espix_um_proc_t *p, const char *path, const uint8_t *image, size_t size,
                             uint32_t base, espix_um_dl_t **dl);
/* The start record written below *top on the user stack, which moves down past it: its address, or 0; *phdr the executable's program headers there. */
uint32_t    espix_um_dl_put(espix_um_as_t *as, const espix_um_dl_t *dl, uint32_t *top, uint32_t *phdr);
void        espix_um_dl_free(espix_um_dl_t *dl);
/* A fork's child holds its parent's libraries too; exec and exit give them back. */
void        espix_um_dl_fork(espix_um_proc_t *p, espix_um_proc_t *cp);
void        espix_um_dl_release(espix_um_proc_t *p);
/* The instruction of an AMO a library of p's had at pc, which the loader replaced. */
bool        espix_um_dl_amo(espix_um_proc_t *p, uint32_t pc, uint32_t *insn);

/* Address spaces (umode_mm.c). Frames are 4 KiB of PSRAM; a physical address is the pointer. */
void           espix_um_frames_init(void);
/* Frames carved and not in use, which the heap counts as taken. */
uint32_t       espix_um_frames_spare(void);
/* A zeroed frame, counted once; each count is a table that maps it or whoever else keeps it, and it is freed with the last. */
void          *espix_um_frame_new(void);
bool           espix_um_frame_get(void *frame);
void           espix_um_frame_put(void *frame);
unsigned       espix_um_frame_refs(void *frame);
/* A frame a shared text keeps, or no longer: copied before it is written, whoever maps it. */
void           espix_um_frame_text(void *frame, bool on);
espix_um_as_t *espix_um_as_new(uint32_t asid);
/* A copy for a fork's child: private pages copy-on-write, shared ones the same frames. NULL without memory. */
espix_um_as_t *espix_um_as_fork(espix_um_as_t *src, uint32_t asid);
/* Another process on it (a vfork's child); put is true when that freed it, its ASID then the caller's to free. */
espix_um_as_t *espix_um_as_get(espix_um_as_t *as);
bool           espix_um_as_put(espix_um_as_t *as, uint32_t *pages);
uint32_t       espix_um_as_asid(const espix_um_as_t *as);
/* Where the table keeps its count of resident pages, which outlives it: the process's slot. */
void           espix_um_as_count(espix_um_as_t *as, uint32_t *pages);
void           espix_um_as_free(espix_um_as_t *as);
uint32_t       espix_um_as_satp(const espix_um_as_t *as);
void          *espix_um_map_new(espix_um_as_t *as, uint32_t va, uint32_t pte_flags);
/* An existing frame mapped at va too, its count raised: an image's shared text. */
bool           espix_um_map_frame(espix_um_as_t *as, uint32_t va, void *frame, uint32_t pte_flags);

/*
 * Kernel memory lent to the app: len bytes from page-aligned k, mapped whole at a free address
 * above the heap's limit; the address, or 0. Unmapped, release(obj) runs once no kernel call
 * holds a pointer into it; false if nothing is lent at va.
 */
uint32_t espix_um_map_lent(espix_um_as_t *as, void *k, size_t len, uint32_t pte_flags);
bool     espix_um_unmap_lent(espix_um_as_t *as, uint32_t va, void (*release)(void *), void *obj);

/* A range mapped zeroed page by page as it is touched, after any region its first page is in. */
bool     espix_um_region_add(espix_um_as_t *as, uint32_t start, uint32_t end, uint32_t pte_flags);

/*
 * mmap's work, on PTE permissions: how holds ESPIX_MAP_* flags; kfd, the region's own descriptor, or
 * -1 for zero pages. The address, or -errno. A file's pages are the ones all its mappings share
 * (espix_fs_page()), mapped as touched; a private mapping's are copied when written.
 */
int32_t espix_um_mmap(espix_um_as_t *as, uint32_t addr, uint32_t len, uint32_t pte_flags, uint32_t how,
                      int kfd, uint64_t off);
int32_t espix_um_munmap(espix_um_as_t *as, uint32_t start, uint32_t len);
int32_t espix_um_mprotect(espix_um_as_t *as, uint32_t start, uint32_t len, uint32_t pte_flags);
/* With drop, the pages go and are refilled when next touched (MADV_DONTNEED). */
int32_t espix_um_madvise(espix_um_as_t *as, uint32_t start, uint32_t len, bool drop);
int32_t espix_um_msync(espix_um_as_t *as, uint32_t start, uint32_t len);
/* vec[i] 1 for each of npages from start a frame backs; -ENOMEM at a page nothing reserves. */
int32_t espix_um_mincore(espix_um_as_t *as, uint32_t start, uint32_t npages, uint8_t *vec);
/* At the process's end, before the owned-fd sweep: files unmapped, their descriptors closed. */
void    espix_um_unmap_files(espix_um_as_t *as);
void     espix_um_brk_init(espix_um_as_t *as, uint32_t base);
/* Moves the break to want if it can; the break either way, as Linux's brk returns it. */
uint32_t espix_um_brk(espix_um_as_t *as, uint32_t want);

/* A page fault the app took: true when it was a reserved page, now mapped, and the app can resume. */
bool  espix_um_fault(espix_um_as_t *as, uint32_t va, uint32_t need);
/* Whether the address is one a region should have mapped: a bad address or no memory. */
bool  espix_um_va_reserved(espix_um_as_t *as, uint32_t va, uint32_t need);


#endif /* CONFIG_ESPIX_UMODE */
