/* Internal to the espix_proc component: the process table representation
 * shared between proc.c (table, wait, kill) and exec.c (loading and running). */
#pragma once

#include <setjmp.h>     /* jmp_buf: how an app's exit() gets home */

#if CONFIG_ESPIX_UMODE
/* Without the FPU's registers: a kernel task that touches those is pinned to its core for good. */
int  espix_setjmp(jmp_buf jb) __attribute__((returns_twice));
void espix_longjmp(jmp_buf jb, int val) __attribute__((noreturn));
#else
#define espix_setjmp  setjmp
#define espix_longjmp longjmp
#endif
#include <stdio.h>      /* FILE: the process's own stdin, stdout and stderr */
#include <sys/select.h> /* fd_set, for espix_abi_select() */

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "esp_elf.h"
#include "multi_heap.h"   /* the private heap an app's arena is carved into */

#include "espix_proc.h"
#include "espix_sigset.h"
#include "espix_task.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_PROC_MAX CONFIG_ESPIX_PROC_MAX

/* Room for an app to add variables of its own beyond what it inherited. */
#define ESPIX_PROC_ENV_ADDED_MAX 8

/*
 * An app's threads find their process in TLS slot ESPIX_TLS_PROC_IDX (espix_kernel.h).
 *
 * It is the right home for this because the value is per *task*: an app thread
 * cannot be identified by a task handle (a handle is the address of a TCB, and
 * FreeRTOS hands a dead task's TCB to the next task created), but a pointer
 * read out of the current task's own TLS cannot be another task's at all. See
 * abi_pthread.c.
 */

/*
 * How many blocks one process may have escape its arena. A request that cannot
 * be carved a region for -- it sits within the region bookkeeping's worth of the
 * pool's largest block -- is taken from the global heap instead and recorded, so
 * that the exit and kill paths can return it. Four, and a fifth is refused with
 * the reason.
 */
#define ESPIX_PROC_MAX_ESCAPED 4

#if CONFIG_FREERTOS_TASK_NOTIFICATION_ARRAY_ENTRIES <= ESPIX_NOTIFY_SIG_IDX
#error "CONFIG_FREERTOS_TASK_NOTIFICATION_ARRAY_ENTRIES must be greater than ESPIX_NOTIFY_SIG_IDX. Delete sdkconfig.<target> so it is regenerated from sdkconfig.defaults."
#endif

/*
 * An app's own memory: a small list of private heaps carved out of PSRAM.
 *
 * An app's malloc() used to be the firmware's, so nothing could say what the
 * app had allocated and nothing could give it back when the app ended -- two
 * Doom runs left 571 KB of a 13.2 MB pool free, and only a reboot returned it.
 * A region is the answer: one heap per process, made on demand and sized to the
 * request that failed, so teardown is a few frees rather than a walk of every
 * block. The whole design, and the hazards it carries, is in
 * docs/APP-MEMORY.md; the code is abi_alloc.c, which owns the seam.
 *
 * The list has no fixed size. It had one -- four, then eight -- and that was a
 * bug: a request that will not fit beside an earlier block takes a region of
 * its own, so repeated allocations of a similar size need one region each, and
 * a fixed list turns "the process is busy" into malloc() returning NULL with
 * megabytes free. PSRAM is the real limit; the index grows on demand, costs 12
 * bytes a region, and is kept in PSRAM rather than internal. See abi_alloc.c.
 *
 * 'base' and 'size' exist for the range test alone: free() tells a region
 * pointer from a global one by asking whether the address is inside a region,
 * and that comparison is also the classification the whole design rests on.
 */

typedef struct {
    multi_heap_handle_t heap;
    void               *base;
    size_t              size;
} espix_app_region_t;

/*
 * The part of a process only an ELF app has. See espix_proc_slot_t.app.
 */
typedef struct {
    esp_elf_t elf;
    bool      elf_valid;
    uint8_t  *image;        /* raw file bytes, freed once the ELF is torn down */

    /* argv storage: one allocation holding the char* array followed by the
     * argument strings, so the whole vector frees in one call. */
    void  *argv_block;
    int    argc;
    char **argv;

    /* The environment this process inherited, same packing as argv_block: the
     * char* array then the strings, one free() for the lot. Built at spawn
     * from the system environment and the session's exports (copy_env), so
     * nothing is shared with the session it came from. NULL when empty. */
    void  *env_block;
    char **envp;

    /*
     * Variables the app added with setenv() after it started, kept apart from
     * the inherited block rather than merged into it: that block is one
     * allocation with interior pointers, so growing it would invalidate every
     * char* the app is already holding onto from a previous getenv().
     */
    char  *env_added[ESPIX_PROC_ENV_ADDED_MAX];
    int    env_added_count;

    /* The program's absolute path, for loading it and for the messages that
     * say which one failed. */
    char path[ESPIX_PATH_MAX];

    /*
     * The process's working directory, so a relative path an app hands to
     * fopen() means what it would on any Unix.
     *
     * Per process, not per session, and seeded from the spawning session: an
     * app's chdir() must not move the shell that started it, which is what
     * fork/exec gives you everywhere else.
     *
     * This is only reachable because espix owns the root VFS -- ESP-IDF's
     * chdir() is an ENOSYS stub and its getcwd() always answers "/", but
     * espix's VFS receives the caller's path verbatim and resolves it itself,
     * so IDF's stubs never come into it. Here rather than in
     * espix_proc_info_t for the usual reason: that struct is bulk-copied onto
     * callers' stacks.
     */
    char cwd[ESPIX_PATH_MAX];

    /*
     * The process's root: a directory it may not resolve a path outside of.
     * Empty for the overwhelming majority of processes, which are unconfined.
     *
     * This answers the question permissions cannot. A uid decides whether a
     * path may be *opened*; it never stops the path being *named*, and espix's
     * mode rule hands out 0755 directories and 0644 files, so a service account
     * can walk the whole tree and read nearly all of it. A root is the other
     * default: nothing is reachable except what was handed over.
     *
     * Restriction rather than chroot -- paths stay globally absolute, so the
     * process sees /srv/www/db and not /db. Real chroot needs getcwd()
     * translation and, more to the point, needs mounts: a jail with no /bin, no
     * /etc and no /tmp is not somewhere a program can run, and bind mounts are
     * what would fill it. See docs/ROADMAP.md; the mount table is the
     * precondition, and this is what is useful without it.
     *
     * Beside cwd rather than in espix_proc_info_t for the same reason cwd is.
     */
    char root[ESPIX_PATH_MAX];

    /*
     * Whether `root` is being enforced yet. Set once, by the process's own task,
     * after its ELF is loaded and immediately before its entry point is called.
     *
     * The delay is not an implementation detail, it is the semantics: espix
     * opens the binary, and the *app* is what gets confined. execve(2) draws
     * the line in the same place -- the image is read through the caller's view
     * of the filesystem, and only the new program runs in the new one. Arming
     * at spawn instead means the loader is confined too, and a rooted process
     * can never be given a program from outside its root, which makes -R
     * useless without a copy of every binary in every jail.
     *
     * Raising privilege around the load would have been the other way to get
     * there, and it is wrong: privilege bypasses the permission check as well,
     * so `confine ... /home/someone/private` would load a file the caller may
     * not read. The load must stay unprivileged and merely unrooted.
     *
     * volatile and unlocked for the same reason as stop_requested: one writer,
     * and the only reader that matters is the same task asking about itself.
     */
    volatile bool root_active;

    /* The program when it is a function of the kernel rather than an ELF (kcmd.c); and set by one whose exec
     * is to be started now that it has returned. */
    const struct espix_cmd *cmd;
    bool exec_next;

    /* What its command line redirected: descriptors of its own, + 1, until its table or its streams take them. */
    int  std_kfd[3];
    bool err_to_out;        /* and stderr is stdout's stream */

    /* What its task was made with, and set while a new task takes the process over (task_move()). */
    uint32_t   task_stack;
    BaseType_t task_core;
    bool       task_internal;
    bool       task_moved;

    /* An M-mode app's syscall state once it makes one, as a POSIX app built by espix-cc does (posix.c). */
    void *posix;

    /* A vfork's child while it runs on its parent's task: where the parent resumes, and the parent (posix.c). */
    void *vfork_jb;
    void *vfork_from;

    /* Whose libc the app links: the kernel's, or its own over /lib/libc.so (libc_so.c). */
    uint8_t abi;
    bool    libc_held;
    /* The other libraries it names (DT_NEEDED), a bit each, and their data for this process, in its arena. */
    uint8_t libs_held;
    struct espix_libdata *libdata;
    /* The locks the app's libc made, and its own libc-wide lock among them; freed with the image. */
    struct espix_libc_lock *libc_locks;
    struct espix_libc_lock *libc_mutex;

#if CONFIG_ESPIX_UMODE
    /* A U-mode app's thread and address space (espix_umode.h); NULL for an M-mode app. */
    void *um;
    /* A fork's child until it first runs: what it starts from (umode.c). */
    void *fork;
#endif
} espix_proc_app_t;

/* A process's action for one signal: sigaction()'s handler, SA_* flags and mask, whose bits are espix_sigbit()'s. */
typedef struct {
    void          (*handler)(int);
    uint32_t        flags;
    espix_sigmask_t mask;
} espix_sigact_t;

typedef struct {
    espix_proc_info_t info;

    /*
     * What only an ELF app has: its image, argv, environment and paths. NULL
     * for every other kind of process, so a daemon or a kernel thread costs
     * the table none of it. Allocated in PSRAM at spawn and freed with the
     * slot's other resources, after the process's tasks are gone -- which is
     * what lets espix_proc_paths() read it without a lock.
     */
    espix_proc_app_t *app;

    /*
     * Set when someone has asked this process to stop. Volatile because the
     * app polls it from its own task while another task writes it, and no lock
     * is taken on the read path: a single bool needs none, and an app should
     * not block to ask whether it is still wanted.
     *
     * Still a plain bool rather than "SIGTERM is pending": it is the *decision*
     * to leave, which a default action reaches and a handled signal does not.
     * An app that handles SIGINT and returns keeps running, and this stays
     * false.
     */
    volatile bool stop_requested;
    bool          threads_end;  /* all but the main one are ending: what one waits for in the kernel is given up */
    int           nokill;       /* tasks of it holding what a kill must not strand; a kill waits for 0 */
    int           stop_sig;     /* the signal that asked a kernel process to stop; its status is 128 + it */
    uint8_t       term_sig;     /* the signal that ended it, for wait()'s status; 0 for an exit */
    bool          stop_reported;    /* this stop has been reported to a waitpid(WUNTRACED) */
    uint16_t      umask;

    /*
     * How exit() gets home.
     *
     * An app's exit()/_Exit()/abort() must run the same teardown a return from
     * app_main() does -- streams closed, ELF released, the slot marked EXITED
     * with the right status. Deleting the task right there instead is what used
     * to leak the image and lose the exit status, so proc_task() arms a longjmp
     * target across the call into the app and espix_proc_exit() jumps to it.
     *
     * The jmp_buf lives in proc_task()'s frame, not here: it is valid only
     * while that frame is alive, and a jmp_buf per slot would be paid by every
     * slot to hold a pointer that is NULL except while the app runs. exit_jmp
     * being non-NULL is therefore also the test for "this slot's own task is
     * running the app", which is what keeps exit() called from a thread the app
     * created from longjmp'ing into a stack it does not own.
     */
    jmp_buf  *exit_jmp;
    int       exit_status;


    /*
     * Signal state.
     *
     * Here rather than in espix_proc_info_t deliberately: that struct is what
     * espix_proc_snapshot() bulk-copies, and a caller's array of them would
     * carry the lot for nothing.
     *
     * Set under the table lock. Read without it, a word at a time: a reader
     * asks whether anything is due, and one of the two words says so.
     */
    volatile espix_sigmask_t sig_pending;
    volatile espix_sigmask_t sig_blocked;
    struct espix_sig_note   *sig_notes;     /* what the pending ones came with, in order (abi_signal.c) */

    /*
     * [NSIG] of them, allocated on the first signal()/sigaction() call and
     * freed with the rest of the slot's resources; written under the table lock.
     * NULL means every signal is still at its default, which is the common case
     * and costs one pointer. SIG_DFL is 0, so a zeroed table reads correctly.
     */
    espix_sigact_t *sig_actions;

    /*
     * SIGSTOP asked for, and the semaphore the process parks on once it takes
     * the hint. Created lazily, on the first SIGSTOP a process actually gets.
     *
     * A semaphore rather than vTaskSuspend()/vTaskResume(): a give that lands
     * before the take is remembered, so SIGCONT arriving in the window between
     * the target deciding to park and actually parking cannot be lost. The same
     * race against vTaskResume() has no fix that does not involve polling
     * eTaskGetState(), and parking is not worth a poll.
     */
    volatile bool     sig_stop_req;
    SemaphoreHandle_t sig_cont;

    /*
     * The shell is waiting for this process, so its `>` redirection is usable.
     *
     * Only a foreground process may write to the session's redirect FILE:
     * redirects_release() closes it when the command returns, and a
     * backgrounded process outlives that. run_program() blocks in
     * espix_proc_wait() for a foreground one, which is exactly the guarantee
     * the FILE needs -- see the note in exec.c.
     */
    bool              foreground;

    /*
     * The wake eventfd (R-P6.6): a signal writes it so a process blocked in
     * select() returns. -1 when the process has none -- creation failed, or the
     * caller is not a process. in_select counts its tasks inside
     * espix_proc_select_begin() and _end(), so a signal only bothers to write
     * the fd while someone is waiting on it; without that, a signal delivered
     * to a running process would leave the counter armed and the next select()
     * would wake for nothing.
     */
    int               wake_fd;
    int               in_select;      /* atomic */

    /* Its tasks waiting on a semaphore (espix_proc_wait_begin()), and a count of its wakes. Both under the table lock. */
    struct espix_proc_waiter *waiters;
    uint32_t          wakes;

    /*
     * The interval timer behind alarm() and setitimer(), and so the only source
     * of SIGALRM. One per process, as POSIX allows, created on first use and
     * deleted with the rest of the resources. void * rather than
     * esp_timer_handle_t so this header stays out of esp_timer.h.
     */
    void             *alarm_timer;
    int64_t           alarm_deadline_us;
    int64_t           alarm_interval_us;

    /*
     * The process's stdin, stdout and stderr: the streams behind its descriptors
     * 0-2, one set per process and shared by all of its threads. The kernel's are
     * libc's globals, which stay the console.
     */
    FILE             *std[3];
    /* The streams espix made for it, closed at its end or when it leaves its session. */
    FILE             *own_std[3];

    /* The tty behind std[0] when stdin is its session's (a terminal, or an exec's pipe): fds 0-2's
     * termios, window size and readiness. NULL otherwise. */
    struct espix_tty *std_tty;
    bool              std_tty_ref;  /* held by a reference of its own: it left the session (setsid) */
    bool              detached;     /* left its session: its streams are its terminal's, or /dev/null */
    uint8_t           vfork_lent;   /* its tasks a vfork's child runs on now; under the lock */

    /*
     * The app's arena; see espix_app_region_t above. Empty until the app
     * allocates, and emptied again by espix_proc_regions_release() -- which is
     * reached from espix_proc_release_resources(), so both the clean exit and
     * the force-kill path give the PSRAM back.
     */
    espix_app_region_t *regions;      /* the index; grown on demand */
    uint16_t            nregions;
    uint16_t            region_cap;
    uint32_t            um_pages;     /* a U-mode app's resident pages, its table's to keep; read unlocked */

    /*
     * free() calls that named memory outside every region, counted so the
     * first one can be reported. A pointer from before the arena is legitimate
     * and must free, so this is not an error path, but the first occurrence is
     * worth a line: it is how a leak the arena cannot see announces itself.
     * See abi_alloc.c.
     */
    uint32_t           foreign_frees;

    /*
     * Blocks this process holds in the global heap because no region could be
     * carved for them, with their sizes. Recorded so that espix_proc's release
     * -- which runs on the exit path and the kill path alike -- returns them
     * with the regions: an unrecorded block is the one way an app's memory could
     * outlive the app. See abi_alloc.c, ESPIX_PROC_MAX_ESCAPED.
     */
    void              *escaped[ESPIX_PROC_MAX_ESCAPED];
    size_t             escaped_size[ESPIX_PROC_MAX_ESCAPED];
    uint8_t            nescaped;

    /*
     * True from the moment a process starts its own teardown until its slot is
     * released. A killer that finds this must stand off: the teardown already
     * owns the slot and the task. Set at proc_task()'s done: and espix_proc_reap_self().
     */
    bool               exiting;
    /* Its memory is being given back: for whoever looks at another's `app`, under the table's lock. */
    bool               released;

    /* True from spawn until the program is loaded (espix_proc_loaded()): the loader holds filesystem
     * locks, so a kill marks the process and it leaves once the load is done, never deleted mid-load. */
    bool               loading;

    /* Run time of this process's threads that have already ended, so `ps`
     * charges a process for all of its CPU and not just its live tasks'. */
    uint64_t           cpu_threads_done;

    /* Where its system calls are written down; NULL for most. Its own to set, before it runs a program. */
    struct espix_trace *trace;

    /* A kernel process's body and its argument; see espix_proc_spawn_fn(). */
    espix_proc_fn_t    fn;
    void              *fn_arg;
} espix_proc_slot_t;

/*
 * The delivery point, reporting the signals it caught (and ESPIX_SIG_STOPPING).
 *
 * espix_sigcheck() is this with the answer reduced to a bool. The mask is what
 * an interrupted blocking call needs: POSIX says sleep() returns its unslept
 * remainder and nanosleep() fails with EINTR when a *caught* signal arrives,
 * and a handler that merely sets a flag would otherwise never get the chance to
 * act -- the sleep would resume and the flag go unread until it expired.
 */
espix_sigmask_t espix_sigcheck_mask(void);
/* The same for a caller that holds something: without an MMU a handler or an exit is left for the call's end, where nothing is. */
espix_sigmask_t espix_sigcheck_held(void);
int             espix_proc_select_begin_held(uint64_t *got);

/*
 * A wait on a semaphore of the caller's, which a signal is to end: from begin() on, what wakes the process gives it.
 * begin() is a check for signals (espix_sigcheck_held()); when it returns anything but 0 the call is over and there is no end() to call.
 */
typedef struct espix_proc_waiter {
    struct espix_proc_waiter *next;
    SemaphoreHandle_t         sem;
} espix_proc_waiter_t;
espix_sigmask_t espix_proc_wait_begin(espix_proc_waiter_t *w, SemaphoreHandle_t sem);
void            espix_proc_wait_end(espix_proc_waiter_t *w);

/* A pending signal that would terminate the process now, or 0. */
int espix_proc_termsig(const espix_proc_slot_t *slot);

/* sig's action in slot's process; changed, 0 or -ENOMEM; and the signals whose action is to end it. */
static inline espix_sigact_t espix_sig_act(const espix_proc_slot_t *slot, int sig)
{
    const espix_sigact_t dfl = { SIG_DFL, 0, 0 };
    return (slot->sig_actions != NULL) ? slot->sig_actions[sig] : dfl;
}
int espix_sig_act_set(espix_proc_slot_t *slot, int sig, const espix_sigact_t *act);

/* Real-time signals wait in turn, this many at most in a process; of the others, one of each. */
#define ESPIX_SIG_QUEUE_MAX 128
espix_sigmask_t espix_sig_terminating(const espix_proc_slot_t *slot);

/* SIG_DFL does nothing for sig, or stops the process. */
bool espix_sig_default_ignores(int sig);
bool espix_sig_default_stops(int sig);

/*
 * The program is loaded and about to run: the calling process's root is
 * enforced from here (see root_active above), and a kill may delete its task.
 * Called once by proc_task(), before the entry point. False when a kill or a
 * hangup came during the load: the process ends instead of running.
 */
bool espix_proc_loaded(void);

/* The calling process's std_tty, or NULL. */
struct espix_tty *espix_proc_std_tty(void);

/* An M-mode app's fd 0-2 as its terminal's descriptor, when it has one; any other fd as it is. */
int espix_abi_tty_fd(int fd);

/* Spawn, under the table lock: a foreground job of the session's shell takes the terminal before its first
 * instruction, as the tcsetpgrp() a shell's child makes before exec, so a read it starts at once is not a
 * background one. */
void espix_proc_fg_spawned_locked(espix_session_t *s, const espix_proc_slot_t *parent, espix_pid_t pgid);

/* Table access. The lock covers slot allocation and state transitions; readers
 * that must not block (the fault path) read without it and tolerate a torn
 * view, which is why `pid` is written last on allocation. */
/*
 * The process table, and the guard word that follows it.
 *
 * The guard is not decoration. Something wrote one word past this table once
 * and permanently disabled half the ABI resolver, and the only reason anyone
 * could reason about it at all is that the damaged word happened to be
 * s_table_count, which the map showed sitting immediately after the array.
 *
 * "Immediately after" was a linker accident, and it has since stopped being
 * true on one target: on RISC-V s_table_count lands in .sbss, so it is nowhere
 * near the table, and a watchpoint aimed at it would never fire. Putting the
 * guard *inside a struct* makes the adjacency the language's promise instead of
 * the linker's whim, on every target, and it gives the corruption a name to be
 * checked against rather than a neighbour to be inferred from.
 *
 * The slots are still reached as g_espix_procs[...] because that is what the
 * code says everywhere; only the declaration moved.
 */
#define ESPIX_PROC_GUARD_MAGIC 0x50524f43u   /* "PROC", and not a plausible slot */

typedef struct {
    espix_proc_slot_t slots[ESPIX_PROC_MAX];

    /*
     * The first word past the last slot. A run past the end of the table lands
     * here, which is the point: it is watched by the debug unit (see
     * abi_resolver.c) and checked in software, so the next occurrence is named
     * rather than inferred an hour later from a missing symbol.
     */
    volatile uint32_t guard;
} espix_proc_table_t;

extern espix_proc_table_t g_espix_proc_table;

/*
 * Whether the guard still holds its magic. Logs once when it does not, and is
 * cheap enough to ask on every spawn -- which is what makes it worth having on
 * a board nobody is attached to.
 */
bool espix_proc_table_intact(void);
extern SemaphoreHandle_t  g_espix_proc_lock;
extern EventGroupHandle_t g_espix_proc_events;

/*
 * The one bit set at every process finish. A waiter scans the live table and
 * then the completed log before it sleeps, so a finish that lands in any order
 * relative to that scan cannot be missed: the bit stays set until a waiter
 * clears it, and every waiter re-scans. See espix_proc_wait().
 *
 * It replaces the per-slot bit this used to be. A slot can now be reused the
 * moment its process finishes, so a bit tied to the slot index would be set by
 * one process and consumed by the next occupant's waiter.
 */
#define ESPIX_PROC_EVENT_FINISH ((EventBits_t)1)

/* Claim a free slot. A finished process releases its slot in espix_proc_finish(),
 * so the table now sizes to concurrency and the only reason this returns NULL is
 * that the maximum number of processes really are alive at once. Caller must
 * hold the lock. */
espix_proc_slot_t *espix_proc_alloc_slot(void);

/* Release everything a finished slot owns: ELF image, argv block. Caller must
 * NOT hold the lock. */
void espix_proc_release_resources(espix_proc_slot_t *slot);

/* End any thread this process still has running, and say how many. See abi_pthread.c: a thread
 * outliving its process is the one resource the reaper used to leave behind. Quiet for an exec's. */
int espix_pthread_reap(espix_proc_slot_t *slot, bool quiet);

/* What exit_jmp is taken with for an exec: the process's task loads the new program. */
#define ESPIX_PROC_EXEC_JUMP 2

/* An exec's signals: a handler is the old program's, so its signal goes back to the default; ignored stays ignored. */
void espix_proc_sig_exec(espix_proc_slot_t *slot);

/* If the caller is an app's thread, end it as pthread_exit() would; otherwise
 * return. For exit() reached on a thread. */
void espix_pthread_exit_self(void);

/* Notify every thread of `slot` on ESPIX_NOTIFY_SIG_IDX. Caller must hold the
 * lock, which is what keeps each registered thread alive while it is notified. */
void espix_pthread_wake_locked(espix_proc_slot_t *slot);

/* The CPU time slot's process has had, its threads' included. */
uint64_t espix_proc_cpu_us(espix_proc_slot_t *slot);
uint64_t espix_task_cpu_us(TaskHandle_t task);          /* NULL for the caller's */

/* Slot's thread tid, if it has it, and its task, NULL until it runs. Under the lock. */
bool espix_pthread_find_locked(const espix_proc_slot_t *slot, espix_pid_t tid, TaskHandle_t *task);
/* Every wait of slot's process that a signal ends, ended. Under the lock. */
void espix_proc_wake_locked(espix_proc_slot_t *slot);

/* Copy out `slot`'s threads as tid and task, at most `max`. Caller must hold the
 * lock. */
size_t espix_pthread_list_locked(const espix_proc_slot_t *slot,
                                 espix_pid_t *tids, TaskHandle_t *tasks,
                                 size_t max);

/* Give back every PSRAM region the process's arena holds. Called from
 * espix_proc_release_resources() above; takes the slot rather than using
 * espix_proc_self() because the force-kill path runs on the killer's task.
 * See abi_alloc.c. */
void espix_proc_regions_release(espix_proc_slot_t *slot);

/* A task that faulted inside the allocator gives its lock back. */
void espix_proc_alloc_fault(void);

/* Copy the slot into the completed log, release it, and wake anyone in
 * espix_proc_wait(). Must be the last thing that touches `slot`: it is zeroed
 * under the lock and the next spawn may claim it immediately. */
void espix_proc_finish(espix_proc_slot_t *slot, espix_proc_state_t state,
                       int exit_code);

/*
 * Hand the calling process to the reaper instead of tearing it down here:
 * mark the slot, hand it over, and never return. The reaper runs
 * release_resources() and finish() and then deletes the task, so prvDeleteTCB
 * -- the PSRAM stack free and _reclaim_reent -- happens on a normal task
 * rather than on the idle task's small internal stack. R-P1.6.
 *
 * Falls back to the self-delete this replaced if no reaper has registered,
 * so a board where the reaper did not start still ends its processes.
 */
void espix_proc_reap_self(espix_proc_slot_t *slot, espix_proc_state_t state,
                          int exit_code) __attribute__((noreturn));

/* Forget a force-killed process's streams without closing them, and say
 * whether espix had installed any. Caller must hold the lock and must have
 * suspended the task: see the note in espix_proc_detach_streams(). */
bool espix_proc_detach_streams(espix_proc_slot_t *slot);
void espix_proc_stream_drop(FILE *f);

/* The next pid or tid: ascending, and past the last from the start again, leaving out what is in use. The caller holds
 * the lock. The last fits in a lock's word beside its other bits (ESPIX_FUTEX_WAIT_OWNER). */
#define ESPIX_PID_MAX 0xffffe
espix_pid_t espix_proc_next_pid(void);

/* Futexes (umode_futex.c); and once a thread has ended, after which its id is not found. */
void espix_um_futex_init(void);
void espix_um_futex_owner_gone(void);

/* Whether a thread of that id runs, a process's main one included. */
bool espix_proc_tid_lives(espix_pid_t tid);
bool espix_pthread_lives_locked(espix_pid_t tid);       /* of those that are no main one */
/* The calling thread's id in an app without an address space: kept with its task, as errno is. */
int  espix_app_tid(void);

/* Publish the C++ runtime an app needs to resolve at load time. See
 * abi_cxx.cpp, the one C++ translation unit in espix. */
void espix_proc_abi_cxx_register(void);

/* Publish the peripheral surface an app needs. See abi_drivers.c: naming a
 * symbol there is also what keeps its driver linked into the firmware. */
void espix_proc_abi_drivers_register(void);

#if CONFIG_ESPIX_DISPLAY
/* Publish the screen and the input queue to an app. See abi_gfx.c. */
void espix_proc_abi_gfx_register(void);

/* Orphan the canvas if `pid` died holding it, so a killed app cannot wedge
 * every later repaint. Called from espix_proc_release_resources(), with the
 * rest of the process's resources; see abi_gfx.c. */
void espix_gfx_recover(espix_pid_t pid);
/* An ended process that still owned the screen: it is released, and the process's terminal let go. */
void espix_gfx_gone(espix_pid_t pid);
#else
static inline void espix_proc_abi_gfx_register(void) { }
static inline void espix_gfx_recover(espix_pid_t pid) { (void)pid; }
static inline void espix_gfx_gone(espix_pid_t pid)    { (void)pid; }
#endif

/* A U-mode app's present: w 0 scales s to fill g's screen or window, else that rectangle is
 * copied to the same place in it. False when g holds neither. */
struct espix_surface;
struct espix_gfx;
bool espix_gfx_present_rect_of(struct espix_gfx *g, const struct espix_surface *s, int x, int y, int w, int h);
bool espix_gfx_attach_of(struct espix_gfx *g, struct espix_surface *s, int x, int y, int w, int h);
/* What g draws on: its window's content, or the canvas. */
void espix_gfx_size(struct espix_gfx *g, int *w, int *h);

/* Publish the audio engine's stream API: open, write, close, volume. See
 * abi_audio.c -- the sinks and the registry stay firmware-side. */
void espix_proc_abi_audio_register(void);

/* Publish espix_syscall(), the S3's syscall entry for an app (abi_posix.c). */
void espix_proc_abi_posix_register(void);
/* /dev/log, into the kernel log (abi_posix.c). */
void espix_syslog_init(void);
size_t espix_proc_rtnl(const void *req, size_t len, uint32_t port, bool root, void *out, size_t cap);
int    espix_proc_ifreq(uint32_t req, struct espix_ifreq *r);

/* Publish the POSIX signal surface, and interpose the blocking calls that have
 * to become delivery points. See abi_signal.c: this one installs a symbol
 * resolver rather than only adding a table, because the loader's own libc table
 * is searched first and already answers for sleep() and usleep(). */
/*
 * A name an app sees, and the espix function behind it. Used by the one symbol
 * resolver (abi_resolver.c) to shadow libc where espix has to: an app's sleep()
 * must be one a signal can cut short, and its getenv() must read the process's
 * own environment rather than the machine's.
 */
typedef struct {
    const char *name;
    uintptr_t   addr;
} abi_sym_t;

#define ABI_SYM(posix_name, fn) { (posix_name), (uintptr_t)(void *)(fn) }

/* Publish a table of overrides. Registration order decides a clash, and a
 * clash is reported. */
void espix_abi_resolver_add(const abi_sym_t *syms, size_t count);
void espix_proc_abi_resolver_register(void);

#if CONFIG_ESPIX_PROC_ABI_WATCHPOINT
/* Arm the watchpoints on the resolver's table state, on both cores. Call once,
 * after every espix_abi_resolver_add(). See the note in abi_resolver.c. */
void espix_proc_abi_watch_arm(void);
#endif

void espix_proc_abi_signal_register(void);

/* The live slot for `pid`, or NULL -- live-only since R-P1.5: a finished
 * process has no slot, and its record is in the completed log instead. Caller
 * must hold the lock. */
espix_proc_slot_t *espix_proc_find(espix_pid_t pid);

/* The calling task's slot, or NULL if it is not a process. Takes no lock: the
 * caller is the process itself, so its slot cannot be recycled underneath it. */
espix_proc_slot_t *espix_proc_self(void);

/*
 * The process whose memory the calling task runs on, as Linux's current->mm is: the caller's own,
 * except that a vfork's child without an MMU borrows its parent's until it execs or ends. What lives
 * in an app's memory -- its arena, its libc's locks, its libraries' data -- belongs to this one.
 */
espix_proc_slot_t *espix_proc_mm_self(void);

/* espix_kthread_start(), as espix_proc does it; registered at init. */
extern const espix_kthread_ops_t g_espix_kthread_ops;

/* Start k as a thread of `slot`; before it runs, named(k->arg, its tid), if given. abi_pthread.c, which owns the table. */
esp_err_t espix_proc_thread_start(espix_proc_slot_t *slot,
                                  const espix_kthread_t *k, TaskHandle_t *out,
                                  void (*named)(void *arg, espix_pid_t tid));

/* A thread's scheduling priority, by tid, when it is one of `slot`'s (SCHED_SETSCHEDULER, SCHED_GETPARAM): -EINVAL
 * outside espix_syscall.h's band, -EPERM above the process's own unless root, -ESRCH for no such thread. */
int espix_proc_thread_setprio(const espix_proc_slot_t *slot, espix_pid_t tid, int prio);
int espix_proc_thread_getprio(const espix_proc_slot_t *slot, espix_pid_t tid);

/* Ask every task of `slot` to stop, as a kill's grace does, and wake them to see it. */
void espix_proc_stop_tasks(espix_proc_slot_t *slot);

/* The group a new process `pid` joins: `asked` if set; else a shell's or the
 * kernel's child leads its own job, and anyone else's joins its parent's. */
espix_pid_t espix_proc_group_for(const espix_proc_slot_t *parent,
                                 espix_pid_t asked, espix_pid_t pid);

/* End the calling process with `status`, running the same teardown a return
 * from the app's entry point does: a longjmp to proc_task(), not a
 * vTaskDelete(). Never returns. */
void espix_proc_exit(int status) __attribute__((noreturn));

/* Run an M-mode app's destructors once, if `slot` is the calling task's own process. */
void espix_proc_app_fini(espix_proc_slot_t *slot);

/* An app's ABI version from its espix note (0 without one), and the libc.so build it names (libc_so.c). */
#include "espix_syscall.h"      /* ESPIX_ABI_VERSION */
#define ESPIX_LIBC_ID_LEN 20
int espix_app_abi(const uint8_t *img, size_t len, uint8_t libc_id[ESPIX_LIBC_ID_LEN]);
/* Why an app of that ABI cannot run here, or NULL: ESPIX_ABI_VERSION is the one this kernel's syscalls are. */
const char *espix_abi_refusal(int abi);
void espix_libc_init(void);
/* Give an app with its own libc a libc-wide lock of its own. */
void espix_libc_app_init(espix_proc_slot_t *slot);
/* Take a reference on /lib/libc.so, loading it if needed; NULL, or why not. */
const char *espix_libc_acquire(espix_proc_slot_t *slot, const uint8_t id[ESPIX_LIBC_ID_LEN]);
/* After a process's image went: lets the last holder's going start the linger. */
void espix_libc_release(espix_proc_slot_t *slot);
/* A name for an app with its own libc: libc.so's, else the kernel's. */
uintptr_t espix_libc_resolve(const char *name, uintptr_t (*kernel)(const char *name));

/* Publish the allocator an app gets, under libc's names. See abi_alloc.c: it is a
 * resolver table because the loader's own answers for malloc and is searched
 * first, and it is where the per-process regions (R-P1.2) will attach. */
void espix_proc_abi_alloc_register(void);

/* Publish pthread_create, so a thread an app makes belongs to the app's
 * process and its allocations land in the process's arena. See abi_pthread.c:
 * this is a resolver table because espix does not own the pthread surface and
 * only the resolver runs first. */
void espix_proc_abi_pthread_register(void);

/*
 * The allocator itself, so abi_cxx.cpp's operator new/delete reach the same one
 * the C names do. An app's C++ and C allocations must come from the same place
 * or only half of them are findable when the app ends.
 */
void  *espix_abi_alloc(size_t n);
void  *espix_abi_calloc(size_t n, size_t size);
void  *espix_abi_realloc(void *p, size_t n);
void   espix_abi_free(void *p);

/* ABI calls the U-mode syscalls share (umode_sys.c): the same function behind both. */
int   espix_abi_chdir(const char *path);
char *espix_abi_getcwd(char *buf, size_t size);
int   espix_abi_chmod(const char *path, mode_t mode);
/* chown(2): -1 keeps an id. */
int   espix_abi_chown(const char *path, uint32_t uid, uint32_t gid, bool follow);
int   espix_abi_dup(int fd);
int   espix_abi_kill(pid_t pid, int sig);
int   espix_sig_errno(esp_err_t err);       /* why a signal was not sent */
pid_t espix_abi_getpid(void);
pid_t espix_abi_getppid(void);
pid_t espix_abi_getsid(pid_t pid);
struct timespec;
int   espix_abi_nanosleep(const struct timespec *req, struct timespec *rem);
struct itimerval;
int   espix_abi_setitimer(int which, const struct itimerval *newv, struct itimerval *oldv);
/* select() and poll() that a signal can end (abi_drivers.c), over kernel descriptors. */
struct timeval;
struct pollfd;
int   espix_abi_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *errorfds, struct timeval *timeout);
int   espix_abi_poll(struct pollfd *fds, unsigned int nfds, int timeout);
/* poll() for a system call, which holds what it asks about (espix_sigcheck_held()), and beside something that has no
 * descriptor: `begin` and `end`, if any, are called around each wait, and say whether it is ready, which ends the call. */
typedef struct {
    bool (*begin)(void *arg);
    bool (*end)(void *arg);
    void  *arg;
} espix_poll_also_t;
int   espix_abi_poll_also(struct pollfd *fds, unsigned int nfds, int timeout, const espix_poll_also_t *also);

/* Processes, for both kinds of app: the result, or -errno. */
int  espix_proc_setsid(void);
int  espix_proc_setpgid(pid_t pid, pid_t pgid);
int  espix_proc_getpgid(pid_t pid);
/* The old mask. */
int  espix_proc_umask_set(int mask);
/* Off its session's streams, onto its terminal's own (or /dev/null), which outlive the session. */
void espix_proc_streams_leave(espix_proc_slot_t *slot);
/* A child of parent that starts from um_fork (umode.c): its pid in *pid; 0 or -errno. */
int  espix_proc_fork(espix_proc_slot_t *parent, void *um_fork, espix_pid_t *pid);
/* A vfork's child on the parent's task, its syscall state posix; and, at its exec, a task of its own (posix.c). */
int  espix_proc_vfork_child(espix_proc_slot_t *parent, void *posix, void *jb, espix_proc_slot_t **out);
int  espix_proc_vfork_start(espix_proc_slot_t *slot);
/* n strings in one block: the pointers, a NULL, then the strings; one free(). In PSRAM. */
char **espix_proc_pack_vec(int n, char *const *v);

/* What starting a path loads, and with which arguments: a script's are its interpreter's (binfmt.c). */
typedef struct {
    char   abs[ESPIX_PATH_MAX];         /* the program: an ELF */
    char   name[ESPIX_PROC_NAME_MAX];   /* the process's: a script's own, not its interpreter's */
    char   given[ESPIX_PATH_MAX];       /* the path as it was written */
    char   line[256];                   /* a script's first, as much as Linux reads */
    const struct espix_cmd *cmd;        /* the program is this, in the kernel, and no ELF; or NULL */
    int    argc;
    char **argv;                        /* one block, the caller's to take (set to NULL) */
} espix_prog_t;

/* Checks that it may be run, too. 0 or -errno: ENOENT, EACCES, ENOEXEC, ELOOP. */
int  espix_prog_find(const char *path, int argc, char *const argv[], espix_prog_t **out);
void espix_prog_free(espix_prog_t *g);

/* Runs slot->app->cmd on the process's own task: its status, or with app->exec_next set the exec it asked for (kcmd.c). */
int  espix_kcmd_run(espix_proc_slot_t *slot);

/* An exec's new program: its path, arguments, environment, name and set-id credentials. 0 or -errno. */
int  espix_proc_exec_commit(espix_proc_slot_t *slot, espix_prog_t *g, char *const envp[]);

/* strace (trace.c): what a child of parent's has of its trace, held or NULL; and a process's given back. */
typedef struct espix_trace espix_trace_t;
espix_trace_t *espix_trace_child(const espix_proc_slot_t *parent);
void           espix_trace_drop(espix_proc_slot_t *slot);

/* A fault in an M-mode app ends the app, not the board (app_fault.c); at boot. */
void espix_app_fault_init(void);
/* An M-mode app's handler for a fault's signal, run where the fault left it; false when there is none. */
bool espix_proc_fault_handler(espix_proc_slot_t *slot, int sig, uintptr_t addr);

/* How long ago the tick began that the caller's waits are counted from, so one can end on the first after its time (cpu_acct.c). */
int32_t espix_tick_age_us(void);

/* Pipes (pipe.c): two kernel descriptors, fds[0] read and fds[1] written; O_NONBLOCK in flags. */
esp_err_t espix_unix_init(void);        /* unix.c; the rest is in espix_unix.h */
esp_err_t espix_pipe_init(void);
int       espix_pipe(int fds[2], int flags);
bool      espix_pipe_is(int fd);
/* What poll() reports of an end now: data left, room, and POLLHUP or POLLERR once the other end has gone. */
short     espix_pipe_events(int fd);
/* A second descriptor for the same open. */
int       espix_pipe_dup(int fd);
/* Its path, or pipe:[7]. */
void      espix_pipe_name(int fd, char *out, size_t len);
/* A named pipe's descriptor, where open() said ENXIO; and the wait of open(2) for somebody at its other end. */
int       espix_fifo_open(const char *path, int flags);
int       espix_fifo_wait(int fd);

/*
 * A pipe whose writing end is the kernel's, for records an app polls for and reads: a window's
 * events. `at` is where the kernel keeps it, so one task may close it while another writes.
 * A record goes in whole or, with no room, not at all; none of these waits.
 */
typedef struct espix_pipe espix_pipe_t;
bool espix_kpipe_open(espix_pipe_t **at);
void espix_kpipe_close(espix_pipe_t **at);      /* its reader then finds the end */
/* A kernel descriptor on the reading end, non-blocking; -1 with errno. */
int  espix_kpipe_fd(espix_pipe_t *const *at);
/* *end, unless NULL, is where the stream then ends, for espix_kpipe_read_to(). */
bool espix_kpipe_put(espix_pipe_t *const *at, const void *rec, size_t len, uint32_t *end);
bool espix_kpipe_get(espix_pipe_t *const *at, void *rec, size_t len);
/* Whether the stream has been read as far as end. */
bool espix_kpipe_read_to(espix_pipe_t *const *at, uint32_t end);

/* True once this state means the process is over. */
bool espix_proc_state_is_finished(espix_proc_state_t s);

#ifdef __cplusplus
}
#endif
