/*
 * A program that is a function of the kernel: one of espix's commands, started by its path in /bin.
 *
 * It is a process like any other -- the caller's descriptors 0-2, directory, environment, identity and
 * terminal -- with nothing to load. What it is not is an app: it runs in the kernel and takes kernel locks,
 * so it is a BUILTIN, which a signal asks to stop rather than deletes. The commands are written against a
 * shell's session, so it gets one of its own, made of the process.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "espix_auth.h"
#include "espix_fs.h"
#include "espix_mem.h"
#include "espix_posix.h"
#include "espix_proc_priv.h"
#include "espix_shell.h"
#include "espix_tty.h"
#include "umode_sys.h"

typedef struct {
    espix_session_t    s;       /* first: the hooks below are given its address */
    espix_proc_slot_t *slot;
    espix_um_thread_t *t;       /* the process's descriptors */
} kcmd_t;

static int fd_write(kcmd_t *k, int fd, const char *data, size_t len)
{
    size_t done = 0;
    while (done < len) {
        const int32_t n = espix_posix_rw(k->t, fd, (void *)(uintptr_t)(data + done), len - done, true);
        if (n <= 0) {
            errno = (n < 0) ? -n : EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return (int)len;
}

static int kcmd_write(espix_session_t *s, const char *data, size_t len)
{
    return fd_write((kcmd_t *)s, 1, data, len);
}

static int kcmd_write_err(espix_session_t *s, const char *data, size_t len)
{
    return fd_write((kcmd_t *)s, 2, data, len);
}

/* A line of descriptor 0, without its newline, as read(1) takes one: a byte at a time, so what follows it stays. */
static int kcmd_read_line(espix_session_t *s, const char *prompt, char *buf, size_t len)
{
    kcmd_t *const k = (kcmd_t *)s;
    size_t n = 0;
    if (prompt != NULL && prompt[0] != '\0') {
        (void)kcmd_write_err(s, prompt, strlen(prompt));
    }
    for (;;) {
        char c;
        const int32_t got = espix_posix_rw(k->t, 0, &c, 1, false);
        if (got <= 0 && n == 0) {
            return -1;
        }
        if (got <= 0 || c == '\n') {
            break;
        }
        if (n + 1 < len) {
            buf[n++] = c;
        }
    }
    buf[n] = '\0';
    return (int)n;
}

static int stdin_read(void *cookie, char *buf, int len)
{
    const int32_t n = (len > 0) ? espix_posix_rw(((kcmd_t *)cookie)->t, 0, buf, (size_t)len, false) : 0;
    return (n < 0) ? (errno = (int)-n, -1) : (int)n;
}

static FILE *kcmd_open_stream(espix_session_t *s, espix_stream_t which)
{
    if (which != ESPIX_STREAM_IN) {
        return NULL;
    }
    FILE *const f = funopen(s, stdin_read, NULL, NULL, NULL);
    if (f != NULL) {
        setvbuf(f, NULL, espix_tty_is_pipe(s->tty) || s->tty == NULL ? _IOFBF : _IONBF, 0);
    }
    return f;
}

static void kcmd_term_size(espix_session_t *s, int *cols, int *rows)
{
    espix_tty_get_winsize(s->tty, cols, rows);
}

/* The process takes the command's identity and a new program, which proc_task() starts once the command returns 0. */
static int kcmd_exec(espix_session_t *s, const char *path, int argc, char *const argv[], char *const envp[])
{
    espix_proc_slot_t *const slot = ((kcmd_t *)s)->slot;
    espix_prog_t *g = NULL;
    int r = espix_prog_find(path, argc, argv, &g);
    if (r != 0) {
        return r;
    }
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->info.uid     = s->uid;
    slot->info.gid     = s->gid;
    slot->info.ngroups = s->ngroups;
    memcpy(slot->info.groups, s->groups, sizeof(slot->info.groups));
    xSemaphoreGive(g_espix_proc_lock);

    r = espix_proc_exec_commit(slot, g, envp);
    espix_prog_free(g);
    slot->app->exec_next = (r == 0);
    return r;
}

/* The terminal behind descriptor fd, or NULL. */
static espix_tty_t *fd_tty(const kcmd_t *k, int fd)
{
    const espix_um_fd_t *const e = &k->t->proc->fds[fd];
    espix_tty_t *const t = (e->kind == ESPIX_UM_FD_STD) ? um_fd_tty(k->slot, e) : NULL;
    return (t != NULL && !espix_tty_is_pipe(t)) ? t : NULL;
}

static void session_fill(kcmd_t *k)
{
    espix_proc_slot_t *const slot = k->slot;
    const espix_session_t *const from = slot->info.session;
    espix_session_t *const s = &k->s;

    s->name    = (from != NULL && from->name != NULL) ? from->name : "none";
    s->uid     = slot->info.uid;
    s->gid     = slot->info.gid;
    s->ngroups = slot->info.ngroups;
    memcpy(s->groups, slot->info.groups, sizeof(s->groups));
    if (!espix_auth_name_for_uid(s->uid, s->user, sizeof(s->user))) {
        s->user[0] = '\0';
    }
    strlcpy(s->cwd, (slot->app->cwd[0] != '\0') ? slot->app->cwd : "/", sizeof(s->cwd));

    static char *k_none[] = { NULL };
    s->environ = (slot->app->envp != NULL) ? slot->app->envp : k_none;
    const char *const home = espix_env_get(s, "HOME");
    const char *const term = espix_env_get(s, "TERM");
    strlcpy(s->home, (home != NULL && strcmp(home, "/") != 0) ? home : "", sizeof(s->home));

    s->tty         = fd_tty(k, 0);
    s->write       = kcmd_write;
    s->write_err   = kcmd_write_err;
    s->read_line   = kcmd_read_line;
    s->open_stream = kcmd_open_stream;
    s->exec        = kcmd_exec;
    s->pid         = slot->info.pid;
    s->term_size   = (s->tty != NULL) ? kcmd_term_size : NULL;
    /* Colour for a terminal that has it, and not into a shell's redirect, which descriptor 1 leads to as well. */
    s->ansi        = fd_tty(k, 1) != NULL && !(slot->foreground && from != NULL && from->redirect != NULL) &&
                     term != NULL && strcmp(term, "dumb") != 0;
}

static void set_kind(espix_proc_slot_t *slot, espix_proc_kind_t kind)
{
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->info.kind = kind;
    if (kind == ESPIX_PROC_APP) {
        slot->loading = true;
    }
    xSemaphoreGive(g_espix_proc_lock);
}

int espix_kcmd_run(espix_proc_slot_t *slot)
{
    /* While it is an app still: that is what makes a descriptor table for one that has none. */
    espix_um_thread_t *t = espix_posix_thread_of(slot);
    if (t == NULL) {
        t = espix_posix_self();
    }
    kcmd_t *const k = (t != NULL) ? espix_any_calloc(1, sizeof(*k)) : NULL;
    if (k == NULL) {
        espix_eprintf(slot->info.session, "espix: %s: out of memory\n", slot->app->path);
        return 126;
    }
    k->slot = slot;
    k->t    = t;

    set_kind(slot, ESPIX_PROC_BUILTIN);
    int status = 128 + SIGKILL;
    if (espix_proc_loaded()) {
        session_fill(k);
        espix_shell_set_current(&k->s);
        status = espix_cmd_run(slot->app->cmd, &k->s, slot->app->argc, slot->app->argv);
        espix_shell_set_current(slot->info.session);
    }
    /* A command that failed after asking for an exec -- confine without its root -- does not get it. */
    if (status != 0) {
        slot->app->exec_next = false;
    }
    free(k);
    /* Ended by a signal it was asked to stop by, as a process a signal ends reports it. */
    if (slot->stop_requested) {
        slot->app->exec_next = false;
        status = 128 + ((slot->stop_sig != 0) ? slot->stop_sig : SIGKILL);
        slot->term_sig = (uint8_t)((slot->stop_sig != 0) ? slot->stop_sig : SIGKILL);
    }
    if (slot->app->exec_next) {
        set_kind(slot, ESPIX_PROC_APP);
    }
    return status;
}
