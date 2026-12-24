/*
 * System commands: help, uname, uptime, free, ps, top, dmesg, reboot, echo,
 * clear.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/freertos_debug.h"
#include "freertos/task.h"

#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

/* For flash_mmap_remain(): the condition that decides whether a flash write
 * disables the cache. Private because IDF does not expect an application to
 * care; espix does, because its crypto DMA is what faults when it happens. */
#include "esp_private/flash_mmap.h"

#include "espix_auth.h"
#include "espix_tty.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#include "espix_cmds_priv.h"
#include "espix_fault.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_shell.h"

/* ------------------------------------------------------------------ */

typedef struct {
    espix_session_t *s;
    const char      *want;      /* NULL = list everything */
    bool             found;
    bool             shell;     /* listing: the shell builtins, or the rest */
} help_ctx_t;

/* An app's threads are all "pthread", so one is named for its process, as
 * pstree does; espix's own have names of their own (sshd:rx). */
static const char *thread_label(const char *task_name, const char *proc_name)
{
    return (strcmp(task_name, "pthread") == 0) ? proc_name : task_name;
}

static bool help_visit(void *ctx, const espix_cmd_t *cmd)
{
    help_ctx_t *h = ctx;

    if (h->want != NULL) {
        if (strcmp(cmd->name, h->want) != 0) {
            return true;
        }
        h->found = true;
        espix_printf(h->s, "%s\n  %s\n", cmd->usage ? cmd->usage : cmd->name,
                     cmd->help ? cmd->help : "");
        return false;
    }

    if (cmd->shell == h->shell) {
        espix_printf(h->s, "  %-8s %s\n", cmd->name, cmd->help ? cmd->help : "");
    }
    return true;
}

static int cmd_help(espix_session_t *s, int argc, char **argv)
{
    help_ctx_t ctx = {
        .s    = s,
        .want = (argc > 1) ? argv[1] : NULL,
    };

    if (ctx.want == NULL) {
        espix_printf(s, "shell builtins:\n");
        ctx.shell = true;
        espix_shell_foreach(help_visit, &ctx);
        espix_printf(s, "commands, each a process of its own:\n");
        ctx.shell = false;
    }
    espix_shell_foreach(help_visit, &ctx);

    if (ctx.want != NULL && !ctx.found) {
        espix_eprintf(s, "help: %s: no such command\n", ctx.want);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */

static int cmd_uname(espix_session_t *s, int argc, char **argv)
{
    /*
     * uname(1) takes combined single-letter options (uname -sr), so the dash is
     * only the first character. Only the fields this platform has are accepted;
     * anything else is an error, as it is on the real command, rather than a
     * silently ignored letter.
     */
    char flags[8] = {0};
    size_t n = 0;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || argv[i][1] == '\0') {
            espix_eprintf(s, "uname: unexpected argument: %s\n", argv[i]);
            return 1;
        }
        for (const char *p = argv[i] + 1; *p != '\0'; p++) {
            if (strchr("asnrvm", *p) == NULL) {
                espix_eprintf(s, "uname: invalid option -- '%c'\n", *p);
                return 1;
            }
            if (n + 1 < sizeof(flags)) {
                flags[n++] = *p;
            }
        }
    }

    char buf[160];
    espix_uname(buf, sizeof(buf), flags);
    espix_printf(s, "%s\n", buf);
    return 0;
}

static int cmd_uptime(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    char buf[48];
    espix_uptime_str(buf, sizeof(buf));

    /*
     * The watchdog count rides along here, and only when it is non-zero, so a
     * healthy device reads exactly as it always has.
     *
     * Here rather than in a command of its own because this is the line anything
     * watching the machine already reads -- the test runner's monitor polls
     * `uptime` every ten seconds for the reset reason, so it gets this for free,
     * with no extra command and no extra login. A separate command would be one
     * nobody runs at the moment it would have mattered.
     *
     * "warning" is the right word: CONFIG_ESP_TASK_WDT_PANIC is off, so nothing
     * reset. Something held a core long enough to starve its IDLE task, which
     * defers freeing deleted tasks. See espix_fault_wdt_count().
     */
    const uint32_t wdt = espix_fault_wdt_count();

    if (wdt == 0) {
        espix_printf(s, "%s, last reset: %s\n", buf,
                     espix_fault_reset_reason_str());
    } else {
        /*
         * Named, not just counted. "1 watchdog warning" is unactionable: an app
         * burning CPU it was given and espix starving its own machine look
         * identical, and only one of them is a bug.
         *
         * Both cores are shown when they differ, because the ISR cannot tell
         * which one starved -- see espix_fault_wdt_task().
         */
        const char *c0 = espix_fault_wdt_task(0);
        const char *c1 = (CONFIG_FREERTOS_NUMBER_OF_CORES > 1)
                             ? espix_fault_wdt_task(1) : NULL;

        espix_printf(s, "%s, last reset: %s, %u watchdog warning%s", buf,
                     espix_fault_reset_reason_str(), (unsigned)wdt,
                     (wdt == 1) ? "" : "s");

        if (c0 != NULL && c1 != NULL && strcmp(c0, c1) != 0) {
            espix_printf(s, " (%s, %s)\n", c0, c1);
        } else if (c0 != NULL) {
            espix_printf(s, " (%s)\n", c0);
        } else if (c1 != NULL) {
            espix_printf(s, " (%s)\n", c1);
        } else {
            espix_printf(s, "\n");
        }
    }
    return 0;
}

static int cmd_echo(espix_session_t *s, int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        espix_printf(s, "%s%s", argv[i], (i + 1 < argc) ? " " : "");
    }
    espix_puts(s, "\n");
    return 0;
}

static int cmd_clear(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    espix_puts(s, "\033[H\033[2J");
    return 0;
}

/*
 * Both of these go through the kernel's shutdown sequence, and neither returns:
 * the sequence runs and the caller is parked until the reset takes it. The
 * privilege check is here rather than in the kernel because a session is what
 * has a uid, and the kernel below has no notion of a caller.
 */
static int cmd_reboot(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "reboot: only root may restart the system\n");
        return 1;
    }

    espix_puts(s, "rebooting now\n");
    espix_klog(ESPIX_KLOG_WARN, "sys", "reboot requested by %s",
               (s != NULL && s->name != NULL) ? s->name : "?");
    espix_shutdown_reboot();

    /* The sequence runs on its own task; this one waits for the reset. */
    vTaskDelay(portMAX_DELAY);
    return 0;   /* not reached */
}

/*
 * Power off, and come back on a timer.
 *
 * The delay is not decoration. The chip cannot cut its own power, so this is
 * deep sleep, and the timer is what keeps a device nobody remembers to unplug
 * from being a device that is gone. Ten minutes by default; zero is the test
 * value, and wakes after a second.
 */
static int cmd_poweroff(espix_session_t *s, int argc, char **argv)
{
    unsigned minutes = ESPIX_POWEROFF_MINUTES;

    if (argc > 2) {
        espix_eprintf(s, "usage: poweroff [minutes]\n");
        return 1;
    }

    if (argc == 2) {
        char      *end = NULL;
        const long v   = strtol(argv[1], &end, 10);

        if (end == argv[1] || *end != '\0' || v < 0 || v > 600) {
            espix_eprintf(s, "poweroff: bad minutes '%s'\n", argv[1]);
            return 1;
        }
        minutes = (unsigned)v;
    }

    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "poweroff: only root may power off the system\n");
        return 1;
    }

    if (minutes == 0) {
        espix_puts(s, "powering off; back in a second (the sleep path is "
                      "being tested)\n");
    } else {
        espix_printf(s, "powering off; back in %u minute%s unless the power "
                        "goes first\n", minutes, (minutes == 1) ? "" : "s");
    }

    espix_klog(ESPIX_KLOG_WARN, "sys", "poweroff (%u min) requested by %s",
               minutes, (s != NULL && s->name != NULL) ? s->name : "?");
    espix_shutdown_poweroff(minutes);

    /* The sequence runs on its own task; this one waits for the sleep. */
    vTaskDelay(portMAX_DELAY);
    return 0;   /* not reached */
}

/* ------------------------------------------------------------------ */

/*
 * The `total` column is the heap's actual size, not `used + free`, and the
 * difference is not pedantry -- it caused a real misreading.
 *
 * `used + free` looks like a capacity and behaves like a counter. ESP-IDF
 * subtracts the per-block allocator header from the allocated figure and counts
 * it in neither column (multi_heap.c, multi_heap_get_info_impl):
 *
 *     overhead = allocated_blocks * tlsf_alloc_overhead();   // sizeof(size_t)
 *     total_allocated_bytes = (pool_size - tlsf_size) - free_bytes - overhead;
 *
 * so `used + free` falls by four bytes for every live allocation. Watching it
 * drift 301K -> 300K -> 299K -> 297K across four identical runs reads as a slow
 * leak of the heap itself, when it is the block count rising and nothing being
 * lost at all. heap_caps_get_total_size() is the fixed number for a given
 * image, which is what a column headed "total" should say.
 *
 * The overhead is then worth printing rather than hiding, since it is the whole
 * explanation for why the three columns no longer add up.
 */
static void print_heap_line(espix_session_t *s, const char *label, uint32_t caps)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, caps);

    const size_t capacity = heap_caps_get_total_size(caps);
    if (capacity == 0) {
        return;     /* capability not present on this chip/build */
    }

    espix_printf(s, "%-9s %9u %9u %9u %11u %8u\n",
                 label,
                 (unsigned)(capacity / 1024),
                 (unsigned)(info.total_allocated_bytes / 1024),
                 (unsigned)(info.total_free_bytes / 1024),
                 (unsigned)(info.largest_free_block / 1024),
                 (unsigned)info.allocated_blocks);
}

static int cmd_free(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    espix_printf(s, "%-9s %9s %9s %9s %11s %8s\n",
                 "", "total(K)", "used(K)", "free(K)", "largest(K)", "blocks");
    print_heap_line(s, "internal", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    print_heap_line(s, "psram",    MALLOC_CAP_SPIRAM);
    espix_printf(s, "min free internal since boot: %u K\n",
                 (unsigned)(heap_caps_get_minimum_free_size(
                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));

    /*
     * Whether a flash write still has to switch the cache off, which is not a
     * memory statistic so much as the invariant the rest of the system rests
     * on, and there is nowhere else to see it.
     *
     * CONFIG_SPIRAM_XIP_FROM_PSRAM is supposed to make the answer "no" -- that
     * is the entire reason espix executes from PSRAM rather than flash. With
     * the cache left on, crypto DMA calling esp_cache_msync() cannot fault
     * against a concurrent erase. But IDF's actual condition
     * (spi_flash_os_func_app.c, spi1_start) is narrower than the summary:
     *
     *     a write or erase keeps the cache only while no mmap region is live
     *
     * and s_mmap_remain_count is a global that is only ever decremented by a
     * matching munmap. A single mapping taken without BLOCKS_WRITE is counted
     * for the rest of the boot and quietly puts every later write back on the
     * cache-disable path -- the exact path that panics with a CacheError in
     * Cache_WriteBack_Addr when SSH crypto is running at the same time.
     *
     * Nothing else about the system looks different when that happens, which
     * is why it is printed rather than assumed. See docs/ARCHITECTURE.md, Platform
     * rules, and tests/suites/65-flashstall.sh, which asserts it.
     */
    const bool mapped = flash_mmap_remain();

    espix_printf(s, "flash mmap: %s; a write %s\n",
                 mapped ? "regions live" : "none live",
                 mapped ? "must disable the cache" : "leaves the cache on");

    /*
     * Whether this image checks the heap as it goes, for the same reason the
     * line above is here: it changes what a clean run is worth, and there is
     * nowhere else to ask.
     *
     * Poisoning is a debugging build setting, switched on to hunt a corruption
     * and switched off again afterwards, and both halves of that are easy to
     * lose track of. A run that finds nothing means something quite different
     * depending on which way this reads, and the way to get that wrong is to
     * assume rather than look -- this project has already spent a day on a
     * board that was not running the tree in front of it, which is why
     * `uname -a` carries a build id and tests/run.sh refuses to start on a
     * mismatch. Same class of mistake, one line to close.
     */
#if CONFIG_HEAP_POISONING_COMPREHENSIVE
    espix_printf(s, "heap poisoning: comprehensive (canaries and fill checked "
                    "on every alloc and free)\n");
#elif CONFIG_HEAP_POISONING_LIGHT
    espix_printf(s, "heap poisoning: light (canaries checked on free)\n");
#else
    espix_printf(s, "heap poisoning: off\n");
#endif
    return 0;
}

/* ------------------------------------------------------------------ */

#if configUSE_TRACE_FACILITY

static char task_state_char(eTaskState state)
{
    switch (state) {
    case eRunning:   return 'R';
    case eReady:     return 'r';
    case eBlocked:   return 'B';
    case eSuspended: return 'S';
    case eDeleted:   return 'D';
    default:         return '?';
    }
}

/*
 * `ps -d [seconds]` -- who actually used the CPU during a window, in
 * microseconds.
 *
 * The CPU% columns in `ps` and `top` are shares, and a share rounds to zero for
 * exactly the thing you most want to find: a task that wakes briefly and often.
 * A station on WiFi power save wakes for a beacon roughly every 102ms and does
 * a few hundred microseconds of work -- a fraction of a percent of one core,
 * printed as 0, and invisible in every view espix had.
 *
 * So this reports the raw number and the window it was measured over, and
 * leaves the division to the reader. Anything periodic shows a small non-zero
 * figure that grows with the window; anything genuinely asleep stays at 0
 * however long you watch, which is the distinction that was missing.
 *
 * Matched on handle *and* task number, the way top's frame-to-frame delta is,
 * because a handle is an address and addresses get reused -- a task that died
 * and another created in its place would otherwise be differenced against each
 * other.
 */
typedef struct {
    TaskHandle_t                handle;
    UBaseType_t                 number;
    configRUN_TIME_COUNTER_TYPE runtime;
} ps_sample_t;

static int ps_delta(espix_session_t *s, unsigned secs)
{
    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 8;

    TaskStatus_t *a    = calloc(capacity, sizeof(TaskStatus_t));
    TaskStatus_t *b    = calloc(capacity, sizeof(TaskStatus_t));
    ps_sample_t  *seen = calloc(capacity, sizeof(ps_sample_t));

    if (a == NULL || b == NULL || seen == NULL) {
        free(a); free(b); free(seen);
        espix_eprintf(s, "ps: out of memory\n");
        return 1;
    }

    const int64_t     t0 = esp_timer_get_time();
    const UBaseType_t na = uxTaskGetSystemState(a, capacity, NULL);

    for (UBaseType_t i = 0; i < na; i++) {
        seen[i].handle  = a[i].xHandle;
        seen[i].number  = a[i].xTaskNumber;
        seen[i].runtime = a[i].ulRunTimeCounter;
    }

    vTaskDelay(pdMS_TO_TICKS(secs * 1000));

    const UBaseType_t nb = uxTaskGetSystemState(b, capacity, NULL);
    const int64_t     dt = esp_timer_get_time() - t0;

    espix_printf(s, "over %lld ms:\n\n", (long long)(dt / 1000));
    espix_printf(s, "%5s %-16s %4s %10s\n", "PID", "NAME", "CORE", "CPU(us)");

    for (UBaseType_t i = 0; i < nb; i++) {
        configRUN_TIME_COUNTER_TYPE before = 0;
        bool                        known  = false;

        for (UBaseType_t k = 0; k < na; k++) {
            if (seen[k].handle == b[i].xHandle &&
                seen[k].number == b[i].xTaskNumber) {
                before = seen[k].runtime;
                known  = true;
                break;
            }
        }

        const uint64_t used = (uint64_t)(b[i].ulRunTimeCounter - before);

        const espix_pid_t pid = espix_proc_pid_of_task(b[i].xHandle);
        char pid_str[12];
        if (pid != ESPIX_PID_NONE) {
            snprintf(pid_str, sizeof(pid_str), "%d", (int)pid);
        } else {
            snprintf(pid_str, sizeof(pid_str), "-");
        }

        char core_str[12];
#if configTASKLIST_INCLUDE_COREID
        if (b[i].xCoreID == tskNO_AFFINITY) {
            snprintf(core_str, sizeof(core_str), "any");
        } else {
            snprintf(core_str, sizeof(core_str), "%d", (int)b[i].xCoreID);
        }
#else
        snprintf(core_str, sizeof(core_str), "-");
#endif

        espix_printf(s, "%5s %-16s %4s %10llu%s\n",
                     pid_str, b[i].pcTaskName, core_str, (unsigned long long)used,
                     known ? "" : "  (appeared during the window)");
    }

    free(a); free(b); free(seen);
    return 0;
}

static int cmd_ps(espix_session_t *s, int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "-d") == 0) {
        unsigned secs = 2;
        if (argc > 2) {
            char *end = NULL;
            const unsigned long v = strtoul(argv[2], &end, 10);
            if (end == argv[2] || *end != '\0' || v < 1 || v > 30) {
                espix_eprintf(s, "ps: -d wants a window of 1..30 seconds\n");
                return 1;
            }
            secs = (unsigned)v;
        }
        return ps_delta(s, secs);
    }

    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 4;

    TaskStatus_t *tasks = calloc(capacity, sizeof(TaskStatus_t));
    if (tasks == NULL) {
        espix_eprintf(s, "ps: out of memory\n");
        return 1;
    }

    /* The denominator is esp_timer's microsecond clock, the one the run-time
     * counters count in. */
    const uint64_t    total_runtime = (uint64_t)esp_timer_get_time();
    const UBaseType_t count = uxTaskGetSystemState(tasks, capacity, NULL);

    /*
     * CPU% is last, as in top. It used to sit between STACK and HEAP, which put
     * it out of reach of the one reader that wants it by position --
     * tests/suites/25-cpu.sh's max_cpu() takes $NF and needs it to end in '%',
     * so on `ps` it silently matched nothing. Last is also where top puts it,
     * so the two listings now agree.
     */
    espix_printf(s, "%5s %-16s %2s %4s %4s %6s %9s %5s %5s\n",
                 "PID", "NAME", "ST", "PRI", "CORE", "STACK", "HEAP", "PPID", "CPU%");

    for (UBaseType_t i = 0; i < count; i++) {
        /*
         * The idle tasks are left out, as `top` leaves them out and for the same
         * reason: there is one per core, it soaks up whatever nothing else wants,
         * so it is always present and always near 100%. In a list meant to be
         * read, that is a row saying nothing -- and top's own comment says the
         * rest: sorted by CPU they would occupy the top rows forever.
         *
         * They are not hidden from the system, only from this listing. top's
         * busy figure is their complement, and `uptime` reports what the
         * watchdog makes of them.
         */
        if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) {
            continue;
        }

        const espix_pid_t pid = espix_proc_pid_of_task(tasks[i].xHandle);

        /*
         * An app's thread is listed as pstree lists one: its tid in the PID
         * column, its process's name in braces, and its process as the parent.
         */
        espix_pid_t th_pid = ESPIX_PID_NONE, th_tid = ESPIX_PID_NONE;
        const bool  thread = pid == ESPIX_PID_NONE &&
                             espix_proc_thread_of_task(tasks[i].xHandle,
                                                       &th_pid, &th_tid);

        /*
         * The process name, not the FreeRTOS task's. A spawned app's task is
         * "app:testapp" while its process is "testapp", so the live table showed
         * one process under two names, and the finished section printed the
         * process name -- nothing could match an app by name across the two
         * (R-P7.6). A kernel task has no pid and keeps its task name.
         */
        char        name[ESPIX_PROC_NAME_MAX];
        const char *shown = tasks[i].pcTaskName;
        char        thread_name[ESPIX_PROC_NAME_MAX + 2];
        if (pid != ESPIX_PID_NONE &&
            espix_proc_name_of(pid, name, sizeof(name))) {
            shown = name;
        } else if (thread && espix_proc_name_of(th_pid, name, sizeof(name))) {
            snprintf(thread_name, sizeof(thread_name), "{%s}",
                     thread_label(tasks[i].pcTaskName, name));
            shown = thread_name;
        }

        char pid_str[12];
        if (pid != ESPIX_PID_NONE) {
            snprintf(pid_str, sizeof(pid_str), "%d", (int)pid);
        } else if (thread) {
            snprintf(pid_str, sizeof(pid_str), "%d", (int)th_tid);
        } else {
            snprintf(pid_str, sizeof(pid_str), "-");
        }

        char core_str[12];
#if configTASKLIST_INCLUDE_COREID
        if (tasks[i].xCoreID == tskNO_AFFINITY) {
            snprintf(core_str, sizeof(core_str), "any");
        } else {
            snprintf(core_str, sizeof(core_str), "%d", (int)tasks[i].xCoreID);
        }
#else
        snprintf(core_str, sizeof(core_str), "-");
#endif

        /*
         * Cumulative share of run time since boot, not an instantaneous
         * reading — a real `top` needs two samples, and `top` is where they
         * are. A process row also carries its threads that have ended; its
         * live threads have rows of their own.
         */
        uint64_t used = (uint64_t)tasks[i].ulRunTimeCounter;
        if (pid != ESPIX_PID_NONE) {
            used += espix_proc_cpu_threads_done(pid);
        }
        unsigned pct = 0;
        if (total_runtime > 0) {
            const uint64_t share = used * 100 / total_runtime;
            pct = (share > 100) ? 100 : (unsigned)share;
        }

        /*
         * A process parked on SIGSTOP is blocked on a semaphore as far as
         * FreeRTOS is concerned, which would read as a plain 'B' and be
         * indistinguishable from one waiting on a queue. 'T' is what ps(1)
         * shows for a stopped process, and it is the one state here that espix
         * knows about and FreeRTOS does not.
         */
        char st = task_state_char(tasks[i].eCurrentState);
        if (pid != ESPIX_PID_NONE &&
            espix_proc_state_of(pid) == ESPIX_PROC_STOPPED) {
            st = 'T';
        }

        /*
         * The app's own memory, and live rather than reserved: a region is
         * sized to the request that failed, so reserved is commonly several
         * times used and would read as a leak. '-' for a task that is not a
         * process, or one that has not allocated; see docs/APP-MEMORY.md.
         */
        char heap_str[12];
        const size_t heap_used = (pid != ESPIX_PID_NONE)
                                     ? espix_proc_heap_used(pid)
                                     : 0;
        if (heap_used > 0) {
            snprintf(heap_str, sizeof(heap_str), "%u", (unsigned)heap_used);
        } else {
            snprintf(heap_str, sizeof(heap_str), "-");
        }

        /*
         * Who started it. '-' for a task that is not a process, and also for a
         * process espix started itself: the shell is a session task rather than
         * a process, so today every app shows '-' here. The column is worth its
         * width anyway -- it is the parent a child's exit is reported to, and a
         * listing ought to be able to say who that is before it matters.
         *
         * Appended rather than placed beside PID, unlike ps(1): the PID-then-
         * NAME adjacency and the column indices other suites parse are part of
         * this listing's de facto interface, and a trailing column breaks
         * neither. Inserting it broke two suites the first time.
         */
        char ppid_str[12];
        const espix_pid_t ppid = (pid != ESPIX_PID_NONE)
                                     ? espix_proc_parent_of(pid)
                                     : thread ? th_pid : ESPIX_PID_NONE;
        if (ppid != ESPIX_PID_NONE) {
            snprintf(ppid_str, sizeof(ppid_str), "%d", (int)ppid);
        } else {
            snprintf(ppid_str, sizeof(ppid_str), "-");
        }

        espix_printf(s, "%5s %-16s %2c %4u %4s %6u %9s %5s %4u%%\n",
                     pid_str,
                     shown,
                     st,
                     (unsigned)tasks[i].uxCurrentPriority,
                     core_str,
                     (unsigned)tasks[i].usStackHighWaterMark,
                     heap_str,
                     ppid_str,
                     pct);
    }

    free(tasks);

    /*
     * The completed log, which since R-P1.5 is the only record of a finished
     * process: the slot is handed back the moment it finishes, so this is what
     * keeps `ps` able to show what ran. A log as well as the zombie store --
     * a reaped entry stays listed until the ring wraps, because seeing an exit
     * status after the fact is the whole reason this section exists. There is
     * no STOPPED entry here to filter: the log only ever holds finished ones.
     */
    espix_proc_record_t done[ESPIX_PROC_DONE_MAX];
    const size_t n = espix_proc_history(done, ESPIX_PROC_DONE_MAX);

    if (n > 0) {
        espix_printf(s, "\nfinished:\n%5s %-16s %-6s %s\n",
                     "PID", "NAME", "STATE", "EXIT");
        for (size_t i = 0; i < n; i++) {
            espix_printf(s, "%5d %-16s %-6s %d\n",
                         (int)done[i].pid, done[i].name,
                         espix_proc_state_str(done[i].state),
                         done[i].exit_code);
        }
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* top                                                                 */
/* ------------------------------------------------------------------ */

/*
 * `ps` reports each task's share of run time *since boot*, which stops meaning
 * anything within a minute of uptime: a task that pegged a core during WiFi
 * association still reads high an hour later. An instantaneous reading needs
 * two samples, and this is them.
 */

#define TOP_INTERVAL_MS 1000
#define TOP_SLICE_MS      50    /* how often q is checked between frames */
#define TOP_ROWS_MAX      24    /* tasks listed; a terminal has only so many */

typedef struct {
    TaskHandle_t                 handle;
    /*
     * The handle alone is not an identity. It is the address of the task's
     * control block, and FreeRTOS frees that block on vTaskDelete -- so the
     * next task created is very often handed the same address, being an
     * exact-size best fit for the block just released.
     *
     * xTaskNumber is what FreeRTOS calls "a number unique to the task",
     * assigned at creation and never reused, so the pair tells a recycled
     * address apart from a task that really is the one sampled last time.
     */
    UBaseType_t                  number;
    configRUN_TIME_COUNTER_TYPE  runtime;
} top_prev_t;

typedef struct {
    const TaskStatus_t *task;
    unsigned            pct;
    bool                known;  /* false for a task first seen this frame */
    bool                idle;   /* an idle task: counted, but not listed */
} top_row_t;

/* Descending by CPU. Sorting is the one thing top does that ps does not, and
 * it is what makes the display worth watching rather than re-reading. */
static int top_row_cmp(const void *a, const void *b)
{
    const top_row_t *x = a;
    const top_row_t *y = b;

    if (x->pct != y->pct) {
        return (int)y->pct - (int)x->pct;
    }
    return strcmp(x->task->pcTaskName, y->task->pcTaskName);
}

/*
 * The idle tasks are not listed, and are used only to work out how busy the
 * machine is.
 *
 * There is one per core and each soaks up whatever nothing else wants, so they
 * sit at 99% and 98% forever and, sorted by CPU, permanently occupy the top two
 * rows -- burying the work you opened top to look at. Linux does not show an
 * idle process either.
 *
 * Leaving them out also removes an oddity: with them listed the column sums to
 * ~200% on a dual-core part, because FreeRTOS derives total run time from a
 * single timer (wall time) while each core contributes its own occupancy
 * against it. Every remaining task runs on one core at a time, so every
 * percentage shown is out of 100 and needs no explaining.
 */
#define TOP_CORES_MAX 4

static void top_header(espix_session_t *s, UBaseType_t count, unsigned running,
                       const unsigned *idle_per_core, unsigned idle_pct,
                       bool have_prev)
{
    char uptime[64];
    espix_uptime_str(uptime, sizeof(uptime));

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    const unsigned cores    = chip.cores > 0 ? chip.cores : 1;
    const unsigned capacity = 100u * cores;
    const unsigned busy     = idle_pct >= capacity ? 0 : capacity - idle_pct;

    multi_heap_info_t internal;
    multi_heap_info_t psram;
    heap_caps_get_info(&internal, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_caps_get_info(&psram, MALLOC_CAP_SPIRAM);

    /* The heaps' real sizes, for the reason print_heap_line() gives: used+free
     * is not a capacity, it shrinks as the live block count rises, and `top`
     * disagreeing with `free` about how much internal RAM the chip has is the
     * kind of small contradiction that costs an hour to chase. */
    const size_t int_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL |
                                                      MALLOC_CAP_8BIT);
    const size_t psr_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    espix_printf(s, "top - %s\n", uptime);
    char mem[96];
    snprintf(mem, sizeof(mem), "Mem:  internal %uK/%uK",
             (unsigned)(internal.total_allocated_bytes / 1024),
             (unsigned)(int_total / 1024));
    append_pct(mem, sizeof(mem), s->ansi,
               pct_of(internal.total_allocated_bytes, int_total));
    espix_printf(s, "%s", mem);

    if (psr_total > 0) {
        char psr[96];
        snprintf(psr, sizeof(psr), "    psram %uK/%uK",
                 (unsigned)(psram.total_allocated_bytes / 1024),
                 (unsigned)(psr_total / 1024));
        append_pct(psr, sizeof(psr), s->ansi,
                   pct_of(psram.total_allocated_bytes, psr_total));
        espix_printf(s, "%s", psr);
    }
    /*
     * The first frame has nothing to subtract from, so every task reads 0% --
     * including the idle tasks, which made "busy" come out as a confident
     * 100%. It shows the same "-" the per-task column already uses for a task
     * seen only once. Invisible until `top -n 1` made the first frame the
     * whole output.
     */
    if (!have_prev) {
        espix_printf(s, "\nCpu:  -%% busy across %u core%s",
                     cores, cores == 1 ? "" : "s");
        espix_printf(s, "\n");
        espix_printf(s, "Tasks: %u total, %u running\n\n",
                     (unsigned)count, running);
        return;
    }

    const unsigned busy_pct = busy / cores;
    const char *const cpu_color =
        !s->ansi ? "" : (busy_pct >= 90) ? ANSI_BAD
                    : (busy_pct >= 75) ? ANSI_WARN : ANSI_OK;

    espix_printf(s, "\nCpu:  %s%u%%%s busy across %u core%s",
                 cpu_color, busy_pct, s->ansi ? ANSI_RESET : "",
                 cores, cores == 1 ? "" : "s");

    /*
     * Per core, which costs nothing to work out: each idle task is pinned to
     * one core, so that core's occupancy is simply whatever its idle task did
     * not take. Only shown when there is more than one, since on a single-core
     * part it would just repeat the figure above.
     */
    if (cores > 1) {
        for (unsigned c = 0; c < cores && c < TOP_CORES_MAX; c++) {
            const unsigned idle = idle_per_core[c] > 100 ? 100 : idle_per_core[c];
            const unsigned core_pct = 100u - idle;

            /*
             * The same thresholds as the total beside it. Colouring one and not
             * the other is worse than colouring neither: an uncoloured figure
             * reads as "no colour means nothing to see".
             */
            const char *const core_color =
                !s->ansi ? "" : (core_pct >= 90) ? ANSI_BAD
                            : (core_pct >= 75) ? ANSI_WARN : ANSI_OK;

            espix_printf(s, "   core%u %s%u%%%s", c, core_color, core_pct,
                         s->ansi ? ANSI_RESET : "");
        }
    }
    espix_printf(s, "\n");
    espix_printf(s, "Tasks: %u total, %u running\n\n",
                 (unsigned)count, running);
}

static int top_frames(espix_session_t *s, int argc, char **argv)
{
    /*
     * `-n <count>` stops after that many frames; without it top runs until
     * Ctrl-C, as before.
     *
     * `-n` means *iterations*, following procps on Linux, and `-b` is accepted
     * and ignored for the same reason -- espix takes its conventions from
     * Linux and Raspberry Pi OS. Worth stating because macOS spells it
     * differently: there `-n` is the number of *processes* to show, so
     * `top -n 3` on a Mac lists three processes and keeps running. Anyone
     * carrying that habit over will be surprised either way; matching the
     * platform espix imitates everywhere else is the lesser surprise.
     *
     * It also exists so the test suite can reach this command at all. An
     * endless loop cannot be driven by a harness that sends a line and waits
     * for a prompt, which left the two-sample arithmetic below with no
     * automated cover -- and that is exactly where `sshd:conn` came to be
     * reported at 386491%.
     */
    long frames = 0;                    /* 0 = until interrupted */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-b") == 0) {
            continue;                   /* batch: what this already does */
        }
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            char *end = NULL;
            frames = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || frames < 1) {
                espix_eprintf(s, "top: -n wants a positive count\n");
                return 1;
            }
            continue;
        }
        espix_eprintf(s, "usage: top [-b] [-n <frames>]\n");
        return 1;
    }

    /*
     * Sized once and kept for the whole run rather than per frame: this is a
     * loop, and uxTaskGetSystemState() wants a worst-case array anyway. The
     * slack covers tasks created while top is running.
     */
    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 8;

    TaskStatus_t *tasks = calloc(capacity, sizeof(TaskStatus_t));
    top_prev_t   *prev  = calloc(capacity, sizeof(top_prev_t));
    top_row_t    *rows  = calloc(capacity, sizeof(top_row_t));

    if (tasks == NULL || prev == NULL || rows == NULL) {
        espix_eprintf(s, "top: out of memory\n");
        free(tasks); free(prev); free(rows);
        return 1;
    }

    size_t                      prev_count   = 0;
    int64_t                     prev_us      = 0;
    bool                        have_prev    = false;
    bool                        interrupted  = false;
    long                        drawn        = 0;

    while (!interrupted && (frames == 0 || drawn < frames)) {
        const UBaseType_t count = uxTaskGetSystemState(tasks, capacity, NULL);

        /* The window, from the clock the run-time counters count. */
        const int64_t  now_us = esp_timer_get_time();
        const uint64_t window = have_prev && now_us > prev_us
                                    ? (uint64_t)(now_us - prev_us) : 0;

        unsigned running = 0;
        for (UBaseType_t i = 0; i < count; i++) {
            if (tasks[i].eCurrentState == eRunning) {
                running++;
            }

            rows[i].task  = &tasks[i];
            rows[i].pct   = 0;
            rows[i].known = false;

            if (!have_prev || window == 0) {
                continue;
            }

            /*
             * Matched on handle *and* task number. Matching on the handle alone
             * cost `sshd:conn` a reading of 386491%: a connection task spends
             * ~390ms on its key exchange, disconnects, its control block is
             * freed, the next connection is handed the same address, and the
             * new task's counter of ~0 minus the dead one's 390000 wrapped in
             * unsigned arithmetic to nearly 2^32. Sorted by CPU, it took
             * first place in the table. A comment here used to guess the cost
             * at "one wrong reading"; this is what it measured.
             */
            for (size_t j = 0; j < prev_count; j++) {
                if (prev[j].handle != tasks[i].xHandle ||
                    prev[j].number != tasks[i].xTaskNumber) {
                    continue;
                }

                const uint64_t used =
                    (uint64_t)(tasks[i].ulRunTimeCounter - prev[j].runtime);

                unsigned pct = (unsigned)(used * 100 / window);

                /* A backstop, not the fix: a task runs on one core at a time,
                 * so anything above 100 is this arithmetic going wrong again
                 * and should not be dressed up as a plausible number. */
                rows[i].pct   = (pct > 100) ? 100 : pct;
                rows[i].known = true;
                break;
            }
        }

        /* Idle share drives the "busy" figure and nothing else. Matched by
         * name: TaskStatus_t does not carry the per-core idle handles. */
        unsigned idle_pct = 0;
        unsigned idle_per_core[TOP_CORES_MAX] = { 0 };

        for (UBaseType_t i = 0; i < count; i++) {
            rows[i].idle = strncmp(rows[i].task->pcTaskName, "IDLE", 4) == 0;
            if (!rows[i].idle) {
                continue;
            }
            idle_pct += rows[i].pct;

            /*
             * Attribute it to the core it is pinned to. xCoreID is authoritative
             * where the build provides it; the trailing digit of "IDLE0" is the
             * same answer from the only other place FreeRTOS states it.
             */
#if configTASKLIST_INCLUDE_COREID
            const int core = (int)rows[i].task->xCoreID;
#else
            const char  d    = rows[i].task->pcTaskName[4];
            const int   core = (d >= '0' && d <= '9') ? d - '0' : -1;
#endif
            if (core >= 0 && core < TOP_CORES_MAX) {
                idle_per_core[core] += rows[i].pct;
            }
        }

        qsort(rows, count, sizeof(rows[0]), top_row_cmp);

        /*
         * Home the cursor and erase downwards rather than clearing the screen,
         * which would flicker once a second. Only when the terminal can take
         * escape sequences: a dumb one is better served by a scrolling block
         * than by literal ESC[2J.
         */
        if (s->ansi) {
            espix_printf(s, "\033[H\033[J");
        } else {
            espix_printf(s, "\n");
        }

        top_header(s, count, running, idle_per_core, idle_pct, have_prev);
        espix_printf(s, "%5s %-16s %2s %4s %4s %6s %5s\n",
                     "PID", "NAME", "ST", "PRI", "CORE", "STACK", "CPU%");

        unsigned shown = 0;
        for (UBaseType_t i = 0; i < count && shown < TOP_ROWS_MAX; i++) {
            if (rows[i].idle) {
                continue;
            }
            shown++;

            const TaskStatus_t *t   = rows[i].task;
            const espix_pid_t   pid = espix_proc_pid_of_task(t->xHandle);

            /* An app's thread as ps shows it: tid, and {process}. */
            espix_pid_t th_pid = ESPIX_PID_NONE, th_tid = ESPIX_PID_NONE;
            char        name[ESPIX_PROC_NAME_MAX];
            char        thread_name[ESPIX_PROC_NAME_MAX + 2];
            const char *shown = t->pcTaskName;

            char pid_str[12];
            if (pid != ESPIX_PID_NONE) {
                snprintf(pid_str, sizeof(pid_str), "%d", (int)pid);
            } else if (espix_proc_thread_of_task(t->xHandle, &th_pid, &th_tid) &&
                       espix_proc_name_of(th_pid, name, sizeof(name))) {
                snprintf(pid_str, sizeof(pid_str), "%d", (int)th_tid);
                snprintf(thread_name, sizeof(thread_name), "{%s}",
                         thread_label(t->pcTaskName, name));
                shown = thread_name;
            } else {
                snprintf(pid_str, sizeof(pid_str), "-");
            }

            char core_str[12];
#if configTASKLIST_INCLUDE_COREID
            if (t->xCoreID == tskNO_AFFINITY) {
                snprintf(core_str, sizeof(core_str), "any");
            } else {
                snprintf(core_str, sizeof(core_str), "%d", (int)t->xCoreID);
            }
#else
            snprintf(core_str, sizeof(core_str), "-");
#endif

            /* A task first seen this frame has no delta to report. Printing its
             * since-boot share here would be exactly the confusion this command
             * exists to remove, so it shows nothing instead. */
            char cpu[8];
            if (rows[i].known) {
                snprintf(cpu, sizeof(cpu), "%u%%", rows[i].pct);
            } else {
                snprintf(cpu, sizeof(cpu), "-");
            }

            espix_printf(s, "%5s %-16s %2c %4u %4s %6u %5s\n",
                         pid_str, shown,
                         task_state_char(t->eCurrentState),
                         (unsigned)t->uxCurrentPriority,
                         core_str,
                         (unsigned)t->usStackHighWaterMark,
                         cpu);
        }

        if (shown >= TOP_ROWS_MAX) {
            espix_printf(s, "...\n");
        }
        drawn++;

        /* Remember this sample for the next frame's delta. */
        for (UBaseType_t i = 0; i < count; i++) {
            prev[i].handle  = tasks[i].xHandle;
            prev[i].number  = tasks[i].xTaskNumber;
            prev[i].runtime = tasks[i].ulRunTimeCounter;
        }
        prev_count = count;
        prev_us    = now_us;
        have_prev  = true;

        /* No wait after the last frame of a bounded run: the interval exists to
         * space out a *display*, and there is nothing left to space it from. */
        if (frames != 0 && drawn >= frames) {
            break;
        }

        /* ^C ends the sleep at once; q, the key top reads (R-P7.7), is
         * checked each slice. */
        for (unsigned waited = 0; waited < TOP_INTERVAL_MS; waited += TOP_SLICE_MS) {
            if (espix_proc_sleep(TOP_SLICE_MS)) {
                interrupted = true;
                break;
            }
            if (espix_shell_take_key(s) == 'q') {
                interrupted = true;
                break;
            }
        }
    }

    free(tasks);
    free(prev);
    free(rows);

    /* Leave the prompt somewhere sensible rather than on top of the table. */
    espix_printf(s, "\n");
    return 0;
}

/* top reads q as Linux's does: from the terminal, in a mode that neither echoes nor waits for Enter. */
static int cmd_top(espix_session_t *s, int argc, char **argv)
{
    struct termios saved;
    const bool keys = espix_shell_keys_begin(s, &saved);
    const int rc = top_frames(s, argc, argv);
    if (keys) {
        espix_shell_keys_end(s, &saved);
    }
    return rc;
}

#else  /* !configUSE_TRACE_FACILITY */

static int cmd_ps(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    espix_eprintf(s, "ps: rebuild with CONFIG_FREERTOS_USE_TRACE_FACILITY=y\n");
    return 1;
}

static int cmd_top(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    espix_eprintf(s, "top: rebuild with CONFIG_FREERTOS_USE_TRACE_FACILITY=y\n");
    return 1;
}

#endif

/* ------------------------------------------------------------------ */

static const char *klog_level_char(uint8_t level)
{
    switch (level) {
    case ESPIX_KLOG_ERROR: return "E";
    case ESPIX_KLOG_WARN:  return "W";
    case ESPIX_KLOG_DEBUG: return "D";
    default:               return "I";
    }
}

/*
 * The ring stores monotonic milliseconds, which is the right thing to store:
 * it cannot be invalidated by the clock being set. Wall-clock rendering for
 * `dmesg -T` is therefore derived here, from the offset between the two clocks
 * *right now* -- exactly how Linux's dmesg -T works, and with the same happy
 * side effect that lines logged before NTP answered come out with correct
 * times afterwards.
 */
typedef struct {
    espix_session_t *s;
    bool             ctime;         /* -T */
    uint32_t         next_seq;      /* one past the last line printed */
    time_t           wall_at_zero;  /* wall clock at monotonic ms == 0 */
} dmesg_ctx_t;

static bool dmesg_visit(void *ctx, const espix_klog_entry_t *e)
{
    dmesg_ctx_t *d = ctx;

    d->next_seq = e->seq + 1;
    if (d->ctime) {
        const time_t t = d->wall_at_zero + (time_t)(e->ts_ms / 1000);
        struct tm    tm;
        char         when[32];

        localtime_r(&t, &tm);
        strftime(when, sizeof(when), "%a %b %e %H:%M:%S %Y", &tm);

        espix_printf(d->s, "[%s] %s %s\n",
                     when, klog_level_char(e->level), e->text);
    } else {
        espix_printf(d->s, "[%6u.%03u] %s %s\n",
                     (unsigned)(e->ts_ms / 1000),
                     (unsigned)(e->ts_ms % 1000),
                     klog_level_char(e->level),
                     e->text);
    }
    return true;
}

/* The names `dmesg -n` accepts beside a bare number, in level order so the
 * index is the level. Linux takes both; a word is easier to remember and
 * harder to get backwards than "is 1 louder or quieter than 3". */
static const char *const k_level_names[] = { "err", "warn", "info", "debug" };

static bool level_from_arg(const char *arg, espix_klog_level_t *out)
{
    for (size_t i = 0; i < sizeof(k_level_names) / sizeof(k_level_names[0]); i++) {
        if (strcmp(arg, k_level_names[i]) == 0) {
            *out = (espix_klog_level_t)i;
            return true;
        }
    }

    if (arg[0] >= '0' && arg[0] <= '3' && arg[1] == '\0') {
        *out = (espix_klog_level_t)(arg[0] - '0');
        return true;
    }
    return false;
}

/*
 * `-n` on its own reports; `-n <level>` sets and is root's.
 *
 * Root because it is a property of the device rather than of the session that
 * asked: one user quieting the console silences it for whoever is on the serial
 * line too. Reading `dmesg` stays open to everyone, which is the same split
 * Linux draws.
 */
static int dmesg_level(espix_session_t *s, const char *arg)
{
    if (arg == NULL) {
        const espix_klog_level_t cur = espix_klog_console_level();
        espix_printf(s, "console level: %d (%s)\n", (int)cur,
                     k_level_names[cur]);
        return 0;
    }

    espix_klog_level_t level;
    if (!level_from_arg(arg, &level)) {
        espix_eprintf(s, "dmesg: bad level '%s'; want 0-3 or "
                        "err/warn/info/debug\n", arg);
        return 1;
    }
    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "dmesg: only root may change the console level\n");
        return 1;
    }

    espix_klog_set_console_level(level);
    espix_printf(s, "console level: %d (%s)\n", (int)level,
                 k_level_names[level]);
    return 0;
}

/*
 * Follow: print what arrives, one batch at a time, until Ctrl-C or q. This is
 * what a rolling ring wants -- a reader that keeps up never has to see a line
 * dropped, and one that falls behind is told how many it missed.
 */
static int follow_lines(espix_session_t *s, dmesg_ctx_t *ctx, uint32_t seq)
{
    /*
     * One line at a time, deliberately: an entry carries its text, so a batch of
     * them is kilobytes -- and this runs on the SSH connection's task, whose
     * stack a batch overflowed the first time it ran. A line per call is a few
     * more calls and no stack at all.
     */
    espix_klog_entry_t one;
    uint32_t           lost = 0;

    for (;;) {
        if (espix_shell_stopping(s) || espix_shell_take_key(s) == 'q') {
            break;
        }

        const size_t n = espix_klog_since(&seq, &one, 1, &lost);
        if (lost > 0) {
            espix_printf(s, "[%u earlier line%s dropped]\n", (unsigned)lost,
                         lost == 1 ? "" : "s");
            lost = 0;
        }
        if (n > 0) {
            dmesg_visit(ctx, &one);
        }

        if (n == 0) {
            /* In slices, for q; ^C ends a slice at once. */
            for (unsigned waited = 0; waited < 200; waited += 50) {
                if (espix_proc_sleep(50)) {
                    return 0;
                }
            }
        }
    }
    return 0;
}

/* q from the terminal in keys mode, as top reads it. */
static int dmesg_follow(espix_session_t *s, dmesg_ctx_t *ctx, uint32_t seq)
{
    struct termios saved;
    const bool keys = espix_shell_keys_begin(s, &saved);
    const int rc = follow_lines(s, ctx, seq);
    if (keys) {
        espix_shell_keys_end(s, &saved);
    }
    return rc;
}

static int cmd_dmesg(espix_session_t *s, int argc, char **argv)
{
    dmesg_ctx_t ctx = { .s = s };
    bool        follow = false, follow_new = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-T") == 0 || strcmp(argv[i], "--ctime") == 0) {
            ctx.ctime = true;
        } else if (strcmp(argv[i], "-w") == 0 ||
                   strcmp(argv[i], "--follow") == 0) {
            follow = true;
        } else if (strcmp(argv[i], "-W") == 0 ||
                   strcmp(argv[i], "--follow-new") == 0) {
            follow = follow_new = true;
        } else if (strcmp(argv[i], "-n") == 0 ||
                   strcmp(argv[i], "--console-level") == 0) {
            /* Consumes the next argument if there is one, and reports
             * otherwise. Returns either way: -n does not also list. */
            return dmesg_level(s, (i + 1 < argc) ? argv[i + 1] : NULL);
        } else {
            espix_eprintf(s, "dmesg: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    if (ctx.ctime) {
        /* Once per invocation, not per line: every entry shares the offset,
         * and re-reading the clock 96 times would be both slower and capable
         * of straddling a second boundary mid-listing. */
        ctx.wall_at_zero = time(NULL) - (time_t)(esp_log_timestamp() / 1000);
    }

    if (follow_new) {
        ctx.next_seq = espix_klog_next_seq();   /* -W: not what is already here */
    } else {
        espix_klog_foreach(dmesg_visit, &ctx);
    }

    const uint32_t dropped = espix_klog_dropped();
    if (dropped > 0 && !follow_new) {
        espix_printf(s, "[%u earlier line%s dropped]\n",
                     (unsigned)dropped, dropped == 1 ? "" : "s");
    }

    if (follow) {
        return dmesg_follow(s, &ctx, ctx.next_seq);
    }
    return 0;
}

/*
 * IDF's levels, indexed by their own enum, so the index *is* the level.
 *
 * Separate from k_level_names above because the two numberings are unrelated:
 * espix_klog's is ERROR=0..DEBUG=3 and IDF's is NONE=0..VERBOSE=5 -- so
 * `dmesg -n 2` and `log <tag> 2` mean different things, and sharing one table
 * would make that a trap rather than a fact.
 */
static const char *const k_esp_level_names[] = {
    "none", "err", "warn", "info", "debug", "verbose"
};

static bool esp_level_from_arg(const char *arg, esp_log_level_t *out)
{
    for (size_t i = 0; i < sizeof(k_esp_level_names) / sizeof(k_esp_level_names[0]); i++) {
        if (strcmp(arg, k_esp_level_names[i]) == 0) {
            *out = (esp_log_level_t)i;
            return true;
        }
    }

    if (arg[0] >= '0' && arg[0] <= '5' && arg[1] == '\0') {
        *out = (esp_log_level_t)(arg[0] - '0');
        return true;
    }
    return false;
}

/*
 * log <tag> [level] -- a component's log level, at runtime.
 *
 * This is IDF's esp_log_level_set()/esp_log_level_get(), which is what every
 * ESP-IDF application reaches for to turn one subsystem's chatter on without
 * rebuilding. It is worth having here for a specific reason: much of what
 * espix's own code cannot see is logged by IDF at DEBUG -- a FatFs FRESULT, a
 * USB transfer's failure -- so without this the only way to read those numbers
 * is to edit a component's source and change its log level. `dmesg` looks like
 * it should do this and does not: it reads espix's ring and sets which of
 * *espix's* lines reach the console.
 *
 * `*` is every tag, as IDF defines it. Not enumerable -- IDF keeps its tag table
 * private and offers no way to walk it -- so this reports one tag at a time
 * rather than listing.
 *
 * Root only to set, readable by anyone: the same split `dmesg -n` draws, and for
 * the same reason. One session raising a noisy tag's level fills the ring and
 * the console for everyone on the device.
 */
static int cmd_log(espix_session_t *s, int argc, char **argv)
{
    if (argc == 1) {
        espix_printf(s, "usage: log <tag> [level]\n"
                        "       levels: %s, %s, %s, %s, %s, %s  (or 0-5)\n"
                        "       '*' is every tag -- IDF's own wildcard\n",
                     k_esp_level_names[0], k_esp_level_names[1],
                     k_esp_level_names[2], k_esp_level_names[3],
                     k_esp_level_names[4], k_esp_level_names[5]);
        /*
         * Said here rather than only in the docs, because asking for "verbose"
         * and seeing nothing happen looks like a broken command. IDF compiles
         * out whatever is above CONFIG_LOG_MAXIMUM_LEVEL, and ESP_LOGV is a
         * no-op when the ceiling is DEBUG -- which it is in this build.
         */
#if CONFIG_LOG_MAXIMUM_LEVEL < 5
        espix_printf(s, "note: this build compiles up to %s; "
                        "'verbose' will show nothing\n",
                     k_esp_level_names[CONFIG_LOG_MAXIMUM_LEVEL]);
#endif
        return 0;
    }

    const char *tag = argv[1];

    if (argc == 2) {
        const esp_log_level_t cur = esp_log_level_get(tag);
        espix_printf(s, "%s: %s\n", tag,
                     (cur <= ESP_LOG_VERBOSE) ? k_esp_level_names[cur]
                                              : "unknown");
        return 0;
    }

    esp_log_level_t level;
    if (!esp_level_from_arg(argv[2], &level)) {
        espix_eprintf(s, "log: bad level '%s'; want 0-5 or none/err/warn/"
                         "info/debug/verbose\n", argv[2]);
        return 1;
    }
    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "log: only root may change a log level\n");
        return 1;
    }

    esp_log_level_set(tag, level);
    espix_printf(s, "%s: %s\n", tag, k_esp_level_names[level]);
    return 0;
}

/* ------------------------------------------------------------------ */

static int cmd_coredump(espix_session_t *s, int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "erase") == 0) {
        const esp_err_t err = espix_fault_coredump_erase();
        if (err != ESP_OK) {
            espix_eprintf(s, "coredump: erase failed: %s\n",
                         esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "core dump erased\n");
        return 0;
    }

    espix_coredump_info_t info;
    if (espix_fault_coredump_status(&info) != ESP_OK) {
        espix_eprintf(s, "coredump: cannot read the coredump partition\n");
        return 1;
    }

    if (!info.present) {
        espix_printf(s, "no core dump stored\n");
        return 0;
    }

    espix_printf(s, "core dump: %u bytes at flash 0x%06x\n",
                 (unsigned)info.size, (unsigned)info.flash_addr);
    if (info.task[0] != '\0') {
        espix_printf(s, "  faulting task: %s\n", info.task);
        espix_printf(s, "  pc:            0x%08x%s\n", (unsigned)info.pc,
                     info.same_build ? "" : "  (stale, see below)");
    }
    if (!info.same_build) {
        espix_printf(s, "  WARNING: this dump came from a different firmware "
                        "build.\n"
                        "           Its addresses do not correspond to the "
                        "running ELF —\n"
                        "           decoding them yields the wrong functions.\n");
    }

    /*
     * The panic that put the dump there, as espix recorded it while it was
     * happening: task, kind, and the message. The message is the diagnosis on its
     * own -- an assert's file and line -- and needs neither the matching ELF nor
     * the serial port that decoding the dump needs. `dmesg` reports this too, but
     * only until the ring rolls over it.
     */
    const espix_fault_record_t *rec = espix_fault_last();
    if (rec != NULL) {
        espix_printf(s, "  panic:          %s in task '%s', core %d\n",
                     espix_fault_exception_str(rec->exception), rec->task,
                     rec->core);
        if (rec->details[0] != '\0') {
            espix_printf(s, "  reason:         %s\n", rec->details);
        } else if (rec->reason[0] != '\0') {
            espix_printf(s, "  reason:         %s\n", rec->reason);
        }
    }

    /* The registers and stacks are all in there, but decoding them needs the
     * matching ELF, which lives on the host. */
    espix_printf(s, "  full backtrace: idf.py -p <port> coredump-info\n");
    espix_printf(s, "  free it with:   coredump erase\n");
    return 0;
}

/* ------------------------------------------------------------------ */

extern char _iram_text_start[], _iram_text_end[], _text_start[], _text_end[];

/* A word on a stack as the code address it would be; Xtensa keeps the window size in a return address's top bits. */
static uintptr_t code_addr(uint32_t w)
{
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    w = (w & 0x3fffffffu) | 0x40000000u;
#endif
    const bool iram  = w >= (uintptr_t)_iram_text_start && w < (uintptr_t)_iram_text_end;
    const bool flash = w >= (uintptr_t)_text_start && w < (uintptr_t)_text_end;
    return (iram || flash) ? w : 0;
}

/* The code addresses on a task's stack, innermost first: its call chain, for addr2line on the host. */
static int cmd_kstack(espix_session_t *s, int argc, char **argv)
{
    char *end = NULL;
    const long want = (argc == 2) ? strtol(argv[1], &end, 10) : 0;
    if (argc != 2 || end == argv[1] || *end != '\0' || want <= 0) {
        espix_eprintf(s, "usage: kstack <pid>\n");
        return 2;
    }
    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "kstack: only root may read a task's stack\n");
        return 1;
    }

    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *tasks = calloc(capacity, sizeof(*tasks));
    if (tasks == NULL) {
        espix_eprintf(s, "kstack: out of memory\n");
        return 1;
    }
    const UBaseType_t n = uxTaskGetSystemState(tasks, capacity, NULL);
    TaskSnapshot_t snap = { 0 };
    char name[configMAX_TASK_NAME_LEN] = "";
    for (UBaseType_t i = 0; i < n; i++) {
        if (espix_proc_pid_of_task(tasks[i].xHandle) == (espix_pid_t)want) {
            vTaskGetSnapshot(tasks[i].xHandle, &snap);
            strlcpy(name, tasks[i].pcTaskName, sizeof(name));
            break;
        }
    }
    free(tasks);
    if (snap.pxTopOfStack == NULL) {
        espix_eprintf(s, "kstack: no task has pid %ld\n", want);
        return 1;
    }

    espix_printf(s, "pid %ld (%s), sp 0x%08" PRIxPTR ":", want, name, (uintptr_t)snap.pxTopOfStack);
    for (const uint32_t *p = (const uint32_t *)snap.pxTopOfStack; p < (const uint32_t *)snap.pxEndOfStack; p++) {
        const uintptr_t a = code_addr(*p);
        if (a != 0) {
            espix_printf(s, " %08" PRIxPTR, a);
        }
    }
    espix_printf(s, "\n");
    return 0;
}

/* ------------------------------------------------------------------ */

static int cmd_passwd(espix_session_t *s, int argc, char **argv)
{
    const char *user = (argc > 1) ? argv[1] : "esp";

    /*
     * Taken as an argument rather than prompted for. Reading a password without
     * echo needs terminal control the session abstraction does not expose yet,
     * and prompting *with* echo would be worse than being honest about it.
     * Revisit when the reentrant line editor lands.
     */
    /*
     * `passwd -l <user>` takes a password away rather than setting one, which
     * is how root goes back to being unreachable after somebody gave it one.
     * Root's alone: locking an account is administration, not self-service, and
     * locking your own would be a way to shut yourself out with one typo.
     */
    if (argc == 3 && strcmp(argv[1], "-l") == 0) {
        if (s == NULL || s->uid != 0) {
            espix_eprintf(s, "passwd: only root can lock an account\n");
            return 1;
        }

        const esp_err_t err = espix_auth_lock(argv[2]);
        if (err != ESP_OK) {
            espix_eprintf(s, "passwd: %s: %s\n", argv[2],
                         (err == ESP_ERR_NOT_FOUND) ? "no such user"
                                                    : esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "%s can no longer log in\n", argv[2]);
        return 0;
    }

    if (argc < 3) {
        espix_eprintf(s, "usage: passwd [user] <new-password>\n");
        espix_eprintf(s, "       passwd -l <user>    take the password away\n");
        espix_eprintf(s, "note: the password is echoed and enters shell "
                         "history; no-echo input needs the new line editor\n");
        return 1;
    }

    const char *password = argv[argc - 1];
    if (argc == 2) {
        user = "esp";
    }

    /*
     * Your own password, or root changing anybody's.
     *
     * This check did not exist and did not need to: before accounts had uids
     * nothing followed from being one user rather than another. It does now.
     * root is seeded locked precisely so that nobody can log in as uid 0, and
     * uid 0 skips every permission check -- so an unprivileged `passwd root
     * hunter2` would have handed out the superuser, undoing the whole branch in
     * one command.
     */
    if (s != NULL && s->uid != 0 && strcmp(user, s->user) != 0) {
        espix_eprintf(s, "passwd: only root can change another user's "
                        "password\n");
        return 1;
    }

    const esp_err_t err = espix_auth_set_password(user, password);
    if (err != ESP_OK) {
        espix_eprintf(s, "passwd: %s: %s\n", user,
                     (err == ESP_ERR_NOT_FOUND) ? "no such user"
                                                : esp_err_to_name(err));
        return 1;
    }

    espix_printf(s, "password updated for %s\n", user);
    return 0;
}

static int cmd_whoami(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* Every session carries a name now -- "root" on the console, the
     * authenticated one over SSH -- so there is no fallback to invent here. */
    espix_printf(s, "%s\n", (s != NULL && s->user[0] != '\0') ? s->user : "?");
    return 0;
}

/*
 * uid=1000(esp) gid=1000(esp), the way id(1) writes it.
 *
 * The name comes from the session and the number from the same field the
 * filesystem checks, so if these two ever disagree the output says so rather
 * than hiding it behind one of them.
 */
/* id [-u|-g] [-n]: the session's ids, or with -u or -g just the one, by name with -n, as coreutils' id. */
static int cmd_id(espix_session_t *s, int argc, char **argv)
{
    bool want_u = false, want_g = false, by_name = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        for (const char *p = a + 1; a[0] == '-' && *p != '\0'; p++) {
            switch (*p) {
            case 'u': want_u  = true; break;
            case 'g': want_g  = true; break;
            case 'n': by_name = true; break;
            default:
                espix_eprintf(s, "id: unknown option -%c\n", *p);
                espix_eprintf(s, "usage: id [-u|-g] [-n]\n");
                return 1;
            }
        }
        if (a[0] != '-' || a[1] == '\0') {
            espix_eprintf(s, "usage: id [-u|-g] [-n]\n");
            return 1;
        }
    }
    if ((want_u && want_g) || (by_name && !want_u && !want_g)) {
        espix_eprintf(s, "id: -n needs one of -u or -g\n");
        return 1;
    }

    if (s == NULL) {
        return 1;
    }

    char ubuf[ESPIX_USER_MAX];
    if (!espix_auth_name_for_uid(s->uid, ubuf, sizeof(ubuf))) {
        strlcpy(ubuf, s->user, sizeof(ubuf));
    }

    char gname[ESPIX_USER_MAX];
    if (!espix_auth_group_name(s->gid, gname, sizeof(gname))) {
        strlcpy(gname, ubuf, sizeof(gname));
    }

    if (want_u && by_name) {
        espix_printf(s, "%s\n", ubuf);
    } else if (want_u) {
        espix_printf(s, "%u\n", (unsigned)s->uid);
    } else if (want_g && by_name) {
        espix_printf(s, "%s\n", gname);
    } else if (want_g) {
        espix_printf(s, "%u\n", (unsigned)s->gid);
    } else {
        espix_printf(s, "uid=%u(%s) gid=%u(%s)", (unsigned)s->uid, ubuf, (unsigned)s->gid, gname);
        /* The supplementary groups, as Linux's id lists them: an unnamed one as its number alone. */
        for (int i = 0; i < s->ngroups; i++) {
            char g[ESPIX_USER_MAX];
            espix_printf(s, "%s%u", (i == 0) ? " groups=" : ",", (unsigned)s->groups[i]);
            if (espix_auth_group_name(s->groups[i], g, sizeof(g))) {
                espix_printf(s, "(%s)", g);
            }
        }
        espix_printf(s, "\n");
    }
    return 0;
}

#if CONFIG_HEAP_TASK_TRACKING
/* Live tasks by handle: a handle not among them belongs to a deleted task, which must not be followed. */
static bool task_live(TaskHandle_t h, const TaskSnapshot_t *snap, UBaseType_t n)
{
    for (UBaseType_t i = 0; i < n; i++) {
        if ((TaskHandle_t)snap[i].pxTCB == h) {
            return true;
        }
    }
    return false;
}

/* Heap held per task, by handle (IDF's own printer follows deleted tasks' freed TCBs). */
static int cmd_heaptasks(espix_session_t *s, int argc, char **argv)
{
    if (s == NULL || s->uid != 0) {
        espix_eprintf(s, "heaptasks: only root can do that\n");
        return 1;
    }
    enum { TOTALS = 64, BLOCKS = 48, SNAPS = 64 };
    heap_task_totals_t *totals = calloc(TOTALS, sizeof(*totals));
    heap_task_block_t  *blocks = calloc(BLOCKS, sizeof(*blocks));
    TaskSnapshot_t     *snap   = calloc(SNAPS, sizeof(*snap));
    if (totals == NULL || blocks == NULL || snap == NULL) {
        free(totals);
        free(blocks);
        free(snap);
        return 1;
    }
    UBaseType_t tcb_sz;
    const UBaseType_t live = uxTaskGetSnapshotAll(snap, SNAPS, &tcb_sz);

    size_t ntot = 0;
    heap_task_info_params_t p = { 0 };
    p.caps[0] = MALLOC_CAP_INTERNAL;
    p.mask[0] = MALLOC_CAP_INTERNAL;
    p.caps[1] = MALLOC_CAP_SPIRAM;
    p.mask[1] = MALLOC_CAP_SPIRAM;
    p.totals = totals;
    p.num_totals = &ntot;
    p.max_totals = TOTALS;
    (void)heap_caps_get_per_task_info(&p);

    espix_printf(s, "%-10s %-16s %12s %12s\n", "TASK", "NAME", "INTERNAL", "PSRAM");
    TaskHandle_t dead[TOTALS];
    size_t ndead = 0;
    for (size_t i = 0; i < ntot; i++) {
        const bool alive = totals[i].task == NULL || task_live(totals[i].task, snap, live);
        if (!alive) {
            dead[ndead++] = totals[i].task;
        }
        espix_printf(s, "%p %-16s %6u/%-5u %6u/%-5u\n", (void *)totals[i].task,
                     totals[i].task == NULL ? "(before tasks)" : alive ? pcTaskGetName(totals[i].task) : "(deleted)",
                     (unsigned)totals[i].size[0], (unsigned)totals[i].count[0],
                     (unsigned)totals[i].size[1], (unsigned)totals[i].count[1]);
    }

    /* `heaptasks <handle>`: that task's blocks alone, with their first bytes, which usually say what they are. */
    if (argc > 1) {
        dead[0] = (TaskHandle_t)strtoul(argv[1], NULL, 16);
        ndead   = 1;
    }
    if (argc > 1 && ndead > 0) {
        size_t nb = 0;
        heap_task_info_params_t q = { 0 };
        q.caps[0] = MALLOC_CAP_INTERNAL;
        q.mask[0] = MALLOC_CAP_INTERNAL;
        q.tasks = dead;
        q.num_tasks = ndead;
        q.totals = totals;
        q.num_totals = &nb;
        q.max_totals = TOTALS;
        q.blocks = blocks;
        q.max_blocks = BLOCKS;
        const size_t n = heap_caps_get_per_task_info(&q);
        espix_printf(s, "blocks of %p:\n", (void *)dead[0]);
        for (size_t i = 0; i < n && i < BLOCKS; i++) {
            const uint8_t *b = blocks[i].address;
            espix_printf(s, "  %p by %p, %u bytes:", blocks[i].address, (void *)blocks[i].task,
                         (unsigned)blocks[i].size);
            for (size_t k = 0; k < 32 && k < blocks[i].size; k++) {
                espix_printf(s, " %02x", b[k]);
            }
            espix_printf(s, "\n");
        }
    }
    free(totals);
    free(blocks);
    free(snap);
    return 0;
}
#endif

static void ttytest_say(void *ctx, const char *line)
{
    espix_printf(ctx, "%s\n", line);
}

static int cmd_ttytest(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (s == NULL || s->uid != 0) {
        espix_eprintf(s, "ttytest: only root can do that\n");
        return 1;
    }
    return espix_tty_selftest(ttytest_say, s);
}

/* ------------------------------------------------------------------ */
/* stty                                                                */
/* ------------------------------------------------------------------ */

/* The flags stty names: which word of the termios, and the bit. */
typedef struct {
    const char *name;
    uint8_t     word;           /* 0 iflag, 1 oflag, 3 lflag */
    tcflag_t    bit;
} stty_flag_t;

static const stty_flag_t k_stty_flags[] = {
    { "icrnl", 0, ICRNL }, { "inlcr", 0, INLCR }, { "igncr", 0, IGNCR }, { "istrip", 0, ISTRIP }, { "ixon", 0, IXON },
    { "opost", 1, OPOST }, { "onlcr", 1, ONLCR },
    { "isig", 3, ISIG }, { "icanon", 3, ICANON }, { "iexten", 3, IEXTEN }, { "echo", 3, ECHO },
    { "echoe", 3, ECHOE }, { "echok", 3, ECHOK }, { "echonl", 3, ECHONL }, { "noflsh", 3, NOFLSH },
    { "tostop", 3, TOSTOP },
};

static tcflag_t *stty_word(struct termios *t, uint8_t w)
{
    return (w == 0) ? &t->c_iflag : (w == 1) ? &t->c_oflag : &t->c_lflag;
}

/* ^C for 0x03, ^? for DEL, <undef> for none. */
static void stty_cc(char *buf, size_t len, cc_t c)
{
    if (c == 0) {
        strlcpy(buf, "<undef>", len);
    } else if (c == 0x7f) {
        strlcpy(buf, "^?", len);
    } else if (c < 0x20) {
        snprintf(buf, len, "^%c", c + '@');
    } else {
        snprintf(buf, len, "%c", c);
    }
}

/* As GNU's: the size, then the flags that differ from sane, or with -a every one and the control characters. */
static void stty_show(espix_session_t *s, espix_tty_t *tty, const struct termios *t, bool all)
{
    int cols = 0, rows = 0;
    espix_tty_get_winsize(tty, &cols, &rows);
    espix_printf(s, "rows %d; columns %d;\n", rows, cols);
    if (all) {
        static const struct { const char *name; int idx; } cc[] = {
            { "intr", VINTR }, { "quit", VQUIT }, { "erase", VERASE }, { "kill", VKILL }, { "eof", VEOF },
            { "start", VSTART }, { "stop", VSTOP }, { "susp", VSUSP },
        };
        for (size_t i = 0; i < sizeof(cc) / sizeof(cc[0]); i++) {
            char c[12];
            stty_cc(c, sizeof(c), t->c_cc[cc[i].idx]);
            espix_printf(s, "%s = %s; ", cc[i].name, c);
        }
        espix_printf(s, "min = %u; time = %u;\n", t->c_cc[VMIN], t->c_cc[VTIME]);
    }
    struct termios sane;
    espix_tty_sane(&sane);
    struct termios copy = *t;
    bool any = false;
    for (size_t i = 0; i < sizeof(k_stty_flags) / sizeof(k_stty_flags[0]); i++) {
        const stty_flag_t *f = &k_stty_flags[i];
        const bool on = (*stty_word(&copy, f->word) & f->bit) != 0;
        if (all || on != ((*stty_word(&sane, f->word) & f->bit) != 0)) {
            espix_printf(s, "%s%s ", on ? "" : "-", f->name);
            any = true;
        }
    }
    if (any) {
        espix_printf(s, "\n");
    }
}

static int cmd_stty(espix_session_t *s, int argc, char **argv)
{
    espix_tty_t *const tty = (s != NULL) ? s->tty : NULL;
    if (tty == NULL || espix_tty_is_pipe(tty)) {
        espix_eprintf(s, "stty: standard input: not a terminal\n");
        return 1;
    }
    struct termios t;
    espix_tty_getattr(tty, &t);
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "-a") == 0)) {
        stty_show(s, tty, &t, argc == 2);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "size") == 0) {
            int cols = 0, rows = 0;
            espix_tty_get_winsize(tty, &cols, &rows);
            espix_printf(s, "%d %d\n", rows, cols);
        } else if (strcmp(a, "raw") == 0) {
            espix_tty_makeraw(&t);
        } else if (strcmp(a, "-raw") == 0 || strcmp(a, "cooked") == 0) {
            t.c_iflag |= ICRNL;
            t.c_oflag |= OPOST;
            t.c_lflag |= ISIG | ICANON;
        } else if (strcmp(a, "sane") == 0) {
            espix_tty_sane(&t);
        } else if ((strcmp(a, "rows") == 0 || strcmp(a, "cols") == 0 || strcmp(a, "columns") == 0) && i + 1 < argc) {
            int cols = 0, rows = 0;
            espix_tty_get_winsize(tty, &cols, &rows);
            const int n = atoi(argv[++i]);
            if (n <= 0) {
                espix_eprintf(s, "stty: invalid integer argument '%s'\n", argv[i]);
                return 1;
            }
            if (a[0] == 'r') {
                rows = n;
            } else {
                cols = n;
            }
            espix_tty_set_winsize(tty, cols, rows);
        } else {
            const bool off = a[0] == '-';
            const char *name = off ? a + 1 : a;
            size_t j = 0;
            while (j < sizeof(k_stty_flags) / sizeof(k_stty_flags[0]) && strcmp(k_stty_flags[j].name, name) != 0) {
                j++;
            }
            if (j == sizeof(k_stty_flags) / sizeof(k_stty_flags[0])) {
                espix_eprintf(s, "stty: invalid argument '%s'\n", a);
                return 1;
            }
            tcflag_t *w = stty_word(&t, k_stty_flags[j].word);
            *w = off ? (tcflag_t)(*w & ~k_stty_flags[j].bit) : (tcflag_t)(*w | k_stty_flags[j].bit);
        }
    }
    espix_tty_setattr(tty, TCSADRAIN, &t);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Accounts and groups                                                 */
/* ------------------------------------------------------------------ */

/* Every one of these is root's. Nothing below re-checks it. */
static bool require_root(espix_session_t *s, const char *cmd)
{
    if (s != NULL && s->uid == 0) {
        return true;
    }
    espix_eprintf(s, "%s: only root can do that\n", cmd);
    return false;
}

static const char *auth_err(esp_err_t rc)
{
    switch (rc) {
    case ESP_ERR_NOT_FOUND:      return "no such user or group";
    case ESP_ERR_INVALID_STATE:  return "already exists";
    case ESP_ERR_INVALID_ARG:    return "invalid name";
    case ESP_ERR_NOT_ALLOWED:    return "not permitted";
    case ESP_ERR_NO_MEM:         return "no room left";
    default:                     return esp_err_to_name(rc);
    }
}

/*
 * useradd [-m] [-r] [-G group,...] <name>
 *
 * useradd(8) semantics, including the two that surprise people: no home
 * directory unless -m, and no password ever. Both are right here -- a session
 * whose home is missing already falls back to /, and leaving the password to
 * `passwd` keeps the one command that has to take a password on the command
 * line down to one.
 */
static int cmd_useradd(espix_session_t *s, int argc, char **argv)
{
    bool        system    = false;
    bool        make_home = false;
    const char *groups    = NULL;
    const char *name      = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0) {
            make_home = true;
        } else if (strcmp(argv[i], "-r") == 0) {
            system = true;
        } else if (strcmp(argv[i], "-G") == 0 && i + 1 < argc) {
            groups = argv[++i];
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "useradd: %s: unsupported option\n", argv[i]);
            return 1;
        } else if (name == NULL) {
            name = argv[i];
        } else {
            espix_eprintf(s, "useradd: one name at a time\n");
            return 1;
        }
    }

    if (name == NULL) {
        espix_eprintf(s, "usage: useradd [-m] [-r] [-G group,...] <name>\n");
        return 1;
    }
    if (!require_root(s, "useradd")) {
        return 1;
    }

    esp_err_t rc = espix_auth_user_add(name, system, make_home);
    if (rc != ESP_OK) {
        espix_eprintf(s, "useradd: %s: %s\n", name, auth_err(rc));
        return 1;
    }

    if (groups != NULL) {
        rc = espix_auth_set_groups(name, groups, true);
        if (rc != ESP_OK) {
            espix_eprintf(s, "useradd: %s: added, but groups: %s\n", name,
                         auth_err(rc));
            return 1;
        }
    }

    espix_printf(s, "%s created; it has no password until you set one\n", name);
    return 0;
}

static int cmd_userdel(espix_session_t *s, int argc, char **argv)
{
    bool        remove_home = false;
    const char *name        = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) {
            remove_home = true;
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "userdel: %s: unsupported option\n", argv[i]);
            return 1;
        } else {
            name = argv[i];
        }
    }

    if (name == NULL) {
        espix_eprintf(s, "usage: userdel [-r] <name>\n");
        return 1;
    }
    if (!require_root(s, "userdel")) {
        return 1;
    }

    const esp_err_t rc = espix_auth_user_del(name, remove_home);
    if (rc != ESP_OK) {
        espix_eprintf(s, "userdel: %s: %s\n", name, auth_err(rc));
        return 1;
    }
    return 0;
}

/* usermod -aG a,b <user> to append, -G a,b to replace. */
static int cmd_usermod(espix_session_t *s, int argc, char **argv)
{
    const char *groups = NULL;
    const char *name   = NULL;
    bool        append = false;
    bool        seen   = false;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-aG") == 0 || strcmp(argv[i], "-Ga") == 0) &&
            i + 1 < argc) {
            append = true;
            seen   = true;
            groups = argv[++i];
        } else if (strcmp(argv[i], "-G") == 0 && i + 1 < argc) {
            seen   = true;
            groups = argv[++i];
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "usermod: %s: unsupported option\n", argv[i]);
            return 1;
        } else {
            name = argv[i];
        }
    }

    if (name == NULL || !seen) {
        espix_eprintf(s, "usage: usermod -aG <group,...> <user>   append\n");
        espix_eprintf(s, "       usermod -G <group,...> <user>    replace\n");
        return 1;
    }
    if (!require_root(s, "usermod")) {
        return 1;
    }

    const esp_err_t rc = espix_auth_set_groups(name, groups, append);
    if (rc != ESP_OK) {
        espix_eprintf(s, "usermod: %s: %s\n", name, auth_err(rc));
        return 1;
    }
    return 0;
}

static int cmd_groupadd(espix_session_t *s, int argc, char **argv)
{
    bool        system = false;
    const char *name   = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) {
            system = true;
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "groupadd: %s: unsupported option\n", argv[i]);
            return 1;
        } else {
            name = argv[i];
        }
    }

    if (name == NULL) {
        espix_eprintf(s, "usage: groupadd [-r] <name>\n");
        return 1;
    }
    if (!require_root(s, "groupadd")) {
        return 1;
    }

    const esp_err_t rc = espix_auth_group_add(name, system);
    if (rc != ESP_OK) {
        espix_eprintf(s, "groupadd: %s: %s\n", name, auth_err(rc));
        return 1;
    }
    return 0;
}

static int cmd_groupdel(espix_session_t *s, int argc, char **argv)
{
    if (argc != 2) {
        espix_eprintf(s, "usage: groupdel <name>\n");
        return 1;
    }
    if (!require_root(s, "groupdel")) {
        return 1;
    }

    const esp_err_t rc = espix_auth_group_del(argv[1]);
    if (rc != ESP_OK) {
        espix_eprintf(s, "groupdel: %s: %s\n", argv[1], auth_err(rc));
        return 1;
    }
    return 0;
}

/* groups [user] -- the current session's if none is named. */
static int cmd_groups(espix_session_t *s, int argc, char **argv)
{
    const char *user = (argc > 1) ? argv[1] : (s != NULL ? s->user : NULL);

    if (user == NULL || user[0] == '\0') {
        return 1;
    }

    espix_gid_t  gids[ESPIX_NGROUPS_MAX];
    const size_t n = espix_auth_groups(user, gids, ESPIX_NGROUPS_MAX);

    if (n == 0) {
        espix_eprintf(s, "groups: %s: no such user\n", user);
        return 1;
    }

    espix_printf(s, "%s :", user);
    for (size_t i = 0; i < n; i++) {
        char name[ESPIX_USER_MAX];
        if (espix_auth_group_name(gids[i], name, sizeof(name))) {
            espix_printf(s, " %s", name);
        } else {
            espix_printf(s, " %u", (unsigned)gids[i]);
        }
    }
    espix_printf(s, "\n");
    return 0;
}

/* sudo as a program of its own: the process, the target by now, becomes the command, in the target's environment. */
static int sudo_exec(espix_session_t *s, const char *from, const char *home, int argc, char **argv)
{
    char abs[ESPIX_PATH_MAX];
    const int found = espix_cmd_program(s, argv[0], abs, sizeof(abs));
    if (found != 0) {
        if (found < 0) {
            espix_eprintf(s, "sudo: %s: command not found\n", argv[0]);
        }
        return 1;
    }

    char  set[4][ESPIX_ENV_NAME_MAX + 64];
    const char *const names[] = { "HOME", "USER", "LOGNAME", "SUDO_USER" };
    const char *const vals[]  = { home, s->user, s->user, from };
    int   n = 0;
    while (s->environ[n] != NULL) {
        n++;
    }
    char **const envp = calloc((size_t)n + 5, sizeof(*envp));
    if (envp == NULL) {
        espix_eprintf(s, "sudo: out of memory\n");
        return 1;
    }
    int out = 0;
    for (int i = 0; i < n; i++) {
        bool ours = false;
        for (int k = 0; k < 4; k++) {
            const size_t len = strlen(names[k]);
            ours = ours || (strncmp(s->environ[i], names[k], len) == 0 && s->environ[i][len] == '=');
        }
        if (!ours) {
            envp[out++] = s->environ[i];
        }
    }
    for (int k = 0; k < 4; k++) {
        snprintf(set[k], sizeof(set[k]), "%s=%s", names[k], vals[k]);
        envp[out++] = set[k];
    }
    const int r = s->exec(s, abs, argc, argv, envp);
    free(envp);
    if (r != 0) {
        espix_eprintf(s, "sudo: %s: %s\n", argv[0], strerror(-r));
        return 1;
    }
    return 0;
}

/*
 * Run one command as root.
 *
 * espix has no setuid path for builtins and no `su`, so this is the only way up
 * to uid 0 that does not need the serial console. Gated by /etc/sudoers, which
 * espix_auth reads -- the file is 0600 root and that component already holds
 * the privilege to reach it.
 *
 * It does NOT ask for a password, and that is a real weakness rather than an
 * oversight. espix cannot read input without echoing it, which is the same
 * limitation that makes `passwd` take the password as an argument; prompting
 * here would print it. The session is already authenticated as this user, and
 * sudo(8)'s own timestamp caching means a real one frequently does not re-ask
 * either -- but an unattended terminal is a way in that Linux would have shut.
 * Revisit with the reentrant line editor cmd_passwd() is also waiting on.
 *
 * The credential is raised around the dispatch and restored on every path out,
 * including the one where the command fails. A process spawned in between
 * copies uid 0 at admission and keeps it, which is correct: it was started
 * under sudo and may outlive the command that started it.
 */
static int cmd_sudo(espix_session_t *s, int argc, char **argv)
{
    if (s == NULL) {
        return 1;
    }
    /*
     * -u runs as somebody other than root, which is what a service account is
     * for: `sudo -u www /bin/httpd &` and the app has its own identity without
     * espix needing a service manager. No new authority -- anyone who may become
     * root may already become anybody, by becoming root first.
     */
    int         first = 1;
    const char *as    = NULL;

    if (argc > 2 && strcmp(argv[1], "-u") == 0) {
        as    = argv[2];
        first = 3;
    }

    if (first >= argc) {
        espix_eprintf(s, "usage: sudo [-u <user>] <command> [args...]\n");
        return 1;
    }

    if (s->uid != 0 && !espix_auth_may_sudo(s->user)) {
        espix_eprintf(s, "sudo: %s is not in %s\n", s->user, "/etc/sudoers");
        espix_klog(ESPIX_KLOG_WARN, "sudo", "%s: refused", s->user);
        return 1;
    }

    /* Resolve the target before touching the session, so a typo leaves the
     * caller as they were rather than mid-way through becoming somebody. */
    espix_user_t target;
    espix_gid_t  target_groups[ESPIX_NGROUPS_MAX];
    size_t       target_ngroups = 0;

    if (as != NULL) {
        if (espix_auth_lookup(as, &target) != ESP_OK) {
            espix_eprintf(s, "sudo: %s: no such user\n", as);
            return 1;
        }
        target_ngroups = espix_auth_groups(as, target_groups,
                                           ESPIX_NGROUPS_MAX);
    }

    /* Rejoin, because the dispatcher takes a line rather than an argv. Args
     * that were quoted on the way in lose their quoting here, which is the
     * same thing the shell's own re-parsing does elsewhere. */
    char line[ESPIX_LINE_MAX];
    size_t n = 0;

    for (int i = first; i < argc; i++) {
        const int wrote = snprintf(line + n, sizeof(line) - n, "%s%s",
                                   (i > first) ? " " : "", argv[i]);
        if (wrote < 0 || (size_t)wrote >= sizeof(line) - n) {
            if (s->exec != NULL) {
                break;                  /* only the log's copy; the program gets the words themselves */
            }
            espix_eprintf(s, "sudo: command line too long\n");
            return 1;
        }
        n += (size_t)wrote;
    }

    /*
     * The name goes with the numbers.
     *
     * Leaving `user` alone made the session run as one identity and answer to
     * another: `id` said bob while `whoami` said esp, and a nested sudo checked
     * esp's membership rather than bob's -- so `sudo -u bob sudo ...` was
     * allowed on the strength of a name the session no longer had. Not an
     * escalation, since the outer sudo had already granted the lot, but exactly
     * the disagreement `id` exists to make visible.
     */
    const uint16_t saved_uid     = s->uid;
    const uint16_t saved_gid     = s->gid;
    const uint8_t  saved_ngroups = s->ngroups;
    uint16_t       saved_groups[ESPIX_NGROUPS_MAX];
    char           saved_user[ESPIX_SESSION_USER_MAX];

    memcpy(saved_groups, s->groups, sizeof(saved_groups));
    strlcpy(saved_user, s->user, sizeof(saved_user));

    espix_klog(ESPIX_KLOG_INFO, "sudo", "%s runs as %s: %s", s->user,
               (as != NULL) ? as : "root", line);

    if (as != NULL) {
        s->uid     = target.uid;
        s->gid     = target.gid;
        s->ngroups = (uint8_t)target_ngroups;
        for (size_t i = 0; i < target_ngroups; i++) {
            s->groups[i] = target_groups[i];
        }
        strlcpy(s->user, target.name, sizeof(s->user));
    } else {
        s->uid       = 0;
        s->gid       = 0;
        s->groups[0] = 0;
        s->ngroups   = 1;
        strlcpy(s->user, ESPIX_AUTH_ROOT_USER, sizeof(s->user));
    }

    const int status = (s->exec != NULL)
                     ? sudo_exec(s, saved_user, (as != NULL) ? target.home : "/", argc - first, argv + first)
                     : espix_shell_run_line(s, line);

    s->uid     = saved_uid;
    s->gid     = saved_gid;
    s->ngroups = saved_ngroups;
    memcpy(s->groups, saved_groups, sizeof(saved_groups));
    strlcpy(s->user, saved_user, sizeof(s->user));

    return status;
}

/*
 * End the session, with an exit status.
 *
 * `exit` is the general form; `logout` is the same thing restricted to a login
 * shell, which is how bash draws the line and why both work over SSH while
 * only `exit` makes sense on a console nobody logged in to.
 */
static int session_end(espix_session_t *s, int argc, char **argv, bool login_only)
{
    /* Asking whether a login happened, not whether a user is named: the
     * console is called root and still never logged in. */
    if (login_only && !s->login) {
        espix_eprintf(s, "%s: not login shell: use `exit'\n", argv[0]);
        return 1;
    }

    /* Bare `exit` carries the last command's status, as $? does. */
    int status = s->last_status;

    if (argc > 1) {
        char *end = NULL;
        const long n = strtol(argv[1], &end, 10);

        if (end == argv[1] || *end != '\0' || n < 0 || n > 255) {
            espix_eprintf(s, "usage: %s [status]\n", argv[0]);
            return 1;               /* refuse, and stay */
        }
        status = (int)n;
    }

    s->last_status = status;
    s->want_exit   = true;
    return status;
}

static int cmd_exit(espix_session_t *s, int argc, char **argv)
{
    return session_end(s, argc, argv, false);
}

static int cmd_logout(espix_session_t *s, int argc, char **argv)
{
    return session_end(s, argc, argv, true);
}

/* ------------------------------------------------------------------ */

static espix_cmd_t s_sys_cmds[] = {
    { .name = "help",   .fn = cmd_help, .shell = true,
      .help = "list commands, or describe one", .usage = "help [command]" },
    { .name = "uname",  .fn = cmd_uname,
      .help = "print system information",       .usage = "uname [-a]" },
    { .name = "uptime", .fn = cmd_uptime,
      .help = "how long the system has been up", .usage = "uptime" },
    { .name = "free",   .fn = cmd_free,
      .help = "report memory usage",            .usage = "free" },
    { .name = "ps",     .fn = cmd_ps,
      .help = "list tasks and processes",
      .usage = "ps [-d [seconds]]" },
    { .name = "top",    .fn = cmd_top,
      .help = "live view of tasks and memory (q quits)",
      .usage = "top [-b] [-n <frames>]" },
    { .name = "dmesg",  .fn = cmd_dmesg,
      .help = "print the kernel log",
      .usage = "dmesg [-T] [-n <level>]" },
    { .name = "log",    .fn = cmd_log,
      .help = "show or set a component's log level",
      .usage = "log <tag> [level]" },
#if CONFIG_HEAP_TASK_TRACKING
    { .name = "heaptasks", .fn = cmd_heaptasks,
      .help = "heap held per task, deleted ones included (heap-debug builds)",
      .usage = "heaptasks [task handle]" },
#endif
    { .name = "stty", .fn = cmd_stty,
      .help = "show or change the terminal's settings",
      .usage = "stty [-a] | stty [raw|cooked|sane|size|rows N|cols N|[-]echo|[-]icanon|[-]isig|...]..." },
    { .name = "ttytest", .fn = cmd_ttytest,
      .help = "exercise the terminal line discipline on a tty of its own",
      .usage = "ttytest" },
    { .name = "kstack", .fn = cmd_kstack,
      .help = "list the code addresses on a task's stack, for addr2line",
      .usage = "kstack <pid>" },
    { .name = "coredump", .fn = cmd_coredump,
      .help = "show or erase the stored core dump",
      .usage = "coredump [erase]",

      /*
       * Reading the dump is not passive. esp_core_dump_get_summary() maps the
       * partition to parse the ELF (elf_core_dump_image_mmap ->
       * esp_partition_mmap), and mapping rewrites the MMU with the
       * external-memory cache frozen. PSRAM is behind that same cache, so a
       * PSRAM stack cannot survive it and esp_mm asserts on the stack pointer
       * rather than faulting later. This is the flag upgrade already carries
       * for esp_image_verify(); coredump maps too and did not. Erasing is a
       * flash write and wants the same stack for the same reason.
       */
      .stack = 8192, .internal_stack = true },
    { .name = "passwd", .fn = cmd_passwd,
      .help = "set a user's password",
      .usage = "passwd [user] <new-password> | passwd -l <user>" },
    { .name = "whoami", .fn = cmd_whoami,
      .help = "print the current user",
      .usage = "whoami" },
    { .name = "id",     .fn = cmd_id,
      .help = "print the current user and group ids",
      .usage = "id [-u|-g] [-n]" },
    { .name = "useradd", .fn = cmd_useradd,
      .help = "create a user account",
      .usage = "useradd [-m] [-r] [-G group,...] <name>" },
    { .name = "userdel", .fn = cmd_userdel,
      .help = "remove a user account",
      .usage = "userdel [-r] <name>" },
    { .name = "usermod", .fn = cmd_usermod,
      .help = "change a user's group membership",
      .usage = "usermod -aG <group,...> <user>" },
    { .name = "groupadd", .fn = cmd_groupadd,
      .help = "create a group",
      .usage = "groupadd [-r] <name>" },
    { .name = "groupdel", .fn = cmd_groupdel,
      .help = "remove a group",
      .usage = "groupdel <name>" },
    { .name = "groups", .fn = cmd_groups,
      .help = "list a user's groups",
      .usage = "groups [user]" },
    { .name = "sudo",   .fn = cmd_sudo,
      .help = "run a command as root, or as another user",
      .usage = "sudo [-u <user>] <command> [args...]" },
    { .name = "echo",   .fn = cmd_echo, .shell = true, .bin = true,
      .help = "print arguments",                .usage = "echo [text]..." },
    { .name = "clear",  .fn = cmd_clear,
      .help = "clear the screen",               .usage = "clear" },
    { .name = "exit",   .fn = cmd_exit, .shell = true,
      .help = "end this session",
      .usage = "exit [status]" },
    { .name = "logout", .fn = cmd_logout, .shell = true,
      .help = "end this session (login shells only)",
      .usage = "logout" },
    { .name = "reboot", .fn = cmd_reboot,
      .help = "restart the system",             .usage = "reboot" },
    { .name = "poweroff", .fn = cmd_poweroff,
      .help = "power off, and come back after a delay",
      .usage = "poweroff [minutes]" },
};

void espix_cmds_register_sys(void)
{
    espix_cmds_register_table(s_sys_cmds,
                             sizeof(s_sys_cmds) / sizeof(s_sys_cmds[0]));
}
