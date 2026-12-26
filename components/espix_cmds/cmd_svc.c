/*
 * systemctl: what init runs, in systemd's words. service is its short form, with
 * Linux's order of arguments: service sshd restart.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/wait.h>
#include <time.h>

#include "esp_timer.h"

#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_svc.h"

#define USAGE \
    "usage: systemctl [list-units [--all]] | list-unit-files | list-timers\n" \
    "       systemctl start|stop|restart|status|cat|is-active|is-enabled <unit>...\n" \
    "       systemctl enable|disable [--now] <unit>...\n" \
    "       systemctl daemon-reload | default\n"

/* systemctl's exit statuses. */
#define EXIT_INACTIVE  3
#define EXIT_NO_UNIT   4
#define EXIT_NOT_FOUND 5

/* Asked to start, and not begun: something it comes after is still starting. */
static bool is_queued(const espix_svc_info_t *u)
{
    return u->queued && (u->state == ESPIX_SVC_INACTIVE || u->state == ESPIX_SVC_FAILED);
}

static const char *active_of(const espix_svc_info_t *u)
{
    static const char *const names[] = {
        [ESPIX_SVC_INACTIVE] = "inactive", [ESPIX_SVC_STARTING] = "activating", [ESPIX_SVC_ACTIVE] = "active",
        [ESPIX_SVC_EXITED] = "active", [ESPIX_SVC_STOPPING] = "deactivating",
        [ESPIX_SVC_RESTARTING] = "activating", [ESPIX_SVC_FAILED] = "failed",
    };
    return is_queued(u) ? "activating" : names[u->state];
}

static const char *sub_of(const espix_svc_info_t *u)
{
    static const char *const names[] = {
        [ESPIX_SVC_INACTIVE] = "dead", [ESPIX_SVC_STARTING] = "start", [ESPIX_SVC_ACTIVE] = "running",
        [ESPIX_SVC_EXITED] = "exited", [ESPIX_SVC_STOPPING] = "stop",
        [ESPIX_SVC_RESTARTING] = "auto-restart", [ESPIX_SVC_FAILED] = "failed",
    };
    return ((u->timer && u->state == ESPIX_SVC_ACTIVE) || is_queued(u)) ? "waiting" : names[u->state];
}

static const char *enabled_of(const espix_svc_info_t *u)
{
    return u->enabled ? "enabled" : u->install ? "disabled" : "static";
}

static const char *file_of(const espix_svc_info_t *u, char *path, size_t len)
{
    snprintf(path, len, "%s/systemd/system/%s", u->etc ? "/etc" : "/lib", u->name);
    return path;
}

static bool may_change(espix_session_t *s, const char *verb, const char *what)
{
    if (s != NULL && s->uid != 0) {
        espix_eprintf(s, "Failed to %s%s%s: Access denied; only root may\n", verb, (what[0] != '\0') ? " " : "", what);
        return false;
    }
    return true;
}

static void safe_mode_note(espix_session_t *s)
{
    if (espix_fs_root_state() == ESPIX_FS_ROOT_ABSENT) {
        espix_printf(s, "Emergency mode: no rootfs, and nothing is started; see dmesg.\n\n");
    } else if (espix_svc_safe_mode()) {
        espix_printf(s, "Safe mode: the last boot crashed, and only sshd was started.\n"
                        "'coredump erase' and 'systemctl default' start the rest.\n\n");
    }
}

/* ------------------------------------------------------------------- lists --- */

static int list_units(espix_session_t *s, bool all)
{
    espix_svc_info_t u;
    int              name_w = 4, shown = 0;

    for (int i = 0; espix_svc_info(i, &u); i++) {
        name_w = MAX(name_w, (int)strlen(u.name));
    }
    safe_mode_note(s);
    espix_printf(s, "  %-*s LOAD      ACTIVE       SUB          DESCRIPTION\n", name_w, "UNIT");
    for (int i = 0; espix_svc_info(i, &u); i++) {
        if (!all && u.state == ESPIX_SVC_INACTIVE && !u.queued) {
            continue;
        }
        espix_printf(s, "%c %-*s %-9s %-12s %-12s %s\n", (u.state == ESPIX_SVC_FAILED) ? '*' : ' ', name_w, u.name,
                     u.found ? "loaded" : "not-found", active_of(&u), sub_of(&u), u.description);
        shown++;
    }
    espix_printf(s, "\n%d units listed.%s\n", shown, all ? "" : " Pass --all to see inactive ones too.");
    return 0;
}

static int list_files(espix_session_t *s)
{
    espix_svc_info_t u;
    char             path[96];
    espix_printf(s, "%-52s STATE\n", "UNIT FILE");
    for (int i = 0; espix_svc_info(i, &u); i++) {
        if (u.found) {
            espix_printf(s, "%-52s %s\n", file_of(&u, path, sizeof(path)), enabled_of(&u));
        }
    }
    return 0;
}

/* "5h 59min", "42s". */
static void span_str(char *out, size_t len, int64_t us)
{
    const long secs = (long)(us / 1000000);
    if (secs < 60) {
        snprintf(out, len, "%lds", secs);
    } else if (secs < 3600) {
        snprintf(out, len, "%ldmin", secs / 60);
    } else if (secs < 86400) {
        snprintf(out, len, "%ldh %ldmin", secs / 3600, (secs % 3600) / 60);
    } else {
        snprintf(out, len, "%ldd %ldh", secs / 86400, (secs % 86400) / 3600);
    }
}

static int list_timers(espix_session_t *s)
{
    espix_svc_info_t u;
    espix_printf(s, "%-14s %-32s ACTIVATES\n", "LEFT", "UNIT");
    for (int i = 0; espix_svc_info(i, &u); i++) {
        if (u.timer && u.state == ESPIX_SVC_ACTIVE) {
            char left[24] = "-";
            if (u.next_us != 0) {
                span_str(left, sizeof(left), MAX(u.next_us - esp_timer_get_time(), 0));
            }
            espix_printf(s, "%-14s %-32s %s\n", left, u.name, u.triggers);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ status --- */

#define LOG_LINES 10

typedef struct {
    const char *tag;            /* "mosquitto: ", what the unit says; and "init: mosquitto.service:", about it */
    const char *name;
    uint32_t    seq[LOG_LINES];
    int         n;
} log_ctx_t;

static bool log_visit(void *arg, const espix_klog_entry_t *e)
{
    log_ctx_t *const c  = arg;
    const size_t tag  = strlen(c->tag);
    const size_t name = strlen(c->name);
    if ((strncmp(e->text, c->tag, tag) == 0 && (e->text[tag] == ':' || e->text[tag] == '[')) ||
        (strncmp(e->text, "init: ", 6) == 0 && strncmp(e->text + 6, c->name, name) == 0 && e->text[6 + name] == ':')) {
        c->seq[c->n++ % LOG_LINES] = e->seq;
    }
    return true;
}

static void show_log(espix_session_t *s, const char *name)
{
    char tag[ESPIX_SVC_NAME_MAX];
    strlcpy(tag, name, sizeof(tag));
    *strrchr(tag, '.') = '\0';
    log_ctx_t c = { .tag = tag, .name = name };
    espix_klog_foreach(log_visit, &c);

    for (int i = MAX(c.n - LOG_LINES, 0); i < c.n; i++) {
        espix_klog_entry_t e;
        uint32_t seq = c.seq[i % LOG_LINES], lost = 0;
        if (espix_klog_since(&seq, &e, 1, &lost) == 1 && lost == 0) {
            espix_printf(s, "%s[%6u.%03u] %s\n", (i == MAX(c.n - LOG_LINES, 0)) ? "\n" : "",
                         (unsigned)(e.ts_ms / 1000), (unsigned)(e.ts_ms % 1000), e.text);
        }
    }
}

static int status(espix_session_t *s, const char *name)
{
    espix_svc_info_t u;
    char             text[96];
    if (!espix_svc_find(name, &u)) {
        espix_eprintf(s, "Unit %s could not be found.\n", name);
        return EXIT_NO_UNIT;
    }
    espix_printf(s, "%c %s - %s\n", (u.state == ESPIX_SVC_FAILED) ? 'x' : (u.state == ESPIX_SVC_INACTIVE) ? 'o' : '*',
                 u.name, u.description);
    espix_printf(s, "     Loaded: %s (%s; %s)\n", u.found ? "loaded" : "not-found",
                 file_of(&u, text, sizeof(text)), enabled_of(&u));
    espix_printf(s, "     Active: %s (%s)", active_of(&u),
                 (u.state == ESPIX_SVC_FAILED && !is_queued(&u)) ? u.result : sub_of(&u));
    if (u.since_us != 0) {
        const time_t since = time(NULL) - (time_t)((esp_timer_get_time() - u.since_us) / 1000000);
        struct tm    tm;
        strftime(text, sizeof(text), "%a %Y-%m-%d %H:%M:%S %Z", localtime_r(&since, &tm));
        espix_printf(s, " since %s; ", text);
        span_str(text, sizeof(text), esp_timer_get_time() - u.since_us);
        espix_printf(s, "%s ago", text);
    }
    espix_printf(s, "\n");
    if (strcmp(u.result, "condition") == 0) {
        espix_printf(s, "  Condition: not met; see ConditionPathExists= in 'systemctl cat %s'\n", u.name);
    }
    if (is_queued(&u) && u.waiting[0] != '\0') {
        espix_printf(s, "    Waiting: for %s\n", u.waiting);
    }
    if (u.next_us != 0) {
        span_str(text, sizeof(text), MAX(u.next_us - esp_timer_get_time(), 0));
        espix_printf(s, "    Trigger: in %s\n", text);
    }
    if (u.triggers[0] != '\0') {
        espix_printf(s, "   Triggers: %s\n", u.triggers);
    }
    if (u.pid != ESPIX_PID_NONE) {
        espix_printf(s, "   Main PID: %d\n", (int)u.pid);
    } else if (u.ran) {
        espix_printf(s, "    Process: %s=%d\n", WIFSIGNALED(u.status) ? "killed, signal" : "exited, status",
                     WIFSIGNALED(u.status) ? WTERMSIG(u.status) : WEXITSTATUS(u.status));
    }
    if (u.says[0] != '\0') {
        espix_printf(s, "     Status: \"%s\"\n", u.says);
    }
    if (u.restarts > 0) {
        espix_printf(s, "   Restarts: %u\n", (unsigned)u.restarts);
    }
    show_log(s, u.name);
    return (u.state == ESPIX_SVC_INACTIVE || u.state == ESPIX_SVC_FAILED) ? EXIT_INACTIVE : 0;
}

static int cat(espix_session_t *s, const char *name)
{
    espix_svc_info_t u;
    char             text[ESPIX_LINE_MAX];
    if (!espix_svc_find(name, &u) || !u.found) {
        espix_eprintf(s, "No files found for %s.\n", name);
        return 1;
    }
    FILE *const f = fopen(file_of(&u, text, sizeof(text)), "r");
    if (f == NULL) {
        espix_eprintf(s, "%s: %s\n", text, strerror(errno));
        return 1;
    }
    espix_printf(s, "# %s\n", text);
    while (fgets(text, sizeof(text), f) != NULL) {
        espix_puts(s, text);
    }
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------------- the verbs --- */

/* Ask, and wait for how it went. */
static int change(espix_session_t *s, const char *verb, const char *name)
{
    if (!may_change(s, verb, name)) {
        return EXIT_NO_UNIT;
    }
    const esp_err_t err = (strcmp(verb, "start") == 0) ? espix_svc_start(name)
                        : (strcmp(verb, "stop") == 0)  ? espix_svc_stop(name) : espix_svc_restart(name);
    if (err != ESP_OK) {
        espix_eprintf(s, "Failed to %s %s: Unit %s not found.\n", verb, name, name);
        return EXIT_NOT_FOUND;
    }
    espix_svc_info_t u;
    if (!espix_svc_wait(name, &u)) {
        return 130;
    }
    if (u.state == ESPIX_SVC_FAILED && strcmp(verb, "stop") != 0) {
        espix_eprintf(s, "Job for %s failed: %s.\nSee \"systemctl status %s\" for details.\n", name, u.result, name);
        return 1;
    }
    if (u.state == ESPIX_SVC_INACTIVE && strcmp(u.result, "condition") == 0) {
        espix_eprintf(s, "%s was not started, as its condition is not met. See \"systemctl status %s\".\n", name, name);
    }
    return 0;
}

static int enable(espix_session_t *s, const char *name, bool on, bool now)
{
    if (!may_change(s, on ? "enable" : "disable", name)) {
        return EXIT_NO_UNIT;
    }
    const esp_err_t err = espix_svc_enable(name, on);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        espix_eprintf(s, "%s has no [Install] section, so it cannot be enabled: another unit starts it.\n", name);
        return 1;
    }
    if (err != ESP_OK) {
        espix_eprintf(s, "Failed to %s %s: %s\n", on ? "enable" : "disable", name,
                      (err == ESP_ERR_NOT_FOUND) ? "no such unit" : strerror(errno));
        return 1;
    }
    espix_printf(s, "%s %s: it %s at boot.\n", on ? "Enabled" : "Disabled", name,
                 on ? "starts" : "no longer starts");
    return now ? change(s, on ? "start" : "stop", name) : 0;
}

/* One verb on one unit; "sshd" is sshd.service. */
static int on_unit(espix_session_t *s, const char *verb, const char *unit, bool now)
{
    char       name[ESPIX_SVC_NAME_MAX];
    const bool full = strstr(unit, ".service") != NULL || strstr(unit, ".timer") != NULL;
    snprintf(name, sizeof(name), "%s%s", unit, full ? "" : ".service");

    if (strcmp(verb, "status") == 0) {
        return status(s, name);
    }
    if (strcmp(verb, "cat") == 0) {
        return cat(s, name);
    }
    if (strcmp(verb, "enable") == 0 || strcmp(verb, "disable") == 0) {
        return enable(s, name, verb[0] == 'e', now);
    }
    if (strcmp(verb, "is-active") == 0 || strcmp(verb, "is-enabled") == 0) {
        espix_svc_info_t u;
        const bool found = espix_svc_find(name, &u);
        const bool act   = verb[3] == 'a';
        espix_printf(s, "%s\n", !found ? (act ? "inactive" : "not-found") : act ? active_of(&u) : enabled_of(&u));
        const bool yes = found && (act ? u.state == ESPIX_SVC_ACTIVE || u.state == ESPIX_SVC_EXITED : u.enabled);
        return yes ? 0 : act ? EXIT_INACTIVE : 1;
    }
    return change(s, verb, name);
}

static bool is_verb(const char *w)
{
    static const char *const verbs[] = { "start", "stop", "restart", "status", "cat", "enable", "disable",
                                         "is-active", "is-enabled" };
    for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++) {
        if (strcmp(verbs[i], w) == 0) {
            return true;
        }
    }
    return false;
}

static int cmd_systemctl(espix_session_t *s, int argc, char **argv)
{
    const char *verb = NULL;
    bool        now = false, all = false;
    int         units = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--now") == 0) {
            now = true;
        } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
            all = true;
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "systemctl: unknown option %s\n" USAGE, argv[i]);
            return 1;
        } else if (verb == NULL) {
            verb = argv[i];
        } else {
            argv[1 + units++] = argv[i];
        }
    }

    if (verb == NULL || strcmp(verb, "list-units") == 0 || (strcmp(verb, "status") == 0 && units == 0)) {
        return list_units(s, all);
    }
    if (strcmp(verb, "list-unit-files") == 0) {
        return list_files(s);
    }
    if (strcmp(verb, "list-timers") == 0) {
        return list_timers(s);
    }
    if (strcmp(verb, "daemon-reload") == 0 || strcmp(verb, "default") == 0) {
        if (!may_change(s, verb, "")) {
            return EXIT_NO_UNIT;
        }
        if (verb[1] == 'a') {
            espix_svc_reload();
        } else {
            espix_svc_default();
        }
        return 0;
    }
    if (!is_verb(verb) || units == 0) {
        espix_eprintf(s, "systemctl: %s %s\n" USAGE, verb, is_verb(verb) ? "wants a unit" : "is not a command");
        return 1;
    }
    int rc = 0;
    for (int i = 0; i < units; i++) {
        const int r = on_unit(s, verb, argv[1 + i], now);
        rc = (r != 0) ? r : rc;
    }
    return rc;
}

static int cmd_service(espix_session_t *s, int argc, char **argv)
{
    if (argc == 1 || strcmp(argv[1], "--status-all") == 0) {
        return list_units(s, true);
    }
    if (argc != 3 || (strcmp(argv[2], "start") != 0 && strcmp(argv[2], "stop") != 0 &&
                      strcmp(argv[2], "restart") != 0 && strcmp(argv[2], "status") != 0)) {
        espix_eprintf(s, "usage: service <name> start|stop|restart|status | --status-all\n");
        return 1;
    }
    return on_unit(s, argv[2], argv[1], false);
}

static espix_cmd_t s_svc_cmds[] = {
    { .name = "systemctl", .fn = cmd_systemctl,
      .help = "list, start, stop, enable and disable services",
      .usage = "systemctl [list-units|list-unit-files|list-timers|daemon-reload|default] | "
               "start|stop|restart|status|cat|enable|disable|is-active|is-enabled <unit>..." },
    { .name = "service", .fn = cmd_service,
      .help = "start, stop or look at a service; short for systemctl",
      .usage = "service <name> start|stop|restart|status | --status-all" },
};

void espix_cmds_register_svc(void)
{
    espix_cmds_register_table(s_svc_cmds,
                              sizeof(s_svc_cmds) / sizeof(s_svc_cmds[0]));
}
