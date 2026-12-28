/*
 * Process commands: confine, kill, crash -- and the exec fallback, which is
 * where a bare command name becomes a running program.
 *
 * There was a `run` command here once, for loading an ELF off the rootfs and
 * executing it. It existed because there was no executable bit: something had
 * to say "this file is a program". There is one now, and exec_fallback() below
 * does what a shell does with a word that is not a builtin, so `hello` and
 * `/bin/hello` work without ceremony. `run` was deleted rather than kept as a
 * synonym: a second way to do the ordinary thing is a thing to explain.
 */

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "espix_appdata.h"
#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_shell.h"

/*
 * Whatever the program declared it needs, before it starts.
 *
 * The data a program does not ship is fetched once, and doing it here rather
 * than inside the program is what keeps a network handle out of the app ABI:
 * what a program needs off the network it declares in /etc/apps/<name>.conf and
 * the launcher resolves it, so a program still cannot open a connection.
 *
 * A failure is reported and *not* fatal. The manifest names one way to obtain
 * the data, not the only place the program may find it -- Doom reads a WAD from
 * a USB stick just as happily -- and refusing to run would make a declaration
 * into a straitjacket.
 */
static void appdata_resolve(espix_session_t *s, const char *abs)
{
    const char *app = strrchr(abs, '/');
    app = (app != NULL) ? app + 1 : abs;

    espix_fetch_progress_t progress = { .s = s };
    espix_appdata_info_t   info     = { 0 };

    const espix_appdata_status_t st =
        espix_appdata_ensure(app, espix_cmds_fetch_progress, &progress, &info);

    switch (st) {
    case ESPIX_APPDATA_OK:
        return;

    case ESPIX_APPDATA_NO_ROOM:
        espix_eprintf(s, "%s: %s needs %u bytes and / has %u free\n", app,
                      info.path, (unsigned)info.need, (unsigned)info.free_now);
        espix_eprintf(s, "%s: free some space first; an old kernel in /boot is "
                         "the usual candidate\n", app);
        break;

    case ESPIX_APPDATA_NO_NET:
        espix_eprintf(s, "%s: cannot fetch %s\n", app, info.path);
        break;

    case ESPIX_APPDATA_BAD_HASH:
        espix_eprintf(s, "%s: %s did not match its checksum, discarded\n",
                      app, info.path);
        break;

    default:
        espix_eprintf(s, "%s: cannot write %s: %s\n", app, info.path,
                      strerror(info.err));
        if (info.err == EACCES || info.err == EPERM) {
            /* The one failure whose answer is a different command rather than
             * a different disk. A system path needs the privilege to write it,
             * exactly as installing anything does. */
            espix_eprintf(s, "%s: installing it needs the privilege to write "
                             "there -- try 'sudo %s', or the desktop icon\n",
                          app, app);
        }
        break;
    }

    espix_eprintf(s, "%s: running anyway; it may find what it needs elsewhere\n",
                  app);
}

/* Why a program that is there did not start, in a shell's words, and the status for it. */
static int spawn_refused(espix_session_t *s, const char *who, const char *abs, esp_err_t err)
{
    const char *const why = (err == ESP_ERR_NOT_SUPPORTED) ? "Exec format error"
                          : (err == ESP_ERR_NOT_FOUND)     ? "bad interpreter: No such file or directory"
                          : (err == ESP_ERR_NOT_ALLOWED)   ? "Permission denied" : NULL;
    espix_eprintf(s, "%s: %s: %s\n", who, abs, (why != NULL) ? why : esp_err_to_name(err));
    return (why != NULL) ? 126 : 1;
}

/*
 * Spawn `abs` with the given argv and, unless backgrounded, wait for it and
 * report its status. Shared by `confine` and by the fallback that resolves a
 * bare command name to a program.
 */
static int run_program(espix_session_t *s, const char *abs, int argc,
                       char **argv, bool background, const char *root,
                       const char *who)
{
    espix_pid_t     pid = ESPIX_PID_NONE;

    appdata_resolve(s, abs);

    const esp_err_t err = espix_proc_spawn_elf(abs, argc, argv, s, root,
                                               !background, &pid);

    if (err != ESP_OK) {
        return spawn_refused(s, who, abs, err);
    }

    if (background) {
        const char *const slash = strrchr(abs, '/');
        espix_shell_job_started(s, pid, abs, (slash != NULL) ? slash + 1 : abs);
        return 0;
    }

    espix_proc_fg_t fg     = { .who = who };
    const int       status = espix_proc_wait_fg(s, pid, &fg);
    if (status < 0) {
        return 1;
    }
    if (status != 0 && !fg.stopped) {
        espix_shell_say(s, false, "[exit %d]\n", status);
    }
    return status;
}

/*
 * Whether a file may be run: 0 to go on, -1 when there is no such file (the caller decides what that
 * means), or the status to return for one without the execute bit. What kind of program it is, the spawn
 * finds out: spawn_refused() says what it answered, EACCES before ENOEXEC as on Linux.
 */
static int program_gate(espix_session_t *s, const char *abs, const char *shown)
{
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) {
        return -1;
    }
    if ((st.st_mode & S_IXUSR) == 0) {
        espix_eprintf(s, "espix: %s: Permission denied\n", shown);
        return 126;                     /* what a shell returns for this */
    }
    return 0;
}

/*
 * `confine <dir> <path> [args...] [&]`
 *
 * Give the program a root: it can name nothing outside <dir>. The binary itself
 * is read before the process exists, so it is normal for it to live outside --
 * `confine /srv/www /bin/httpd` is the shape this is for, alongside
 * `sudo -u www` giving the same program its own identity.
 *
 * A wrapper that adjusts one aspect of the execution context and then execs,
 * in the family of env, nice, nohup, setsid, setpriv and timeout. Those compose
 * by nesting and so does this: `sudo -u www confine /srv/www /bin/httpd` reads
 * as the two restrictions it is, and needs no special case, because sudo
 * re-dispatches a command line rather than spawning.
 *
 * **Not called chroot**, and the difference is not pedantry. chroot changes what
 * `/` means, so a chrooted program opens /index.html and the kernel gives it
 * /srv/www/index.html. espix resolves the path normally and *then* refuses
 * anything outside the root, so paths stay globally absolute and the program
 * must still say /srv/www/index.html. That is OpenBSD's unveil(2) -- a
 * visibility filter over ordinary resolution -- and a chroot invocation ported
 * here under that name would silently open the wrong paths.
 */
static int cmd_confine(espix_session_t *s, int argc, char **argv)
{
    static const char *const USAGE =
        "usage: confine <dir> <path> [args...] [&]\n";

    /* The shell stripped the trailing `&` and recorded the intent; see
     * espix_cmd_t.backgrounds. */
    const bool background = s->background;

    if (argc < 3) {
        espix_printf(s, "%s", USAGE);
        return 1;
    }

    /*
     * The root is resolved and checked here rather than in spawn, so a typo is
     * an error the user sees instead of a program that silently cannot reach
     * anything. It must be a directory that exists: confining a process to a
     * path that is not there gives it nothing at all.
     */
    char abs_root[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[1], abs_root, sizeof(abs_root))) {
        return 1;
    }

    struct stat rootst;
    if (stat(abs_root, &rootst) != 0 || !S_ISDIR(rootst.st_mode)) {
        espix_eprintf(s, "confine: %s: not a directory\n", abs_root);
        return 1;
    }

    char abs[ESPIX_PATH_MAX];
    if (!espix_cmd_path(s, argv[2], abs, sizeof(abs))) {
        return 1;
    }

    /*
     * The same gates a bare command name gets: naming the file explicitly is
     * not a way around the execute bit, and confinement is not a privilege.
     *
     * A missing file is left to espix_proc_spawn_elf(), which reports it as not
     * found -- answering "permission denied" for a file that is not there would
     * be a worse answer and a false one.
     */
    const int gate = program_gate(s, abs, abs);
    if (gate > 0) {
        return gate;
    }

    /* The program itself: its process takes the root, then becomes it. */
    if (s->exec != NULL) {
        int r = s->exec(s, abs, argc - 2, argv + 2, s->environ);
        if (r == 0) {
            r = espix_proc_set_root(abs_root);
        }
        if (r != 0) {
            espix_eprintf(s, "confine: %s: %s\n", argv[2], strerror(-r));
        }
        return (r == 0) ? 0 : 126;
    }

    /* The app sees argv[0] as its own path, then its own arguments. */
    char *app_argv[ESPIX_ARGS_MAX];
    int   app_argc = 0;

    app_argv[app_argc++] = abs;
    for (int i = 3; i < argc && app_argc < ESPIX_ARGS_MAX; i++) {
        app_argv[app_argc++] = argv[i];
    }

    return run_program(s, abs, app_argc, app_argv, background, abs_root,
                       "confine");
}

/*
 * Resolve a command line whose first word is not a builtin, the way a shell
 * falls through to PATH.
 *
 * A name containing a slash is a path, relative to the session's cwd; anything
 * else is looked for in each directory of PATH in turn, defaulting to /bin when
 * the session has not set one -- which is where this looked unconditionally
 * before there was an environment to hold the alternative.
 *
 * An empty PATH means "nowhere", as sh does, rather than silently meaning /bin:
 * `PATH= hello` should fail, and a user who has emptied it has said something.
 *
 * The two gates it then applies are program_gate() above, shared with
 * `confine` so that naming a file explicitly cannot get past what a bare name
 * has to satisfy.
 */
/*
 * Resolve a command word to an absolute path, the way a shell falls through to
 * PATH, and apply the two gates. Returns 0 when the program may run, -1 when
 * there is no such file (the caller decides what that means), or the status to
 * return for a file that is there but cannot run (already reported).
 *
 * Shared by the exec fallback and timeout, so both answer the same way about
 * what a command word names.
 */
int espix_cmd_program(espix_session_t *s, const char *word, char *abs, size_t len)
{
    if (strchr(word, '/') != NULL) {
        if (!espix_cmd_path(s, word, abs, len)) {
            return -1;
        }
    } else {
        const char *path = espix_env_get(s, "PATH");
        if (path == NULL) {
            path = "/bin";
        }

        /*
         * First hit wins, and "hit" means the file exists -- not that it is
         * runnable. A directory earlier in PATH holding an unreadable program
         * shadows a later one, which is what every shell does and what makes
         * the resulting "Permission denied" the truth rather than a puzzle.
         */
        bool found = false;
        for (const char *p = path; *p != '\0' && !found; ) {
            const char  *sep = strchr(p, ':');
            const size_t seg = (sep != NULL) ? (size_t)(sep - p) : strlen(p);

            if (seg > 0) {
                char dir[ESPIX_PATH_MAX];
                if (seg < sizeof(dir)) {
                    memcpy(dir, p, seg);
                    dir[seg] = '\0';

                    if ((size_t)snprintf(abs, len, "%s/%s", dir, word) < len) {
                        struct stat st;
                        if (stat(abs, &st) == 0) {
                            found = true;
                        }
                    }
                }
            }
            p = (sep != NULL) ? sep + 1 : p + seg;
        }

        if (!found) {
            return -1;
        }
    }

    /* Shown as the user typed it, not as resolved: "hello: Permission denied"
     * is the answer they can act on. */
    const int gate = program_gate(s, abs, word);
    if (gate != 0) {
        return (gate < 0) ? -1 : gate;
    }
    return 0;
}

static int exec_fallback(espix_session_t *s, int argc, char **argv)
{
    char abs[ESPIX_PATH_MAX];

    const int resolved = espix_cmd_program(s, argv[0], abs, sizeof(abs));
    if (resolved < 0) {
        return ESPIX_SHELL_ENOENT;
    }
    if (resolved > 0) {
        return resolved;
    }

    /* The shell stripped the trailing & and recorded the intent. */
    const bool background = s->background;

    /* argv[0] becomes the resolved path, as execve() would leave it. */
    char *app_argv[ESPIX_ARGS_MAX];
    int   app_argc = 0;

    app_argv[app_argc++] = abs;
    for (int i = 1; i < argc && app_argc < ESPIX_ARGS_MAX; i++) {
        app_argv[app_argc++] = argv[i];
    }

    return run_program(s, abs, app_argc, app_argv, background, NULL, "espix");
}


/*
 * timeout <seconds> <program> [args...]
 *
 * Run a program with a time limit: SIGTERM at the limit, SIGKILL a grace later,
 * and 124 as the status, which is what coreutils uses. It is a shell command
 * rather than something an app asks for -- there is no fork, so nothing else
 * could supervise a child -- and it reuses the wait a foreground command
 * already had. Zero seconds means no limit, as coreutils defines it, so a
 * caller can pass a computed timeout without special-casing it.
 */
static int cmd_timeout(espix_session_t *s, int argc, char **argv)
{
    if (argc < 3) {
        espix_eprintf(s, "usage: timeout <seconds> <program> [args...]\n");
        return 125;
    }

    char *end  = NULL;
    long  secs = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || secs < 0) {
        espix_eprintf(s, "timeout: bad seconds '%s'\n", argv[1]);
        return 125;
    }
    if (secs > 86400) {
        secs = 86400;
    }

    char abs[ESPIX_PATH_MAX];
    const int resolved = espix_cmd_program(s, argv[2], abs, sizeof(abs));
    if (resolved < 0) {
        espix_eprintf(s, "timeout: %s: command not found\n", argv[2]);
        return 127;
    }
    if (resolved > 0) {
        return resolved;
    }

    char *app_argv[ESPIX_ARGS_MAX];
    int   app_argc = 0;

    app_argv[app_argc++] = abs;
    for (int i = 3; i < argc && app_argc < ESPIX_ARGS_MAX; i++) {
        app_argv[app_argc++] = argv[i];
    }

    appdata_resolve(s, abs);

    espix_pid_t     pid = ESPIX_PID_NONE;
    const esp_err_t err = espix_proc_spawn_elf(abs, app_argc, app_argv, s, NULL,
                                               true, &pid);
    if (err != ESP_OK) {
        (void)spawn_refused(s, "timeout", abs, err);
        return 126;
    }

    espix_proc_fg_t fg     = { .who = "timeout", .limit_us = (int64_t)secs * 1000000 };
    const int       status = espix_proc_wait_fg(s, pid, &fg);
    if (fg.timed_out) {
        return 124;
    }
    if (status < 0) {
        return 125;
    }
    if (status != 0 && !fg.stopped) {
        espix_shell_say(s, false, "[exit %d]\n", status);
    }
    return status;
}

int espix_cmd_as_process(espix_session_t *s, const char *path, int argc, char **argv)
{
    return run_program(s, path, argc, argv, s->background, NULL, argv[0]);
}

/*
 * strace [-fT] [-o file] <program> [args...]: its own process, marked, becomes the program; so what runs it is its file
 * in /bin, from the shell too.
 */
static int cmd_strace(espix_session_t *s, int argc, char **argv)
{
    if (s->exec == NULL) {
        return espix_cmd_as_process(s, "/bin/strace", argc, argv);
    }

    bool follow = false, timed = false, bad = false;
    char file[ESPIX_PATH_MAX] = "", abs[ESPIX_PATH_MAX];
    int  i = 1;
    for (; i < argc && argv[i][0] == '-' && !bad; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            bad = !espix_cmd_path(s, argv[++i], file, sizeof(file));
            continue;
        }
        const char *o = argv[i] + 1;
        for (; *o == 'f' || *o == 'T'; o++) {
            follow |= *o == 'f';
            timed  |= *o == 'T';
        }
        bad = *o != '\0' || o == argv[i] + 1;
    }
    if (bad || i >= argc) {
        espix_eprintf(s, "usage: strace [-fT] [-o file] <program> [args...]\n");
        return 1;
    }

    const int found = espix_cmd_program(s, argv[i], abs, sizeof(abs));
    if (found != 0) {
        if (found < 0) {
            espix_eprintf(s, "strace: %s: command not found\n", argv[i]);
        }
        return (found < 0) ? 127 : found;
    }
    int r = espix_proc_trace((file[0] != '\0') ? file : NULL, follow, timed);
    if (r != 0) {
        espix_eprintf(s, "strace: %s: %s\n", (file[0] != '\0') ? file : "stderr", strerror(-r));
        return 1;
    }
    r = s->exec(s, abs, argc - i, argv + i, s->environ);
    if (r != 0) {
        espix_eprintf(s, "strace: %s: %s\n", argv[i], strerror(-r));
    }
    return (r == 0) ? 0 : 126;
}

/* type <name>...: what the shell would run for each name. */
static int cmd_type(espix_session_t *s, int argc, char **argv)
{
    int status = 0;

    for (int i = 1; i < argc; i++) {
        const espix_cmd_t *cmd = espix_shell_find(argv[i]);
        char               abs[ESPIX_PATH_MAX];

        if (cmd != NULL && cmd->shell) {
            espix_printf(s, "%s is a shell builtin\n", argv[i]);
        } else if (cmd != NULL && !espix_shell_replaced(cmd)) {
            espix_printf(s, "%s is a command in the kernel (/bin/%s)\n", argv[i], argv[i]);
        } else if (espix_cmd_program(s, argv[i], abs, sizeof(abs)) == 0) {
            espix_printf(s, "%s is %s\n", argv[i], abs);
        } else {
            espix_eprintf(s, "type: %s: not found\n", argv[i]);
            status = 1;
        }
    }
    return status;
}

void espix_cmds_register_exec_fallback(void)
{
    espix_shell_set_exec_fallback(exec_fallback);
}

/* `kill -l`: every signal espix names, four to a row. */
static void kill_list(espix_session_t *s)
{
    int shown = 0;

    for (int sig = 1; sig < NSIG; sig++) {
        const char *name = espix_signal_name(sig);

        if (name == NULL) {
            continue;
        }
        espix_printf(s, "%2d) SIG%-9s", sig, name);

        if (++shown % 4 == 0) {
            espix_printf(s, "\n");
        }
    }
    if (shown % 4 != 0) {
        espix_printf(s, "\n");
    }
}

static espix_job_t *job_pick(espix_session_t *s, const char *arg);

static int cmd_kill(espix_session_t *s, int argc, char **argv)
{
    int sig   = SIGTERM;
    int first = 1;

    if (argc < 2) {
        espix_eprintf(s, "usage: kill [-s] <pid|-pgid|%%job>...\n");
        return 1;
    }

    /* A leading dash selects the signal: -9, -KILL, -SIGKILL all work. */
    if (argv[1][0] == '-' && argv[1][1] != '\0') {
        if (strcmp(argv[1], "-l") == 0) {
            kill_list(s);
            return 0;
        }

        sig = espix_signal_from_name(argv[1] + 1);
        if (sig < 0) {
            espix_eprintf(s, "kill: %s: invalid signal (try kill -l)\n",
                         argv[1] + 1);
            return 1;
        }
        first = 2;
    }

    if (first >= argc) {
        espix_eprintf(s, "usage: kill [-s] <pid|-pgid|%%job>...\n");
        return 1;
    }

    const espix_sigfrom_t from = { .pid = espix_proc_self_pid(), .uid = s->uid };
    int status = 0;

    for (int i = first; i < argc; i++) {
        char *end = NULL;
        long  v;

        /* %N is the shell's Nth job, as `jobs` lists them. */
        if (argv[i][0] == '%') {
            const espix_job_t *const j = job_pick(s, argv[i]);
            if (j == NULL) {
                espix_eprintf(s, "kill: %s: no such job\n", argv[i]);
                status = 1;
                continue;
            }
            v = j->pid;
        } else {
            v = strtol(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0') {
                espix_eprintf(s, "kill: %s: arguments must be process ids or %%jobs\n", argv[i]);
                status = 1;
                continue;
            }
        }

        /* A negative pid is a process group, as on Unix. */
        if (v < 0) {
            const esp_err_t gerr = espix_proc_signal_group_as((espix_pid_t)-v, sig, &from);
            if (gerr != ESP_OK) {
                espix_eprintf(s, "kill: %ld: %s\n", v, (gerr == ESP_ERR_NOT_ALLOWED) ? "Operation not permitted"
                                                                                  : "no such process group");
                status = 1;
            }
            continue;
        }

        const espix_pid_t pid = (espix_pid_t)v;

        /*
         * SIGTERM to a program that leaves it at its default goes through
         * espix_proc_kill(), which asks and then insists: a loop that never calls
         * the kernel has no other way to end. One that catches or ignores it is
         * left to that, as on Linux.
         */
        const bool ends = sig == SIGTERM && espix_proc_signal_ends(pid, sig);
        esp_err_t  err  = espix_proc_signal_as(pid, ends ? 0 : sig, &from);
        if (err == ESP_OK && ends) {
            err = espix_proc_kill(pid);
        }

        if (err == ESP_ERR_NOT_FOUND) {
            espix_eprintf(s, "kill: %d: no such process\n", (int)pid);
            status = 1;
        } else if (err == ESP_ERR_NOT_ALLOWED) {
            espix_eprintf(s, "kill: %d: Operation not permitted\n", (int)pid);
            status = 1;
        } else if (err == ESP_ERR_INVALID_STATE) {
            espix_eprintf(s, "kill: %d: already finished\n", (int)pid);
            status = 1;
        } else if (err == ESP_ERR_TIMEOUT) {
            /* espix's own code: asked, and never deleted from outside. */
            espix_eprintf(s, "kill: %d: asked to stop and still stopping "
                             "(only an app is deleted)\n", (int)pid);
            status = 1;
        } else if (err == ESP_ERR_NOT_SUPPORTED) {
            espix_eprintf(s, "kill: %d: a shell or a kernel thread; it cannot be "
                             "signalled\n", (int)pid);
            status = 1;
        } else if (err != ESP_OK) {
            espix_eprintf(s, "kill: %d: %s\n", (int)pid, esp_err_to_name(err));
            status = 1;
        }
    }

    return status;
}

static int cmd_crash(espix_session_t *s, int argc, char **argv)
{
#if CONFIG_ESPIX_PROC_ABI_WATCHPOINT
    /* `crash abi` stores to the watched ABI table state instead, so the
     * watchpoint can be seen firing rather than assumed to work. */
    if (argc == 2 && strcmp(argv[1], "abi") == 0) {
        espix_printf(s, "storing to the watched ABI state — expect a watchpoint\n");
        espix_klog(ESPIX_KLOG_WARN, "crash", "deliberate watchpoint test");
        espix_proc_abi_watch_selftest();
        espix_printf(s, "no watchpoint fired — it is not armed\n");
        return 1;
    }
#endif
#if CONFIG_ESPIX_HEAP_CHECK_MS > 0
    /* `crash heap` overruns a heap block, so the periodic check can be seen catching one. */
    if (argc == 2 && strcmp(argv[1], "heap") == 0) {
        espix_printf(s, "overrunning a 24-byte block by two bytes — expect a heap report\n");
        espix_klog(ESPIX_KLOG_WARN, "crash", "deliberate heap overrun");
        /* Into its tail canary and no further: past it is the next block's header, which the allocator itself trips on. */
        volatile uint8_t *const b = heap_caps_malloc(24, MALLOC_CAP_SPIRAM);
        for (int i = 0; b != NULL && i < 26; i++) {
            b[i] = (uint8_t)('A' + i);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));    /* the check runs at the lowest priority */
        espix_printf(s, "no report — the check did not run\n");
        return 1;
    }
#endif
    (void)argc;
    (void)argv;

    /*
     * Deliberate null-pointer store, to exercise the fault hook end to end.
     * Kept as a built-in rather than a test app because it must be triggerable
     * before the ELF loader path works.
     */
    espix_printf(s, "storing to address 0 — expect a fault report\n");
    espix_klog(ESPIX_KLOG_WARN, "crash", "deliberate fault requested");

    volatile int *nowhere = NULL;
    *nowhere = 1;

    espix_printf(s, "unreachable\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* jobs, fg, bg                                                        */
/* ------------------------------------------------------------------ */

static bool job_live(const espix_job_t *j)
{
    return j->pid > 0;
}

/* The job arg names -- "%2" by number, or a pid -- or the most recent one for
 * NULL. NULL when there is no such job. */
static espix_job_t *job_pick(espix_session_t *s, const char *arg)
{
    espix_shell_jobs_prune(s);

    if (arg == NULL || arg[0] == '\0') {
        for (int i = ESPIX_SESSION_JOBS - 1; i >= 0; i--) {
            if (job_live(&s->jobs[i])) {
                return &s->jobs[i];
            }
        }
        return NULL;
    }

    char *end = NULL;
    if (arg[0] == '%') {
        const long n = strtol(arg + 1, &end, 10);
        if (end == arg + 1 || *end != '\0' || n <= 0) {
            return NULL;
        }
        long seen = 0;
        for (int i = 0; i < ESPIX_SESSION_JOBS; i++) {
            if (job_live(&s->jobs[i]) && ++seen == n) {
                return &s->jobs[i];
            }
        }
        return NULL;
    }

    const long pid = strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || pid <= 0) {
        return NULL;
    }
    for (int i = 0; i < ESPIX_SESSION_JOBS; i++) {
        if (s->jobs[i].pid == (espix_pid_t)pid) {
            return &s->jobs[i];
        }
    }
    return NULL;
}

/* Returns the job, or NULL with the message already printed. */
static espix_job_t *job_pick_process(espix_session_t *s, const char *who,
                                     const char *arg)
{
    espix_job_t *j = job_pick(s, arg);
    if (j == NULL) {
        espix_eprintf(s, "%s: no such job\n", who);
    }
    return j;
}

static int cmd_jobs(espix_session_t *s, int argc, char **argv)
{
    (void)argc; (void)argv;

    espix_shell_jobs_prune(s);

    int n = 0;
    for (int i = 0; i < ESPIX_SESSION_JOBS; i++) {
        espix_job_t *j = &s->jobs[i];
        if (job_live(j)) {
            espix_printf(s, "[%d] %5d %-4s %s\n", ++n, (int)j->pid,
                         espix_proc_state_str(espix_proc_state_of(j->pid)),
                         j->name);
        }
    }
    if (n == 0) {
        espix_printf(s, "no jobs\n");
    }
    return 0;
}

static int cmd_bg(espix_session_t *s, int argc, char **argv)
{
    espix_job_t *j = job_pick_process(s, "bg", (argc > 1) ? argv[1] : NULL);
    if (j == NULL) {
        return 1;
    }

    const esp_err_t err = espix_proc_signal(j->pid, SIGCONT);
    if (err != ESP_OK) {
        espix_eprintf(s, "bg: %d: %s\n", (int)j->pid, esp_err_to_name(err));
        espix_shell_job_clear(s, (int)(j - s->jobs));
        return 1;
    }
    espix_printf(s, "[%d] resumed\n", (int)j->pid);
    return 0;
}

static int cmd_fg(espix_session_t *s, int argc, char **argv)
{
    espix_job_t *j = job_pick_process(s, "fg", (argc > 1) ? argv[1] : NULL);
    if (j == NULL) {
        return 1;
    }

    const espix_pid_t pid = j->pid;
    const int         slot = (int)(j - s->jobs);

    /* The terminal first, as a shell's tcsetpgrp() before SIGCONT: a reader that wakes sees it is in front. */
    const espix_pid_t pgid = espix_proc_pgid_of(pid);
    espix_proc_set_fg(s, (pgid != ESPIX_PID_NONE) ? pgid : pid);
    (void)espix_proc_signal(pid, SIGCONT);

    /* The foreground wait, so ^C reaches it as it would any job. */
    espix_proc_fg_t fg   = { .who = "fg" };
    const int       code = espix_proc_wait_fg(s, pid, &fg);
    if (fg.stopped) {
        return code;                    /* stopped again: still a job */
    }
    espix_shell_job_clear(s, slot);

    if (code < 0) {
        return 1;
    }
    if (code != 0) {
        espix_shell_say(s, false, "[exit %d]\n", code);
    }
    return code;
}

#define WAIT_POLL_MS 100

/* One pid's end and its status, the job reaped; 128 + SIGINT when the wait is interrupted. */
static int wait_one(espix_session_t *s, espix_pid_t pid, bool *intr)
{
    int code = 0;
    for (;;) {
        const esp_err_t err = espix_proc_wait(pid, &code, 0);
        if (err == ESP_OK) {
            break;
        }
        if (err != ESP_ERR_TIMEOUT) {
            espix_eprintf(s, "wait: pid %d is not a child of this shell\n", (int)pid);
            return 127;
        }
        if (espix_proc_sleep(WAIT_POLL_MS)) {
            *intr = true;
            return 128 + SIGINT;
        }
    }
    for (int i = 0; i < ESPIX_SESSION_JOBS; i++) {
        if (s->jobs[i].pid == pid) {
            espix_shell_job_clear(s, i);
        }
    }
    return code;
}

/* wait: every job, or the ones named, to their end, in the background still; the last one's status. */
static int cmd_wait(espix_session_t *s, int argc, char **argv)
{
    bool intr = false;
    if (argc < 2) {
        espix_shell_jobs_prune(s);
        for (int i = 0; i < ESPIX_SESSION_JOBS && !intr; i++) {
            if (s->jobs[i].pid > 0) {
                (void)wait_one(s, s->jobs[i].pid, &intr);
            }
        }
        return intr ? 128 + SIGINT : 0;
    }
    int code = 0;
    for (int a = 1; a < argc && !intr; a++) {
        espix_pid_t pid;
        if (argv[a][0] == '%') {
            const espix_job_t *const j = job_pick_process(s, "wait", argv[a]);
            if (j == NULL) {
                code = 127;
                continue;
            }
            pid = j->pid;
        } else {
            char *end = NULL;
            const long n = strtol(argv[a], &end, 10);
            if (end == argv[a] || *end != '\0' || n <= 0) {
                espix_eprintf(s, "wait: %s: not a pid or %%job\n", argv[a]);
                return 2;
            }
            pid = (espix_pid_t)n;
        }
        code = wait_one(s, pid, &intr);
    }
    return code;
}

static espix_cmd_t s_run_cmds[] = {
    { .name = "timeout", .fn = cmd_timeout, .shell = true,
      .help = "run a program, ending it if it overruns",
      .usage = "timeout <seconds> <program> [args...]" },
    { .name = "confine", .fn = cmd_confine, .backgrounds = true, .shell = true, .bin = true,
      .help = "run a program that can name nothing outside <dir>",
      .usage = "confine <dir> <path> [args...] [&]" },
    { .name = "strace", .fn = cmd_strace, .backgrounds = true, .shell = true, .bin = true,
      .help = "run a program and write down the system calls it makes",
      .usage = "strace [-fT] [-o file] <program> [args...] [&]" },
    { .name = "type", .fn = cmd_type, .shell = true,
      .help = "say whether a name is a builtin, a command or a program",
      .usage = "type <name>..." },
    { .name = "kill",  .fn = cmd_kill,
      .help = "send a signal to a process",
      .usage = "kill [-SIG|-l] <pid|-pgid|%job>..." },
    { .name = "crash", .fn = cmd_crash,
      .help = "fault on purpose, to test fault reporting",
      .usage = "crash [abi|heap]" },
    { .name = "jobs", .fn = cmd_jobs, .shell = true,
      .help = "list this session's background jobs",
      .usage = "jobs" },
    { .name = "fg", .fn = cmd_fg, .shell = true,
      .help = "resume a background job in the foreground",
      .usage = "fg [%n|pid]" },
    { .name = "bg", .fn = cmd_bg, .shell = true,
      .help = "resume a stopped background job",
      .usage = "bg [%n|pid]" },
    { .name = "wait", .fn = cmd_wait, .shell = true,
      .help = "wait for background jobs to end; the last one's status",
      .usage = "wait [%n|pid]..." },
};

void espix_cmds_register_run(void)
{
    espix_cmds_register_table(s_run_cmds,
                             sizeof(s_run_cmds) / sizeof(s_run_cmds[0]));
}
