/*
 * espix process table.
 *
 * A "process" is a FreeRTOS task plus the bookkeeping that makes it
 * addressable from a shell: a pid, a name, an exit status, and — for apps
 * loaded off the filesystem — the relocated ELF image it is running.
 *
 * There is no memory isolation between processes on chips without an MMU; see
 * Crashes in docs/ARCHITECTURE.md. What this table buys is
 * identity: something for `ps` to list, `kill` to target, and the fault path
 * to name when a task dies.
 */
#pragma once

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

/* picolibc spells it only with the underscore. */
#if !defined(NSIG) && defined(_NSIG)
#define NSIG _NSIG
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"

#include "espix_kernel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_PROC_NAME_MAX 24

/*
 * How many completed processes the process table remembers. See
 * espix_proc_history(): this is the zombie store,
 * sized to what a person reads rather than to concurrency, and separated from
 * the live table so a finished process stops competing for a slot the moment
 * it finishes.
 */
#define ESPIX_PROC_DONE_MAX 8

/*
 * Signal numbers are Linux's, <signal.h>'s in the kernel (espix_kernel/include/signal.h) and in an app.
 * The kernel's sets are uint32_t with bit N for signal N (espix_sigset.h).
 */

typedef enum {
    ESPIX_PROC_FREE = 0,    /* table slot unused */
    ESPIX_PROC_READY,       /* accepted, task not started yet */
    ESPIX_PROC_RUNNING,
    ESPIX_PROC_STOPPED,     /* parked itself on SIGSTOP; alive, not running */
    ESPIX_PROC_EXITED,      /* returned normally */
    ESPIX_PROC_FAULTED,     /* killed by the fault handler */
    ESPIX_PROC_KILLED,      /* killed by request */
} espix_proc_state_t;

/*
 * What a process is, which decides what a signal may do to it. Only an APP is
 * code espix does not own, and only an APP may be deleted from outside: the
 * others are espix's own tasks, which take kernel locks by design, so a stop is
 * a request they act on (espix_proc_stopping()). A KTHREAD is not even asked --
 * it has a pid to be seen by, and that is all.
 */
typedef enum {
    ESPIX_PROC_APP = 0,     /* an ELF program */
    ESPIX_PROC_BUILTIN,     /* a shell command on a task of its own */
    ESPIX_PROC_DAEMON,      /* a kernel service, e.g. a unit */
    ESPIX_PROC_KTHREAD,     /* a driver's worker; not signallable */
    ESPIX_PROC_SESSION,     /* a shell; ended by logging out, not by a signal */
} espix_proc_kind_t;

/*
 * One completed process, as the process table remembers it after the slot has
 * been released. This is not espix_proc_info_t on purpose: the task handle and
 * the session pointer are meaningless once the process is gone -- the session
 * may already have been freed -- so the log keeps only what it can still
 * answer honestly. See espix_proc_history().
 */
typedef struct {
    espix_pid_t        pid;
    espix_pid_t        ppid;
    espix_pid_t        pgid;        /* for waitpid(0) and waitpid(-pgid) */
    char               name[ESPIX_PROC_NAME_MAX];
    espix_proc_state_t state;       /* EXITED, FAULTED or KILLED */
    int                exit_code;
    uint8_t            term_sig;    /* the signal that ended it, or 0 for an exit */
    int64_t            started_us;
    int64_t            ended_us;
    bool               reaped;      /* wait() has already returned this status */
} espix_proc_record_t;

typedef struct {
    espix_pid_t        pid;

    /* The process that spawned this one -- for an app, its shell -- or
     * ESPIX_PID_NONE when espix started it itself. */
    espix_pid_t        ppid;
    espix_pid_t        pgid;      /* process group: a job, which ^C reaches */
    espix_pid_t        sid;       /* session: its shell's pid */
    char               name[ESPIX_PROC_NAME_MAX];
    espix_proc_kind_t  kind;
    TaskHandle_t       task;
    espix_proc_state_t state;
    int                exit_code;
    int64_t            started_us;
    size_t             image_bytes;   /* relocated ELF size, 0 for kernel tasks */
    espix_session_t   *session;       /* stdio/cwd owner, may be NULL */

    /*
     * Who the process runs as, copied from the launching session rather than
     * read through it: the session lives on the caller's stack and a
     * backgrounded process outlives the command that started it, so following
     * the pointer at check time would be a use-after-free on exactly the path
     * that decides whether a file may be opened.
     */
    uint16_t           uid;
    uint16_t           gid;
    uint16_t           groups[ESPIX_NGROUPS_MAX];
    uint8_t            ngroups;
} espix_proc_info_t;

esp_err_t espix_proc_init(void);

/*
 * CPU-time accounting for /proc/stat.  The tick hook is registered once; the
 * getter returns the M-mode time sampled for that core since boot.  Both are
 * cheap: one tick callback and one uint64_t per core.
 */
esp_err_t espix_cpu_acct_init(void);
uint64_t espix_cpu_system_us(int core);

/* A counter bumped whenever a process slot is claimed or returned; /proc uses
 * it to invalidate its snapshot cache, not to identify a process. */
uint32_t espix_proc_generation(void);

/*
 * Linux-shaped process metadata.  cmdline returns the NUL-separated argv
 * block (including its trailing NUL); exe returns the app's absolute path.
 * Both return the number of bytes written, or 0 for a kernel task / no argv.
 */
size_t espix_proc_cmdline(espix_pid_t pid, char *buf, size_t cap);
size_t espix_proc_exe(espix_pid_t pid, char *buf, size_t cap);
/* What a process's descriptor is open on, as Linux's /proc/<pid>/fd has it: a path, pipe:[7] or socket:[7]. The length, or 0. */
size_t espix_proc_fd(espix_pid_t pid, int fd, char *buf, size_t cap);
/* Its first descriptor at or after `from`, or -1. */
int    espix_proc_fd_next(espix_pid_t pid, int from);

/* A kernel process's body. What it returns is the process's exit status. */
typedef int (*espix_proc_fn_t)(void *arg);

typedef struct {
    const char        *name;            /* the process's, and its task's */
    espix_proc_fn_t    fn;
    void              *arg;
    espix_proc_kind_t  kind;            /* BUILTIN, DAEMON or KTHREAD */
    uint32_t           stack;           /* bytes; 0 for 8192 */
    UBaseType_t        priority;
    BaseType_t         core;            /* a core, or tskNO_AFFINITY */
    bool               internal_stack;  /* it maps or writes flash */
    bool               init;            /* pid 1: the supervisor, once */
    TaskHandle_t      *task_out;        /* the task, written before it runs */
    espix_session_t   *session;         /* credentials, and who a hangup ends;
                                           NULL is espix itself, as root */
    espix_pid_t        pgid;            /* a group to join; 0 for a new one */
    bool               foreground;      /* the shell's job: its group in front of the terminal before it runs */
} espix_proc_fn_opts_t;

/*
 * Run `fn` as a process: espix's own code on a task of its own, with a pid, in
 * ps, and stopped the way any process is. Returns once it is admitted.
 *
 * What it does not get is anything an ELF app has -- no image, argv,
 * environment or paths -- nor deletion from outside. A stop is a request the
 * function sees through espix_proc_stopping(); see espix_proc_kind_t.
 */
esp_err_t espix_proc_spawn_fn(const espix_proc_fn_opts_t *opts,
                              espix_pid_t *out_pid);

/* The kind of process `pid` is. False when there is no such live process. */
bool espix_proc_kind_of(espix_pid_t pid, espix_proc_kind_t *out);

/*
 * Make the calling kernel thread the shell of session `s`: a SESSION process, its
 * own group and session, the parent of what it starts. It keeps its pid and its
 * parent. espix_proc_leave() makes it a kernel thread again, which goes on to its
 * next login or its own teardown. See espix_shell_proc_ops_t.
 */
esp_err_t espix_proc_adopt(espix_session_t *s, const char *name,
                           espix_pid_t *out_pid);
void      espix_proc_leave(void);

/* Signal every live process in group `pgid`. ESP_ERR_NOT_FOUND when it has
 * none; otherwise ESP_OK if any of them took it. Signal 0 only asks whether
 * the group exists. */
esp_err_t espix_proc_signal_group(espix_pid_t pgid, int sig);

/* The group and session of `pid`, or ESPIX_PID_NONE. */
espix_pid_t espix_proc_pgid_of(espix_pid_t pid);
espix_pid_t espix_proc_sid_of(espix_pid_t pid);

/*
 * Wait for a foreground job and reap it. A shell polls its terminal meanwhile:
 * ^C sends SIGINT to the job's group, the third press SIGKILL, and ^Z SIGTSTP.
 * A process waiting on its own child leaves that to the shell, whose group it
 * is in. Returns the exit status -- 130 for a command ^C ended, 128 + SIGTSTP
 * for an app that stopped and is now a background job -- or -1 when the wait
 * failed, already reported.
 */
typedef struct {
    const char *who;            /* names the messages; "espix" when NULL */
    int64_t     limit_us;       /* SIGTERM at this, SIGKILL a grace later; 0: none */
    bool        timed_out;      /* out: the limit was reached */
    bool        stopped;        /* out: the job stopped and is in the session's jobs */
} espix_proc_fg_t;

int espix_proc_wait_fg(espix_session_t *s, espix_pid_t pid, espix_proc_fg_t *fg);

/* The session's foreground group, ESPIX_PID_NONE for its shell: tcsetpgrp(), before a stopped job is continued. */
void espix_proc_set_fg(espix_session_t *s, espix_pid_t pgid);

/* Sleep up to `ms`, ending at once when the calling process is signalled. True
 * when it has been asked to stop. For espix's own code; an app has sleep(). */
bool espix_proc_sleep(uint32_t ms);

/*
 * The terminal as a program reads it, for a command built into the kernel that
 * runs as a process -- the same stream an ELF app is handed at spawn. NULL when
 * the session has no terminal, or its transport cannot open one.
 *
 * A command that only needs a line has read_line(); this is for the ones that
 * need keys, and it exists so "compiled in" and "loaded from /bin" are not two
 * different terminals. The caller owns the FILE and fcloses it.
 */
FILE *espix_proc_stdin_open(espix_session_t *s);

/*
 * mkfifo(3), its mode past the umask already; and fopen() for a command, which waits at a named pipe for the other end,
 * as open(2) does, at its first read or write. Any other open by kernel code is ENXIO there, so no server hangs on one.
 */
int   espix_mkfifo(const char *path, mode_t mode);
FILE *espix_fopen(const char *path, const char *mode);

/*
 * strace: the calling process's system calls, as text on its descriptor 2 or in `file`, once it is the program it is about
 * to exec; its children's too with `follow`, and each one's time with `timed`. 0 or -errno: EINVAL with nowhere to write.
 */
int espix_proc_trace(const char *file, bool follow, bool timed);

/* The calling process's root, for the program it is about to exec: inside the one it has. 0 or -errno. */
int espix_proc_set_root(const char *abs_dir);

/*
 * Load the ELF at `abs_path` and run it as a new process. Returns as soon as
 * the process is admitted; use espix_proc_wait() to block for completion.
 *
 * `argv` is copied, so the caller's buffers need not outlive the call.
 *
 * `root` confines the process to that directory, or NULL leaves it able to
 * name the whole filesystem -- see espix_proc_root(). It must be absolute, and
 * if the *calling* process is itself confined it must lie within that root: a
 * root narrows and never widens. The new process starts in `root` rather than
 * inheriting a cwd that lies outside it.
 *
 * The binary itself is read before the process exists, so it may live anywhere;
 * `confine /srv/www /bin/httpd` is the ordinary shape rather than a loophole.
 *
 * `foreground` says the caller will block in espix_proc_wait() for this
 * process. It decides one thing: whether the process's stdout and stderr may
 * be pointed at the session's `>` / `2>` redirection, whose FILE the shell
 * closes as soon as the command returns. A backgrounded process outlives that,
 * so it writes to the terminal instead -- see the stream note in exec.c.
 */
esp_err_t espix_proc_spawn_elf(const char *abs_path, int argc, char **argv,
                               espix_session_t *session, const char *root,
                               bool foreground, espix_pid_t *out_pid);

/*
 * Block until `pid` leaves the running state, and reap its status.
 *
 * This consumes the completed-log entry, as waitpid(2) does: the first call
 * returns the exit code, and a second call for the same pid fails with
 * ESP_ERR_NOT_FOUND -- which is ECHILD. ESP_ERR_TIMEOUT if it is still running
 * when `timeout` expires, and ESP_ERR_NOT_FOUND for a pid that never existed
 * or has already been reaped.
 *
 * Callers that only need to know the process is gone -- kill's own escalation,
 * a session hangup -- must use the internal observe-only path, or they would
 * take the status away from whoever is the process's parent.
 */
esp_err_t espix_proc_wait(espix_pid_t pid, int *out_exit_code, TickType_t timeout);

/*
 * waitpid() for the calling process, apps and kernel processes alike: the
 * child's pid, 0 under WNOHANG with none ready, or -ECHILD, -EINTR. The status
 * is Linux's encoding. A child's end also notifies its parent's task on
 * ESPIX_NOTIFY_SIG_IDX, which is what init sleeps on.
 */
#define ESPIX_WNOWAIT 0x1000000     /* Linux's WNOWAIT: the status stays, for the next to ask */
int espix_proc_waitpid(pid_t pid, int *status, int options);

/*
 * Send `sig` to `pid`. The one entry point; everything else here wraps it.
 *
 * Delivery is not asynchronous. Setting a pending bit is all this does for a
 * catchable signal — the handler runs later, in the target's own task, at a
 * delivery point (see espix_sigcheck). A real Unix kernel interrupts the thread
 * at an arbitrary instruction and manufactures a signal frame on its stack;
 * doing that here would mean rewriting a FreeRTOS task's saved program counter
 * on windowed-register Xtensa, which is not a trade worth making.
 *
 * What it does do is wake a target blocked in sleep(), so the handler runs
 * promptly rather than whenever the sleep happened to end.
 *
 * SIGKILL and SIGSTOP cannot be caught, blocked, or ignored. SIGKILL deletes
 * the task outright, with the consequences described on espix_proc_kill().
 *
 * ESP_ERR_INVALID_ARG for a signal outside 1..NSIG-1, ESP_ERR_NOT_FOUND for an
 * unknown pid, ESP_ERR_INVALID_STATE for one that has already finished.
 */
esp_err_t espix_proc_signal(espix_pid_t pid, int sig);

/* Who sends a signal, and what with: Linux's si_code, si_pid, si_uid, and si_value or si_status. */
typedef struct {
    int32_t  code, pid;
    uint32_t uid;
    int32_t  value;
} espix_sigfrom_t;

/*
 * The same for a process that asks, or a command for its user: only root signals another user's process, but for a SIGCONT
 * within a session (ESP_ERR_NOT_ALLOWED). Signal 0 only asks. ESP_ERR_INVALID_SIZE when no more of sigqueue()'s fit.
 */
esp_err_t espix_proc_signal_as(espix_pid_t pid, int sig, const espix_sigfrom_t *from);
esp_err_t espix_proc_signal_group_as(espix_pid_t pgid, int sig, const espix_sigfrom_t *from);

/* Whether sig would end pid now, rather than run a handler, be ignored, or wait for the process to unblock it. */
bool espix_proc_signal_ends(espix_pid_t pid, int sig);

/* The signals pid has pending, blocks, ignores and catches, bit n - 1 for n, as /proc/<pid>/status shows them. */
bool espix_proc_sigsets(espix_pid_t pid, uint64_t sets[4]);

/*
 * Kill a process: SIGTERM, a grace period, then SIGKILL if it is still there.
 *
 * The forced half is unsafe in the general case on a shared-address-space
 * system — the task may hold a lock or own heap blocks it will now never free —
 * so it reclaims the ELF image but makes no attempt to undo anything else the
 * task did. Asking first is what gives an app the chance to put its hardware
 * back: an LED off, a motor stopped.
 */
esp_err_t espix_proc_kill(espix_pid_t pid);

/* SIGTERM without the escalation: ask, and return immediately. */
esp_err_t espix_proc_request_stop(espix_pid_t pid);

/*
 * Run any pending handlers for the calling process, park it if it has been sent
 * SIGSTOP, and report whether it has been asked to terminate.
 *
 * This is the delivery point. espix calls it from inside the blocking calls it
 * publishes to apps — sleep, usleep, nanosleep, pause — so an ordinary app
 * never calls it directly: it registers a handler with signal(), and that
 * handler runs, returns, and execution carries on where it was.
 *
 * It is exported to apps for the one case that has no delivery point of its
 * own: a long compute loop that blocks on nothing. Calling it once an iteration
 * is what makes such a loop interruptible, and in the common case where nothing
 * is pending it costs a table scan and two volatile loads.
 *
 * Returns false for a task that is not a process, so kernel tasks calling it
 * see "carry on".
 *
 * This replaces espix_app_stopping(), which was the same question before there
 * were signals to answer it with. Apps built against that name must be rebuilt:
 * an unresolved symbol is a load-time failure, not a runtime one.
 */
bool espix_sigcheck(void);

/*
 * espix_sigcheck() for a stdio read callback, which runs inside fgets() with
 * the FILE's lock held: handlers run, but a signal that would terminate is left
 * pending for the next delivery point. True when the read should end: the
 * process was asked to stop, such a signal is waiting, or a handler without
 * SA_RESTART ran.
 */
bool espix_sigcheck_io(void);

/*
 * Has this process been asked to stop? Reads the flag and nothing else.
 *
 * The difference from espix_sigcheck() is what it does NOT do: no handler
 * dispatch, no parking on SIGSTOP. That makes it the only form safe to call
 * from inside a transport write, where running an app's signal handler would
 * re-enter the very send that is in progress, and parking would hold the
 * channel's transmit lock for as long as the process stayed stopped.
 *
 * It exists so a writing process is interruptible at all. Everything else
 * espix can be stopped inside -- sleep, pause, a read -- has a delivery point;
 * the send path had none, so `kill` could not touch an app that was writing and
 * force-deleting it was the only outcome. Deleting a task blocked in lwIP or
 * holding a channel lock is what produced three separate panics; see
 * docs/KNOWN-ISSUES.md.
 *
 * False for a task that is not a process, so the connection task's own writes
 * and the key exchange are unaffected.
 */
bool espix_proc_stopping(void);

/*
 * Hang up on `session`: SIGHUP to everything it owns, then force what is left,
 * as happens when a terminal goes away. The session's stdio dies with it, so
 * anything still holding it must not outlive it. Returns how many were ended.
 */
size_t espix_proc_hangup(const espix_session_t *session);

/* Signal name without the "SIG" ("TERM", "KILL"), or NULL if `sig` is not one
 * espix names. Backs `kill -l` and the name form of `kill -TERM`. */
const char *espix_signal_name(int sig);

/* Inverse: "TERM", "SIGTERM" and "15" all give 15. Returns -1 if unrecognised. */
int espix_signal_from_name(const char *name);

/* Copy up to `n` live entries into `out`. Returns how many were written. */
size_t espix_proc_snapshot(espix_proc_info_t *out, size_t n);

/*
 * The completed log, oldest first, up to ESPIX_PROC_DONE_MAX records. Returns
 * how many were written. This is what `ps` lists under "finished:" once the
 * live table stops retaining finished slots.
 *
 * A reaped record is still reported: the log is a bounded history and not only
 * the zombie store, because seeing what an app exited with is a debugging
 * affordance worth its fixed 8 slots. `reaped` says whether wait() has already
 * consumed it.
 */
size_t espix_proc_history(espix_proc_record_t *out, size_t n);

/* Look up the process owning `task`, or ESPIX_PID_NONE. Safe to call from a
 * restricted context: it only reads the table. */
espix_pid_t espix_proc_pid_of_task(TaskHandle_t task);

/* For a task that is one of an app's threads: its process and its tid. False
 * for any other task. Takes the table lock. */
bool espix_proc_thread_of_task(TaskHandle_t task, espix_pid_t *pid,
                               espix_pid_t *tid);

/* Run time, in the run-time counter's units, of `pid`'s threads that have
 * already ended -- the part of its CPU no live task carries any more. */
uint64_t espix_proc_cpu_threads_done(espix_pid_t pid);

/*
 * Bytes the process has *live* in its own memory arena (R-P1.2), summed over
 * its regions, or 0 if it has none. This is used, not reserved: a region is
 * sized to the request that failed, so reserved is often several times this,
 * and a column that showed reserved would read as a leak. Best-effort -- it
 * reads the table without the process lock -- which is what a listing wants.
 */
size_t espix_proc_heap_used(espix_pid_t pid);

/*
 * The pid that spawned `pid`, or ESPIX_PID_NONE if it was espix itself or the
 * pid is unknown. Takes the table lock, so it is a listing's call and not a
 * delivery point's.
 */
espix_pid_t espix_proc_parent_of(espix_pid_t pid);

/*
 * The credentials of the process running on `task`, or false if that task is
 * not a process -- the console, an SSH connection task, SNTP, the WiFi driver.
 *
 * Takes no lock. It runs on the path of every file operation in the system;
 * the setters below store uid and gid whole and empty the group set first.
 */
bool espix_proc_cred_of_task(TaskHandle_t task, uint16_t *uid, uint16_t *gid,
                             uint16_t *groups, uint8_t *ngroups);

/*
 * The calling process's credentials, by Linux's rules for a process with no
 * saved ids: root may set any, and a uid it gives up is gone; anyone else may
 * only name what they hold. setgroups is root's. 0 or -EPERM, -EINVAL.
 */
int espix_proc_setuid(uint32_t uid);
int espix_proc_setgid(uint32_t gid);
int espix_proc_setgroups(int n, const uint32_t *groups);

/*
 * The calling process's working directory, or "/" for a task that is not a
 * process -- the console, an SSH connection task, SNTP, the WiFi driver.
 *
 * espix's VFS calls this to resolve a relative path, which is what gives a
 * loaded app a working directory at all. ESP-IDF has none to offer: its
 * chdir() is an ENOSYS stub and its getcwd() always answers "/". espix's VFS
 * receives the caller's path verbatim and resolves it here instead, so those
 * stubs never come into it.
 *
 * Never NULL, and never blocks: it is on the path of every file operation in
 * the system.
 */
const char *espix_proc_cwd(void);

/*
 * Root of the calling process: a directory outside of which it cannot resolve
 * a path at all. "" when the process is unconfined, and for any task that is
 * not a process.
 *
 * espix's VFS consults this in resolve(), which every path operation passes
 * through -- so one test covers open, opendir, unlink, rename, mkdir, truncate
 * and stat alike. A path outside is reported ENOENT rather than EACCES: the
 * point is that it is not there, and "denied" would confirm that it is.
 *
 * A filesystem boundary and nothing more. Device VFSes register longer prefixes
 * and are routed by ESP-IDF before espix sees them, which is what keeps a
 * confined process's stdio working; and with no MMU an app shares the address
 * space with the kernel either way. Like setuid, this is a guardrail against
 * mistakes today and a real boundary on a part with an MMU.
 */
const char *espix_proc_root(void);

/*
 * Both of the above in one walk of the process table, for the VFS, which wants
 * both on every path it resolves. Either pointer may be NULL. On return they
 * point at storage owned by the process table, valid for as long as the calling
 * process is -- which, since the caller is that process, is long enough.
 */
void espix_proc_paths(const char **cwd, const char **root);

/*
 * Around a call into a filesystem, and the arenas' lock. A process is never deleted between
 * the two, as Linux never kills a task in uninterruptible sleep: it would keep what it holds.
 */
void espix_proc_nokill_enter(void);
void espix_proc_nokill_leave(void);

/*
 * The calling process's pid, or ESPIX_PID_NONE if the caller is not one. The
 * same lookup espix_proc_paths() does, for callers that want only the identity
 * -- the VFS stamps it on every file it opens, so the reaper can find what a
 * killed process left open.
 */
espix_pid_t espix_proc_self_pid(void);

/* The calling process's file creation mask; 022 outside a process. */
mode_t espix_proc_umask(void);

/* U-mode apps' memory, in pages: what their tables map, and of it what more than one maps (S31). */
void espix_proc_user_mem(uint32_t *pages, uint32_t *shared);

/* Memory for a file's pages that processes map: whole pages, zeroed, and freed with its last count. */
void    *espix_proc_page_new(size_t size);      /* counted once */
bool     espix_proc_page_get(void *page, size_t size);
void     espix_proc_page_put(void *page, size_t size);
unsigned espix_proc_page_refs(void *page, size_t size);
size_t   espix_proc_pages_bytes(void);          /* in all of them, frames aside */

/*
 * A process about to block in select(): arms the wake path and returns the
 * wake fd to fold into the read set, or -1 for a caller with none. The pair
 * exists so a signal can reach a process that is waiting on a socket, which is
 * otherwise unreachable (R-P6.6). Pending signals are delivered by begin(),
 * before the block, and *got (if not NULL) is what espix_sigcheck_mask() said
 * of them. select_end() disarms it.
 */
int  espix_proc_select_begin(uint64_t *got);
void espix_proc_select_end(void);

/*
 * A datagram socket of the kernel's at `path`, whose folders are made. What a program sends to it is given to `sink`
 * at once, on that program's task; `text` ends with a NUL that `len` does not count, and is sink's to change.
 */
struct espix_ucred;
typedef void (*espix_proc_sink_t)(char *text, size_t len, const struct espix_ucred *who);
esp_err_t espix_proc_serve_unix(const char *path, espix_proc_sink_t sink);

/* espix_net's answers to what an app writes to a NETLINK_ROUTE socket, port its own: their length, in out. */
typedef size_t (*espix_proc_rtnl_fn)(const void *req, size_t len, uint32_t port, bool root, void *out, size_t cap);
void espix_proc_set_rtnl(espix_proc_rtnl_fn fn);
/* And one interface's answer to an ESPIX_SIOCGIF request: 0 or a negative errno. */
struct espix_ifreq;
typedef int (*espix_proc_ifreq_fn)(uint32_t req, struct espix_ifreq *r);
void espix_proc_set_ifreq(espix_proc_ifreq_fn fn);

/*
 * The interfaces behind /dev/net/tun, espix_net's. Errors are negative errnos. add() makes one with that name, or with
 * a number for its %d, and sets *tun unless it is set already. A packet is had, filled in, and sent or dropped.
 */
struct espix_unix;
typedef struct {
    int   (*add)(char name[16], struct espix_unix *app, void **tun);
    void  (*remove)(void *tun);
    void  (*name)(void *tun, char name[16]);
    void *(*packet)(size_t len, void **data);
    int   (*send)(void *tun, void *packet);
    void  (*drop)(void *packet);
} espix_proc_tun_t;
void espix_proc_set_tun(const espix_proc_tun_t *ops);
/* A packet of len bytes for the program at `app`, which fill() writes; false if its queue is full. */
bool espix_proc_tun_give(struct espix_unix *app, size_t len, void (*fill)(void *data, void *ctx), void *ctx);

/* The number fstat() and /proc/<pid>/fd have for the socket behind lwIP's descriptor, and its user; 0 when no program's. */
uint32_t espix_proc_sock_no(int kfd, uint16_t *uid);

/* /proc/net/unix. */
size_t espix_proc_unix_text(char *buf, size_t cap);

/* The calling process's working directory: an absolute path without links. ESP_ERR_INVALID_STATE for a kernel task. */
esp_err_t espix_proc_chdir(const char *real);

/*
 * State of one process, or ESPIX_PROC_FREE if there is no such pid.
 *
 * For a caller that wants one process's state and not a whole snapshot —
 * `ps` walks the FreeRTOS task list and needs to know which of those tasks
 * espix considers stopped, and copying the table onto its stack to find out
 * would cost far more than it answers.
 */
espix_proc_state_t espix_proc_state_of(espix_pid_t pid);

/*
 * The process name behind a pid -- the basename it was spawned as -- copied
 * into out. False when no live process has that pid.
 *
 * This is what ps prints for a process, and not the FreeRTOS task name: an
 * app's task is "app:testapp" while its process is "testapp", so the live
 * listing and the finished one would otherwise show one process under two
 * names (R-P7.6). A kernel task has no pid and no process name.
 */
bool espix_proc_name_of(espix_pid_t pid, char *out, size_t len);

const char *espix_proc_state_str(espix_proc_state_t state);

#if CONFIG_ESPIX_PROC_ABI_WATCHPOINT
/*
 * Store to the watched ABI table state, to prove the watchpoint fires. Panics
 * if it is working. Writes back the value already there, so nothing is damaged
 * by asking. `crash abi` is the caller.
 */
void espix_proc_abi_watch_selftest(void);
#endif

#ifdef __cplusplus
}
#endif
