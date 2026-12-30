/*
 * Init, pid 1.
 *
 * It sleeps until a child ends, somebody asks for something or a time comes; then
 * it reaps every child that has ended, units' and orphans' alike, and moves each
 * unit on as far as it can go. A request only marks a unit (its job), so all the
 * starting and stopping is done here, and in one place the order is kept: a unit
 * starts after what it is After=, and stops before it.
 *
 * A unit's process is a program, or a command of the kernel's run as a DAEMON
 * (espix_proc_spawn_fn()). It has no terminal: its output goes to the klog, under
 * the unit's name. One that is Type=notify says when it is up, on a socket of the
 * kernel's: that runs on the unit's own task, and leaves init a note to read.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "espix_auth.h"
#include "espix_fault.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_proc.h"
#include "espix_shell.h"
#include "espix_svc.h"
#include "espix_svc_priv.h"
#include "espix_syscall.h"
#include "espix_task.h"

#define TAG "init"

#define SVC_PRIORITY  2
#define SVC_STACK     ESPIX_SIZE(8192, 5120)      /* it copies an image's argv and environment */
#define COMMAND_STACK 8192                        /* a kernel command's that does not say */
#define SVC_WAITERS   8
#define NOTES_MAX     64
#define KILLED_US     1000000LL /* what SIGKILL is given to work */
#define SVC_UNMET     "condition"       /* the result of a start that was skipped, which is no failure */
#define ONLINE        "network-online.target"
#define RUN           "/run/"
#define NOTIFY_SOCKET RUN "systemd/notify"
#define ONLINE_US     30000000LL        /* since boot: a unit after it then starts without a network */

typedef enum { JOB_NONE, JOB_START, JOB_STOP, JOB_RESTART } job_t;

/* A line of output, until its end comes. */
typedef struct {
    size_t n;
    char   text[160];
} line_t;

typedef struct unit {
    struct unit      *next;
    char              name[ESPIX_SVC_NAME_MAX];
    char              tag[ESPIX_SVC_NAME_MAX];  /* the name without its ".service", in the log */
    unit_conf_t       conf;
    bool              found;
    bool              enabled;

    espix_svc_state_t state;
    job_t             job;
    const char       *result;
    char              waiting[ESPIX_SVC_NAME_MAX];      /* what a job waits for, once logged */
    int64_t           since_us;
    int64_t           started_us;       /* its last start, and its last end */
    int64_t           ended_us;
    int64_t           at_us;            /* STARTING, STOPPING: SIGKILL; RESTARTING: the start; a timer: its next */

    espix_pid_t       pid;
    espix_pid_t       control;          /* ExecStop='s */
    bool              killed;
    bool              abandoned;        /* a process of its would not end, and still uses it */
    int               line;             /* which of its commands runs */
    bool              ran;
    int               status;
    uint32_t          restarts;         /* since it was asked for */
    uint32_t          tries;            /* since it last ran for long */
    int64_t           limit_from_us;
    uint32_t          limit_n;

    espix_session_t  *session;
    line_t            out;              /* what one of the kernel's commands prints */
    char             *says;             /* its STATUS=, or NULL */
} unit_t;

static unit_t           *s_units;       /* in order of name */
static SemaphoreHandle_t s_lock;
static TaskHandle_t      s_init;
static TaskHandle_t      s_waiters[SVC_WAITERS];
static bool              s_moved;       /* something changed in this pass */
static bool              s_safe_mode;
static bool              s_leaving;     /* the system is shutting down */
static volatile bool     s_online;      /* an interface has had an address */

/* ---------------------------------------------------------------- output --- */

/* Output comes in pieces, down to a letter at a time: a line of it is logged once it is whole. */
static void line_add(line_t *l, const char *tag, const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (data[i] != '\n') {
            l->text[l->n++] = data[i];
        }
        if (l->n > 0 && (data[i] == '\n' || l->n == sizeof(l->text))) {
            espix_klog(ESPIX_KLOG_INFO, tag, "%.*s", (int)l->n, l->text);
            l->n = 0;
        }
    }
}

static int command_write(espix_session_t *s, const char *data, size_t len)
{
    unit_t *const u = s->transport;
    line_add(&u->out, s->name, data, len);
    return (int)len;
}

/* A program's stdout or stderr. */
typedef struct {
    line_t      line;
    const char *tag;
} log_t;

static int log_write(void *cookie, const char *data, int len)
{
    log_t *const g = cookie;
    line_add(&g->line, g->tag, data, (size_t)len);
    return len;
}

static int log_close(void *cookie)
{
    log_t *const g = cookie;
    line_add(&g->line, g->tag, "\n", 1);
    free(g);
    return 0;
}

static FILE *log_open(espix_session_t *s, espix_stream_t which)
{
    log_t *const g = (which == ESPIX_STREAM_IN) ? NULL : svc_calloc(sizeof(*g));
    if (g == NULL) {
        return NULL;
    }
    g->tag = s->name;
    FILE *const f = funopen(g, NULL, log_write, NULL, log_close);
    if (f == NULL) {
        free(g);
    }
    return f;
}

/* ----------------------------------------------------------------- units --- */

static unit_t *unit_find(const char *name)
{
    unit_t *u = s_units;
    while (u != NULL && strcmp(u->name, name) != 0) {
        u = u->next;
    }
    return u;
}

static bool is_active(const unit_t *u)
{
    return u->state != ESPIX_SVC_INACTIVE && u->state != ESPIX_SVC_FAILED;
}

static void set_state(unit_t *u, espix_svc_state_t state)
{
    u->state    = state;
    u->since_us = esp_timer_get_time();
    s_moved     = true;
}

static void set_job(unit_t *u, job_t job)
{
    u->job        = job;
    u->waiting[0] = '\0';
    s_moved       = true;
}

/* `u` starts after `first`, and stops before it. */
static bool goes_after(const unit_t *u, const unit_t *first)
{
    return u != first && (unit_in_list(u->conf.after, first->name) || unit_in_list(first->conf.before, u->name));
}

/* ----------------------------------------------------------- its commands --- */

typedef struct {
    const espix_cmd_t *cmd;
    espix_session_t   *session;
    int                argc;
    char             **argv;
} command_t;

static int command_main(void *arg)
{
    command_t *const c = arg;
    espix_shell_set_current(c->session);
    const int code = espix_cmd_run(c->cmd, c->session, c->argc, c->argv);
    (void)command_write(c->session, "\n", 1);
    espix_shell_set_current(NULL);
    free(c);
    return code;
}

/* A uid for a DynamicUser= unit, of the range systemd takes them from: its name's own, or the next one free. */
static uint16_t dynamic_uid(const unit_t *u)
{
    enum { FIRST = 61184, COUNT = 65519 - FIRST + 1 };
    uint32_t h = 2166136261u;
    for (const char *p = u->name; *p != '\0'; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    for (;; h++) {
        const uint16_t uid = (uint16_t)(FIRST + h % COUNT);
        const unit_t  *o   = s_units;
        while (o != NULL && (o == u || !is_active(o) || o->session == NULL || o->session->uid != uid)) {
            o = o->next;
        }
        if (o == NULL) {
            return uid;
        }
    }
}

/* StateDirectory= and RuntimeDirectory=: places of the unit's own under `root`, which `var` names to it. */
static esp_err_t dirs_ready(const unit_t *u, espix_session_t *s, const char *names, const char *root, const char *var)
{
    char         all[ESPIX_PATH_MAX] = "", path[ESPIX_PATH_MAX];
    const size_t at = strlcpy(path, root, sizeof(path));

    while (names != NULL && unit_word(&names, path + at, sizeof(path) - at)) {
        struct stat st;
        if (strchr(path + at, '/') != NULL || path[at] == '.' ||
            (mkdir(path, 0755) != 0 && errno != EEXIST) || stat(path, &st) != 0 ||
            ((st.st_uid != s->uid || st.st_gid != s->gid) && espix_fs_chown(path, s->uid, s->gid) != ESP_OK)) {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: cannot make %s", u->name, path);
            return ESP_FAIL;
        }
        strlcat(all, (all[0] != '\0') ? ":" : "", sizeof(all));
        strlcat(all, path, sizeof(all));
    }
    if (all[0] != '\0') {
        (void)espix_env_set(s, var, all, true);
    }
    return ESP_OK;
}

/* What was in RuntimeDirectory= goes with the service. */
static void runtime_gone(const unit_t *u)
{
    const char *names = u->conf.runtime;
    char        path[ESPIX_PATH_MAX] = RUN;
    while (names != NULL && unit_word(&names, path + strlen(RUN), sizeof(path) - strlen(RUN))) {
        if (strchr(path + strlen(RUN), '/') == NULL && path[strlen(RUN)] != '.') {
            espix_fs_remove_tree(path);
        }
    }
}

/* Who the unit runs as, where, and with which environment: read at each start. */
static esp_err_t session_ready(unit_t *u)
{
    if (u->session == NULL && (u->session = svc_calloc(sizeof(*u->session))) == NULL) {
        return ESP_ERR_NO_MEM;
    }
    espix_session_t *const s = u->session;
    const unit_conf_t *const c = &u->conf;

    espix_env_free(s);
    memset(s, 0, sizeof(*s));
    s->name        = u->tag;
    s->open_stream = log_open;
    s->write       = command_write;
    s->transport   = u;
    strlcpy(s->cwd, (c->dir != NULL) ? c->dir : "/", sizeof(s->cwd));
    strlcpy(s->user, "root", sizeof(s->user));
    if (c->user != NULL || c->dynamic) {
        espix_user_t who;
        strlcpy(s->user, (c->user != NULL) ? c->user : u->name, sizeof(s->user));
        if (c->user == NULL) {
            s->user[strcspn(s->user, ".")] = '\0';
        }
        if (espix_auth_lookup(s->user, &who) == ESP_OK) {
            strlcpy(s->home, who.home, sizeof(s->home));
            s->uid = who.uid;
            s->gid = who.gid;
        } else if (c->dynamic) {
            s->uid = s->gid = dynamic_uid(u);
        } else {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: no user %s", u->name, c->user);
            return ESP_ERR_NOT_FOUND;
        }
    }
    s->ngroups = (uint8_t)espix_auth_groups(s->user, s->groups, ESPIX_NGROUPS_MAX);
    if (c->group != NULL && !espix_auth_group_id(c->group, &s->gid)) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: no group %s", u->name, c->group);
        return ESP_ERR_NOT_FOUND;
    }

    espix_env_set_login_defaults(s);
    char line[ESPIX_PATH_MAX];
    for (const char *e = c->env; e != NULL && *e != '\0'; ) {
        const size_t len = strcspn(e, "\n");
        strlcpy(line, e, MIN(len + 1, sizeof(line)));
        char *const eq = strchr(line, '=');
        *eq = '\0';
        (void)espix_env_set(s, line, eq + 1, true);
        e += len + (e[len] == '\n');
    }
    if (c->notify) {
        (void)espix_env_set(s, "NOTIFY_SOCKET", NOTIFY_SOCKET, true);
    }
    (void)mkdir("/var", 0755);
    (void)mkdir("/var/lib", 0755);
    const esp_err_t err = dirs_ready(u, s, c->state, "/var/lib/", "STATE_DIRECTORY");
    return (err == ESP_OK) ? dirs_ready(u, s, c->runtime, RUN, "RUNTIME_DIRECTORY") : err;
}

/* What may stand before a command: '-', its failure does not matter; '!', it starts as root, to become the unit's user itself. */
#define PREFIXES "-!"

static bool command_has(const char *line, char prefix)
{
    return memchr(line, prefix, strspn(line, PREFIXES)) != NULL;
}

static esp_err_t run(unit_t *u, const char *line, espix_pid_t *pid)
{
    char *argv[ESPIX_ARGS_MAX + 1];
    int   argc = 0;

    const bool as_root = command_has(line, '!');
    line += strspn(line, PREFIXES);

    /* The argv's strings follow it, so one free() ends a command's. */
    const size_t     room = strcspn(line, "\n") + ESPIX_ARGS_MAX + sizeof("/bin/");
    command_t *const c    = svc_calloc(sizeof(*c) + sizeof(argv) + room);
    if (c == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char *w   = (char *)c + sizeof(*c) + sizeof(argv);
    char *end = w + room;
    while (argc < ESPIX_ARGS_MAX) {
        const size_t dir = (argc == 0 && line[strspn(line, " \t\"'")] != '/') ? sizeof("/bin/") - 1 : 0;
        memcpy(w, "/bin/", dir);
        if (!unit_word(&line, w + dir, (size_t)(end - w) - dir)) {
            break;
        }
        argv[argc++] = w;
        w += strlen(w) + 1;
    }
    argv[argc] = NULL;

    struct stat        st;
    const espix_cmd_t *cmd = NULL;
    esp_err_t          err = ESP_ERR_NOT_FOUND;
    if (argc == 0 || stat(argv[0], &st) != 0) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: %s: not found", u->name, (argc > 0) ? argv[0] : "no command");
    } else if (espix_fs_is_kernel(&st) && (cmd = espix_shell_find(strrchr(argv[0], '/') + 1)) != NULL) {
        memcpy(c + 1, argv, sizeof(argv));
        *c = (command_t){ .cmd = cmd, .session = u->session, .argc = argc, .argv = (char **)(c + 1) };
        const espix_proc_fn_opts_t opts = {
            .name           = cmd->name,
            .fn             = command_main,
            .arg            = c,
            .kind           = ESPIX_PROC_DAEMON,
            .stack          = (cmd->stack != 0) ? cmd->stack : COMMAND_STACK,
            .priority       = SVC_PRIORITY,
            .core           = 1,
            .internal_stack = cmd->internal_stack,
            .session        = u->session,
        };
        err = espix_proc_spawn_fn(&opts, pid);
        if (err == ESP_OK) {
            return ESP_OK;              /* the command frees c */
        }
    } else {
        /* A program's credentials are the session's at its start. */
        espix_session_t *const s = u->session;
        const uint16_t uid = s->uid, gid = s->gid;
        const uint8_t  n   = s->ngroups;
        if (as_root) {
            s->uid = s->gid = 0;
            s->ngroups = 0;
        }
        err = espix_proc_spawn_elf(argv[0], argc, argv, s, NULL, false, pid);
        s->uid     = uid;
        s->gid     = gid;
        s->ngroups = n;
    }
    if (err != ESP_OK) {
        *pid = ESPIX_PID_NONE;
        espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: cannot start: %s", u->name, esp_err_to_name(err));
    }
    free(c);
    return err;
}

/* The n-th of what a start runs: every ExecStartPre=, then ExecStart=. NULL past the last. */
static const char *command_at(const unit_conf_t *c, int n)
{
    const char *const lists[] = { c->exec_pre, c->exec_start };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        for (const char *p = lists[i]; p != NULL; p = strchr(p, '\n'), p += (p != NULL)) {
            if (n-- == 0) {
                return p;
            }
        }
    }
    return NULL;
}

/* --------------------------------------------------------- moving a unit on --- */

static void ended(unit_t *u, const char *result);

static bool limited(unit_t *u, int64_t now)
{
    if (u->limit_n == 0 || now - u->limit_from_us > u->conf.limit_us) {
        u->limit_from_us = now;
        u->limit_n       = 0;
    }
    return u->conf.limit_burst != 0 && u->limit_n++ >= u->conf.limit_burst;
}

static bool at_last(const unit_t *u)
{
    return command_at(&u->conf, u->line + 1) == NULL;
}

/* Run the command it is at. A service is up with its last one, or when that says so; a oneshot once that has ended. */
static void run_line(unit_t *u)
{
    const esp_err_t err = run(u, command_at(&u->conf, u->line), &u->pid);
    if (err != ESP_OK) {
        /* Only what may pass is tried again. */
        u->tries = (err == ESP_ERR_NO_MEM) ? u->tries : UINT32_MAX;
        ended(u, "resources");
        return;
    }
    set_state(u, (at_last(u) && !u->conf.oneshot && !u->conf.notify) ? ESPIX_SVC_ACTIVE : ESPIX_SVC_STARTING);
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: started, pid %d", u->name, (int)u->pid);
}

static void start(unit_t *u)
{
    const int64_t now = esp_timer_get_time();
    set_job(u, JOB_NONE);
    u->result = "success";
    u->killed = false;
    u->line   = 0;

    if (u->conf.timer) {
        set_state(u, ESPIX_SVC_ACTIVE);
        return;
    }
    if (!unit_condition_met(&u->conf)) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: not started: its ConditionPathExists= is not met", u->name);
        u->result = SVC_UNMET;
        set_state(u, ESPIX_SVC_INACTIVE);
        return;
    }
    if (limited(u, now)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: started too often, leaving it stopped", u->name);
        u->result = "start-limit-hit";
        set_state(u, ESPIX_SVC_FAILED);
        return;
    }
    u->started_us = now;
    u->at_us      = (u->conf.start_us != 0) ? now + u->conf.start_us : INT64_MAX;
    free(u->says);
    u->says = NULL;
    if (command_at(&u->conf, 0) == NULL || session_ready(u) != ESP_OK) {
        if (command_at(&u->conf, 0) == NULL) {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: no ExecStart=", u->name);
        }
        u->result = "resources";
        set_state(u, ESPIX_SVC_FAILED);
        return;
    }
    run_line(u);
}

/* Its processes have ended: down, up without one, or to be started again. */
static void ended(unit_t *u, const char *result)
{
    const unit_conf_t *const c = &u->conf;
    const int64_t now  = esp_timer_get_time();
    const bool    ok   = strcmp(result, "success") == 0;
    const bool    stop = u->state == ESPIX_SVC_STOPPING;

    u->result   = result;
    u->ended_us = now;
    if (!stop && ok && c->remain) {
        set_state(u, ESPIX_SVC_EXITED);
        return;
    }
    /* What it leaves behind goes with it. */
    if (u->session != NULL) {
        (void)espix_proc_hangup(u->session);
    }
    runtime_gone(u);

    const bool again = !stop && !s_leaving && u->tries != UINT32_MAX && u->job == JOB_NONE &&
                       (c->restart == RESTART_ALWAYS || (c->restart == RESTART_ON_SUCCESS && ok) ||
                        (c->restart == RESTART_ON_FAILURE && !ok) ||
                        (c->restart == RESTART_ON_ABNORMAL && (strcmp(result, "signal") == 0 || strcmp(result, "timeout") == 0)));
    if (!again) {
        set_state(u, ok ? ESPIX_SVC_INACTIVE : ESPIX_SVC_FAILED);
        if (u->job == JOB_STOP || u->job == JOB_RESTART) {
            set_job(u, (u->job == JOB_RESTART) ? JOB_START : JOB_NONE);
        }
        return;
    }
    if (now - u->started_us >= c->restart_max_us) {
        u->tries = 0;
    }
    int64_t delay = c->restart_us;
    for (uint32_t i = 0; i < u->tries && delay < c->restart_max_us; i++) {
        delay = MIN(delay * 2, c->restart_max_us);
    }
    u->tries++;
    u->restarts++;
    u->at_us = now + delay;
    set_state(u, ESPIX_SVC_RESTARTING);
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: starting again in %lld ms", u->name, (long long)(delay / 1000));
}

static void stop(unit_t *u)
{
    if (u->job == JOB_STOP) {
        set_job(u, JOB_NONE);
    }
    if (u->conf.timer || u->state == ESPIX_SVC_RESTARTING) {
        u->result = "success";
        set_state(u, ESPIX_SVC_INACTIVE);
        if (u->job == JOB_RESTART) {
            set_job(u, JOB_START);
        }
        return;
    }
    const bool up = u->state != ESPIX_SVC_STARTING;
    set_state(u, ESPIX_SVC_STOPPING);
    u->killed = false;
    u->at_us  = u->since_us + u->conf.stop_us;
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: stopping", u->name);
    if (up && u->conf.exec_stop != NULL && run(u, u->conf.exec_stop, &u->control) == ESP_OK) {
        return;                         /* the process is asked once this has ended */
    }
    if (u->pid == ESPIX_PID_NONE) {
        ended(u, "success");
    } else {
        (void)espix_proc_signal(u->pid, SIGTERM);
    }
}

/* It has not started or stopped in its time. */
static void too_late(unit_t *u, int64_t now)
{
    if (!u->killed) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: did not %s in time, killing it", u->name,
                   (u->state == ESPIX_SVC_STARTING) ? "start" : "stop");
        u->killed = true;
        u->at_us  = now + KILLED_US;
        if (u->control != ESPIX_PID_NONE) {
            (void)espix_proc_signal(u->control, SIGKILL);
        }
        if (u->pid != ESPIX_PID_NONE) {
            (void)espix_proc_signal(u->pid, SIGKILL);
        }
        return;
    }
    espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: still running after SIGKILL, giving up on it", u->name);
    u->pid = u->control = ESPIX_PID_NONE;
    u->abandoned = true;
    u->session   = NULL;                /* that process's now */
    ended(u, "timeout");
}

/* A process of the unit has ended, with waitpid()'s status. */
static void child_ended(unit_t *u, espix_pid_t pid, int st)
{
    if (pid == u->control) {
        u->control = ESPIX_PID_NONE;
        if (u->pid != ESPIX_PID_NONE) {
            (void)espix_proc_signal(u->pid, SIGTERM);
            return;
        }
    } else {
        const char *const line = command_at(&u->conf, u->line);
        const int code = WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
        const int sig  = (code > 128) ? code - 128 : 0;
        /* A service ended by one of these was asked to end, as systemd has it. */
        const bool asked = !u->conf.oneshot && (sig == SIGTERM || sig == SIGINT || sig == SIGHUP || sig == SIGPIPE);
        const bool ok    = asked || (u->conf.success[(code & 255) / 32] & (1u << (code % 32))) != 0 ||
                           (line != NULL && command_has(line, '-'));
        u->pid    = ESPIX_PID_NONE;
        u->ran    = true;
        u->status = st;
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: pid %d exited (%d)", u->name, (int)pid, code);

        if (u->state != ESPIX_SVC_STOPPING) {
            const bool starting = u->state == ESPIX_SVC_STARTING;
            if (ok && starting && !u->killed && !at_last(u)) {
                u->line++;
                run_line(u);
            } else {
                ended(u, u->killed ? "timeout" : (ok && starting && u->conf.notify) ? "protocol" : ok ? "success"
                         : WIFSIGNALED(st) ? "signal" : "exit-code");
            }
            return;
        }
        if (u->control != ESPIX_PID_NONE) {
            return;
        }
    }
    ended(u, u->killed ? "timeout" : "success");
}

/* -------------------------------------------------------------------- jobs --- */

static void ask_start(unit_t *u);

static void ask_start_all(const char *list)
{
    char name[ESPIX_SVC_NAME_MAX];
    while (list != NULL && unit_word(&list, name, sizeof(name))) {
        unit_t *const u = unit_find(name);
        if (u != NULL) {
            ask_start(u);
        }
    }
}

static void ask_start(unit_t *u)
{
    if (u->job == JOB_START || (is_active(u) && u->state != ESPIX_SVC_STOPPING &&
                                u->state != ESPIX_SVC_RESTARTING)) {
        return;
    }
    set_job(u, JOB_START);
    u->restarts = 0;
    u->tries    = 0;
    u->limit_n  = 0;
    ask_start_all(u->conf.requires);
    ask_start_all(u->conf.wants);
}

/* `job` is JOB_STOP or JOB_RESTART. What requires the unit goes with it. */
static void ask_stop(unit_t *u, job_t job)
{
    if (!is_active(u)) {
        set_job(u, JOB_NONE);
        if (job == JOB_RESTART) {
            ask_start(u);
        }
        return;
    }
    if (u->job == job) {
        return;
    }
    set_job(u, job);
    if (job == JOB_RESTART) {
        u->restarts = u->tries = u->limit_n = 0;
    }
    for (unit_t *x = s_units; x != NULL; x = x->next) {
        if (is_active(x) && unit_in_list(x->conf.requires, u->name)) {
            ask_stop(x, job);
        }
    }
}

typedef enum { MAY_GO, MUST_WAIT, CANNOT } ready_t;

static void waits_for(unit_t *u, const char *name)
{
    if (strcmp(u->waiting, name) != 0) {
        strlcpy(u->waiting, name, sizeof(u->waiting));
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: waiting for %s", u->name, name);
    }
}

static ready_t may_start(unit_t *u)
{
    if (is_active(u) && u->state != ESPIX_SVC_RESTARTING) {
        return MUST_WAIT;                       /* it is stopping first */
    }
    if (!s_online && esp_timer_get_time() < ONLINE_US && unit_in_list(u->conf.after, ONLINE)) {
        waits_for(u, ONLINE);
        return MUST_WAIT;
    }
    for (const unit_t *x = s_units; x != NULL; x = x->next) {
        if (goes_after(u, x) && (x->job == JOB_START || x->job == JOB_RESTART || x->state == ESPIX_SVC_STARTING)) {
            waits_for(u, x->name);
            return MUST_WAIT;
        }
    }
    char        name[ESPIX_SVC_NAME_MAX];
    const char *list = u->conf.requires;
    while (list != NULL && unit_word(&list, name, sizeof(name))) {
        if (strstr(name, ".target") != NULL) {
            continue;                           /* espix has none, and boots as if it had */
        }
        const unit_t *const x = unit_find(name);
        if (x == NULL || x->state == ESPIX_SVC_FAILED || (!is_active(x) && x->job == JOB_NONE && !x->ran &&
                                                            strcmp(x->result, SVC_UNMET) != 0)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: not started, as it requires %s, which %s", u->name, name,
                       (x == NULL) ? "is not a unit" : "failed");
            return CANNOT;
        }
    }
    return MAY_GO;
}

static ready_t may_stop(unit_t *u)
{
    if (u->state == ESPIX_SVC_STOPPING) {
        return MUST_WAIT;
    }
    for (const unit_t *x = s_units; x != NULL; x = x->next) {
        if (goes_after(x, u) && is_active(x) &&
            (x->job == JOB_STOP || x->job == JOB_RESTART || x->state == ESPIX_SVC_STOPPING)) {
            return MUST_WAIT;
        }
    }
    return MAY_GO;
}

/* A timer's next start: from the boot until it has started its unit, then from that. */
static int64_t timer_next(const unit_t *t, const unit_t *u)
{
    int64_t next = INT64_MAX;
    if (t->conf.on_boot_us != 0 && u->started_us == 0) {
        next = t->conf.on_boot_us;
    }
    if (t->conf.on_active_us != 0 && u->started_us != 0) {
        next = MIN(next, u->started_us + t->conf.on_active_us);
    }
    if (t->conf.on_inactive_us != 0 && u->ended_us != 0 && !is_active(u)) {
        next = MIN(next, u->ended_us + t->conf.on_inactive_us);
    }
    return next;
}

static unit_t *timer_unit(const unit_t *t)
{
    char name[ESPIX_SVC_NAME_MAX + 8];
    snprintf(name, sizeof(name), "%s.service", t->tag);
    return unit_find((t->conf.timer_unit != NULL) ? t->conf.timer_unit : name);
}

/* What is due for one unit; when it next wants looking at. */
static int64_t step(unit_t *u, int64_t now)
{
    if (u->job == JOB_START) {
        const ready_t r = may_start(u);
        if (r == MAY_GO) {
            start(u);
        } else if (r == CANNOT) {
            set_job(u, JOB_NONE);
            u->result = "dependency";
            set_state(u, ESPIX_SVC_FAILED);
        } else if (strcmp(u->waiting, ONLINE) == 0) {
            return ONLINE_US;
        }
    } else if (u->job != JOB_NONE && may_stop(u) == MAY_GO) {
        stop(u);
    }

    if (u->state == ESPIX_SVC_STARTING || u->state == ESPIX_SVC_STOPPING) {
        if (now >= u->at_us) {
            too_late(u, now);
        }
        return u->at_us;
    } else if (u->state == ESPIX_SVC_RESTARTING) {
        if (now < u->at_us) {
            return u->at_us;
        }
        if (u->job == JOB_NONE) {
            start(u);
        }
    } else if (u->conf.timer && u->state == ESPIX_SVC_ACTIVE) {
        unit_t *const x = timer_unit(u);
        u->at_us = (x != NULL && !is_active(x) && x->job == JOB_NONE) ? timer_next(u, x) : INT64_MAX;
        if (u->at_us > now) {
            return u->at_us;
        }
        ask_start(x);
    }
    return INT64_MAX;
}

/* Units that wait only for each other: the first goes ahead. */
static void break_cycle(void)
{
    unit_t *first = NULL;
    for (unit_t *u = s_units; u != NULL; u = u->next) {
        if (u->state == ESPIX_SVC_STARTING || u->state == ESPIX_SVC_STOPPING) {
            return;                             /* something is still to end */
        }
        if (strcmp(u->waiting, ONLINE) == 0) {
            return;
        }
        first = (first == NULL && u->job != JOB_NONE) ? u : first;
    }
    if (first != NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: waits for itself, going ahead", first->name);
        if (first->job == JOB_START) {
            start(first);
        } else {
            stop(first);
        }
    }
}

static void init_wake(void)
{
    if (s_init != NULL) {
        (void)xTaskNotifyGiveIndexed(s_init, ESPIX_NOTIFY_SIG_IDX);
    }
}

/* ---------------------------------------------------------- what a unit says --- */

typedef struct note {
    struct note           *next;
    espix_pid_t            pid;
    const espix_session_t *session;     /* only to compare */
    char                   text[];
} note_t;

static note_t      *s_notes, **s_notes_end = &s_notes;
static int          s_notes_n;
static portMUX_TYPE s_notes_lock = portMUX_INITIALIZER_UNLOCKED;

/* sd_notify(), on the task that calls it. Without init's lock, which it may hold while it waits for that task to end. */
static void notified(char *text, size_t len, const struct espix_ucred *who)
{
    note_t *const n = svc_calloc(sizeof(*n) + len + 1);
    if (n == NULL) {
        return;
    }
    n->pid     = who->pid;
    n->session = espix_shell_current();
    memcpy(n->text, text, len);

    portENTER_CRITICAL(&s_notes_lock);
    const bool room = s_notes_n < NOTES_MAX;
    if (room) {
        s_notes_n++;
        *s_notes_end = n;
        s_notes_end  = &n->next;
    }
    portEXIT_CRITICAL(&s_notes_lock);
    if (!room) {
        free(n);
    }
    init_wake();
}

/* A line for each thing said. */
static void read_note(note_t *n)
{
    char   *text = n->text;
    unit_t *u    = s_units;
    while (u != NULL && (!u->conf.notify || u->pid == ESPIX_PID_NONE ||
                         (u->pid != n->pid && !(u->conf.notify_all && u->session == n->session)))) {
        u = u->next;
    }
    for (char *line; u != NULL && (line = strsep(&text, "\n")) != NULL; ) {
        if (strcmp(line, "READY=1") == 0 && u->state == ESPIX_SVC_STARTING && at_last(u) && !u->killed) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s: is up", u->name);
            set_state(u, ESPIX_SVC_ACTIVE);
        } else if (strncmp(line, "STATUS=", 7) == 0) {
            char *const says = svc_calloc(strlen(line + 7) + 1);
            if (says != NULL) {
                free(u->says);
                u->says = strcpy(says, line + 7);
            }
        }
    }
}

static void read_notes(void)
{
    portENTER_CRITICAL(&s_notes_lock);
    note_t *n = s_notes;
    s_notes     = NULL;
    s_notes_end = &s_notes;
    s_notes_n   = 0;
    portEXIT_CRITICAL(&s_notes_lock);
    while (n != NULL) {
        note_t *const next = n->next;
        read_note(n);
        free(n);
        n = next;
    }
}

/* ----------------------------------------------------------------- the task --- */

static void reap(void)
{
    int         st = 0;
    espix_pid_t pid;
    while ((pid = espix_proc_waitpid(-1, &st, WNOHANG)) > 0) {
        unit_t *u = s_units;
        while (u != NULL && u->pid != pid && u->control != pid) {
            u = u->next;
        }
        if (u != NULL) {
            child_ended(u, pid, st);
        } else {
            espix_klog(ESPIX_KLOG_INFO, TAG, "pid %d exited (%d), reaped by init", (int)pid,
                       WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st));
        }
    }
    /* One whose status the short log of finished processes let go before this pass. */
    for (unit_t *u = s_units; u != NULL; u = u->next) {
        espix_pid_t *const which[] = { &u->control, &u->pid };
        for (int i = 0; i < 2; i++) {
            int code = 0;
            if (*which[i] != ESPIX_PID_NONE && espix_proc_wait(*which[i], &code, 0) == ESP_ERR_NOT_FOUND) {
                child_ended(u, *which[i], 0xff << 8);
            }
        }
    }
}

/* Have the calling task told of every change. Its slot, or -1 with none left. Under the lock. */
static int waiter_add(void)
{
    for (int i = 0; i < SVC_WAITERS; i++) {
        if (s_waiters[i] == NULL) {
            s_waiters[i] = xTaskGetCurrentTaskHandle();
            return i;
        }
    }
    return -1;
}

/* Until something changes, or the time is up; one with no slot looks again soon. */
static void waiter_sleep(int slot, TickType_t ticks)
{
    (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, (slot >= 0) ? ticks : pdMS_TO_TICKS(100));
}

static void tell_waiters(void)
{
    for (int i = 0; i < SVC_WAITERS; i++) {
        if (s_waiters[i] != NULL) {
            (void)xTaskNotifyGiveIndexed(s_waiters[i], ESPIX_NOTIFY_SIG_IDX);
        }
    }
}

static int init_main(void *arg)
{
    (void)arg;
    s_init = xTaskGetCurrentTaskHandle();

    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        read_notes();           /* what one said before it ended */
        reap();
        int64_t wake, now;
        bool    any = s_moved;
        do {
            do {
                s_moved = false;
                wake    = INT64_MAX;
                now     = esp_timer_get_time();
                for (unit_t *u = s_units; u != NULL; u = u->next) {
                    wake = MIN(wake, step(u, now));
                }
                any = any || s_moved;
            } while (s_moved);
            break_cycle();
        } while (s_moved);
        if (any) {
            tell_waiters();
        }
        xSemaphoreGive(s_lock);

        /* An hour at most, which pdMS_TO_TICKS() can take without overflowing. */
        const TickType_t ticks = (wake == INT64_MAX) ? portMAX_DELAY
                               : pdMS_TO_TICKS(MIN(MAX(wake - now, 0) / 1000, 3600000)) + 1;
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, ticks);
    }
    return 0;
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP) {
        s_online = true;
        init_wake();
    }
}

/* ----------------------------------------------------------------- loading --- */

static unit_t *unit_add(const char *name)
{
    unit_t *const u = svc_calloc(sizeof(*u));
    if (u == NULL) {
        return NULL;
    }
    strlcpy(u->name, name, sizeof(u->name));
    strlcpy(u->tag, name, sizeof(u->tag));
    *strrchr(u->tag, '.') = '\0';
    u->result  = "success";
    u->pid     = ESPIX_PID_NONE;
    u->control = ESPIX_PID_NONE;
    unit_t **at = &s_units;
    while (*at != NULL && strcmp((*at)->name, name) < 0) {
        at = &(*at)->next;
    }
    u->next = *at;
    *at     = u;
    return u;
}

/* Read every unit's file. One whose file has gone stays until it has stopped. Under the lock. */
static void units_load(void)
{
    for (unit_t *u = s_units; u != NULL; u = u->next) {
        u->found = false;
    }
    char *const names = unit_names();
    for (const char *n = names; n != NULL && *n != '\0'; n += strlen(n) + 1) {
        unit_conf_t conf;
        if (!unit_conf_load(n, &conf)) {
            continue;
        }
        unit_t *u = unit_find(n);
        if (u == NULL && (u = unit_add(n)) == NULL) {
            unit_conf_free(&conf);
            break;
        }
        unit_conf_free(&u->conf);
        u->conf    = conf;
        u->found   = true;
        u->enabled = unit_enabled(n);
    }
    free(names);

    for (unit_t **at = &s_units; *at != NULL; ) {
        unit_t *const u = *at;
        if (u->found || is_active(u) || u->abandoned) {
            at = &u->next;
            continue;
        }
        *at = u->next;
        unit_conf_free(&u->conf);
        free(u->says);
        if (u->session != NULL) {
            espix_env_free(u->session);
            free(u->session);
        }
        free(u);
    }
}

static void start_enabled(void)
{
    if (espix_fs_root_state() == ESPIX_FS_ROOT_ABSENT) {
        return;                         /* not even sshd: no account file guards it */
    }
    for (unit_t *u = s_units; u != NULL; u = u->next) {
        if (u->enabled && (!s_safe_mode || strcmp(u->name, "sshd.service") == 0)) {
            ask_start(u);
        }
    }
}

/*
 * The shutdown's first step: every unit stops, in order, each with the time its
 * TimeoutStopSec= gives it.
 */
static void leave(int64_t deadline_us)
{
    (void)deadline_us;
    int64_t last = esp_timer_get_time();        /* by when they have, however long each takes */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const int slot = waiter_add();
    s_leaving = true;
    for (unit_t *u = s_units; u != NULL; u = u->next) {
        if (is_active(u)) {
            last += u->conf.stop_us + 2 * KILLED_US;
        }
        ask_stop(u, JOB_STOP);
    }
    xSemaphoreGive(s_lock);
    init_wake();

    for (;;) {
        bool up = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (const unit_t *u = s_units; u != NULL; u = u->next) {
            up = up || is_active(u);
        }
        xSemaphoreGive(s_lock);
        const int64_t left = last - esp_timer_get_time();
        if (!up || left <= 0) {
            return;                             /* the slot is not worth giving back */
        }
        waiter_sleep(slot, pdMS_TO_TICKS(MIN(left / 1000, 3600000)) + 1);
    }
}

/* ------------------------------------------------------------------ public --- */

esp_err_t espix_svc_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    unit_files_init();

    /* A core dump says the last boot faulted, and so does the reset's reason when no dump could be written. */
    espix_coredump_info_t dump;
    const bool have_dump = espix_fault_coredump_status(&dump) == ESP_OK && dump.present;
    const esp_reset_reason_t why = esp_reset_reason();
    const bool crashed = why == ESP_RST_PANIC || why == ESP_RST_TASK_WDT || why == ESP_RST_INT_WDT ||
                         why == ESP_RST_WDT;

    units_load();
    if (espix_fs_root_state() == ESPIX_FS_ROOT_ABSENT) {
        s_safe_mode = true;
        espix_klog(ESPIX_KLOG_WARN, TAG, "emergency mode: no rootfs; nothing is started, sshd included");
    } else {
        s_safe_mode = have_dump || crashed;
        if (s_safe_mode) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "safe mode: %s; only sshd is started",
                       have_dump ? "a core dump is stored" : "the last boot panicked");
        }
        start_enabled();
    }
    (void)espix_shutdown_add(ESPIX_SHUTDOWN_SERVICES, leave, "services");
    (void)espix_proc_serve_unix(NOTIFY_SOCKET, notified);
    (void)esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, NULL);

    const espix_proc_fn_opts_t opts = {
        .name     = "init",
        .fn       = init_main,
        .kind     = ESPIX_PROC_KTHREAD,
        .stack    = SVC_STACK,
        .priority = SVC_PRIORITY,
        .core     = 1,          /* spawning copies with the S31's vector unit, which only core 1 has */
        .init     = true,
    };
    return espix_proc_spawn_fn(&opts, NULL);
}

static void info_fill(const unit_t *u, espix_svc_info_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, u->name, sizeof(out->name));
    strlcpy(out->description, (u->conf.description != NULL) ? u->conf.description : u->name,
            sizeof(out->description));
    strlcpy(out->waiting, u->waiting, sizeof(out->waiting));
    strlcpy(out->says, (u->says != NULL) ? u->says : "", sizeof(out->says));
    out->found    = u->found;
    out->timer    = u->conf.timer;
    out->etc      = u->conf.etc;
    out->install  = u->conf.install;
    out->enabled  = u->enabled;
    out->state    = u->state;
    out->queued   = u->job == JOB_START;
    out->result   = u->result;
    out->since_us = u->since_us;
    out->pid      = u->pid;
    out->ran      = u->ran;
    out->status   = u->status;
    out->restarts = u->restarts;
    if (u->conf.timer) {
        const unit_t *const x = timer_unit(u);
        strlcpy(out->triggers, (x != NULL) ? x->name : "", sizeof(out->triggers));
        out->next_us = (u->state == ESPIX_SVC_ACTIVE && u->at_us != INT64_MAX) ? u->at_us : 0;
    }
}

bool espix_svc_info(int index, espix_svc_info_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const unit_t *u = s_units;
    while (u != NULL && index-- > 0) {
        u = u->next;
    }
    if (u != NULL) {
        info_fill(u, out);
    }
    xSemaphoreGive(s_lock);
    return u != NULL;
}

bool espix_svc_find(const char *name, espix_svc_info_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const unit_t *const u = unit_find(name);
    if (u != NULL) {
        info_fill(u, out);
    }
    xSemaphoreGive(s_lock);
    return u != NULL;
}

static esp_err_t ask(const char *name, job_t job)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unit_t *const u = unit_find(name);
    if (u != NULL && job == JOB_START) {
        ask_start(u);
    } else if (u != NULL) {
        ask_stop(u, job);
    }
    xSemaphoreGive(s_lock);
    init_wake();
    return (u != NULL) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t espix_svc_start(const char *name)   { return ask(name, JOB_START); }
esp_err_t espix_svc_stop(const char *name)    { return ask(name, JOB_STOP); }
esp_err_t espix_svc_restart(const char *name) { return ask(name, JOB_RESTART); }

bool espix_svc_wait(const char *name, espix_svc_info_t *out)
{
    int  slot = -1;
    bool done = false;
    while (!done) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        slot = (slot < 0) ? waiter_add() : slot;
        const unit_t *const u = unit_find(name);
        done = u == NULL || (u->job == JOB_NONE && u->state != ESPIX_SVC_STARTING && u->state != ESPIX_SVC_STOPPING);
        if (u != NULL) {
            info_fill(u, out);
        }
        xSemaphoreGive(s_lock);
        if (done || espix_sigcheck_io()) {
            break;
        }
        waiter_sleep(slot, portMAX_DELAY);
    }
    if (slot >= 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_waiters[slot] = NULL;
        xSemaphoreGive(s_lock);
    }
    return done;
}

esp_err_t espix_svc_enable(const char *name, bool on)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unit_t   *const u   = unit_find(name);
    esp_err_t       err = ESP_ERR_NOT_FOUND;
    if (u != NULL) {
        err = (u->conf.install || !on) ? unit_enable(name, on) : ESP_ERR_NOT_SUPPORTED;
        u->enabled = unit_enabled(name);
    }
    xSemaphoreGive(s_lock);
    return err;
}

void espix_svc_reload(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    units_load();
    xSemaphoreGive(s_lock);
    init_wake();
}

bool espix_svc_safe_mode(void)
{
    return s_safe_mode;
}

void espix_svc_default(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_safe_mode = false;
    start_enabled();
    xSemaphoreGive(s_lock);
    init_wake();
}
