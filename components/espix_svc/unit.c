/*
 * Unit files: systemd's format, in systemd's places.
 *
 * The kernel's own units are the texts below, shown read-only in
 * /lib/systemd/system. A file of the same name in /etc/systemd/system is used
 * instead. An enabled unit has a link to it in multi-user.target.wants there; an
 * empty file does as well.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_shell.h"
#include "espix_svc_priv.h"

#define TAG "init"

#define WANTS_DIR  UNIT_ETC_DIR "/multi-user.target.wants"
#define UNIT_MAX   8192         /* bytes of a unit file */
#define S          1000000LL

/* ------------------------------------------------- the kernel's own units --- */

static const espix_fs_text_t s_builtin[] = {
#if CONFIG_ESPIX_SSH_ENABLED
    { "sshd.service",
      "[Unit]\n"
      "Description=SSH server\n"
      "\n"
      "[Service]\n"
      "ExecStart=/bin/sshd\n"
      "Restart=always\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#endif
    { "autoupdate.service",
      "[Unit]\n"
      "Description=Check for a newer espix\n"
      "StartLimitIntervalSec=10min\n"
      "StartLimitBurst=4\n"
      "\n"
      "[Service]\n"
      "Type=oneshot\n"
      "ExecStart=/bin/upgrade --check\n"
      "# There is one.\n"
      "SuccessExitStatus=100\n"
      "Restart=on-failure\n"
      "RestartSec=1min\n" },
    { "autoupdate.timer",
      "[Unit]\n"
      "Description=Check for a newer espix every six hours\n"
      "\n"
      "[Timer]\n"
      "OnBootSec=30s\n"
      "OnUnitActiveSec=6h\n"
      "\n"
      "[Install]\n"
      "WantedBy=timers.target\n" },
#if CONFIG_ESPIX_NFSD
    { "nfsd.service",
      "[Unit]\n"
      "Description=NFSv3 server for what /etc/exports lists\n"
      "\n"
      "[Service]\n"
      "ExecStart=/bin/nfsd\n"
      "Restart=always\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#endif
#if CONFIG_ESPIX_SMBD
    { "smbd.service",
      "[Unit]\n"
      "Description=SMB server for the share in /etc/smb.conf\n"
      "# Either: somebody may log in (smbpasswd), or it is set up for guests.\n"
      "ConditionPathExists=|/etc/smbpasswd\n"
      "ConditionPathExists=|/etc/smb.conf\n"
      "\n"
      "[Service]\n"
      "ExecStart=/bin/smbd\n"
      "Restart=always\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#endif
    { "vpn.service",
      "[Unit]\n"
      "Description=WireGuard, with the peers in /etc/vpn\n"
      "Wants=network-online.target\n"
      "After=network-online.target\n"
      "\n"
      "[Service]\n"
      "Type=oneshot\n"
      "RemainAfterExit=yes\n"
      "ExecStart=/bin/vpn up\n"
      "ExecStop=/bin/vpn down\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#if CONFIG_ESPIX_DISPLAY
    { "vnc.service",
      "[Unit]\n"
      "Description=The display and its VNC server\n"
      "\n"
      "[Service]\n"
      "Type=oneshot\n"
      "RemainAfterExit=yes\n"
      "ExecStart=/bin/vnc start\n"
      "ExecStop=/bin/vnc stop\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#endif
#if CONFIG_ESPIX_DESKTOP
    { "desktop.service",
      "[Unit]\n"
      "Description=The desktop\n"
      "Requires=vnc.service\n"
      "After=vnc.service\n"
      "\n"
      "[Service]\n"
      "Type=oneshot\n"
      "RemainAfterExit=yes\n"
      "ExecStart=/bin/desktop start\n"
      "ExecStop=/bin/desktop stop\n"
      "\n"
      "[Install]\n"
      "WantedBy=multi-user.target\n" },
#endif
};
#define BUILTINS (sizeof(s_builtin) / sizeof(s_builtin[0]))

/* What a new system runs. */
static const char *const s_default[] = {
    "sshd.service", "autoupdate.timer",
#if CONFIG_ESPIX_SMBD
    "smbd.service",
#endif
};

static const char *builtin_text(const char *name)
{
    for (size_t i = 0; i < BUILTINS; i++) {
        if (strcmp(s_builtin[i].name, name) == 0) {
            return s_builtin[i].text;
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- strings --- */

void *svc_calloc(size_t n)
{
    return espix_any_calloc(1, n);
}

/* `add` after `*s`, with `sep` between them. */
static void str_append(char **s, const char *add, char sep)
{
    const size_t had = (*s != NULL) ? strlen(*s) : 0;
    char *const  out = svc_calloc(had + strlen(add) + 2);
    if (out == NULL) {
        return;
    }
    if (had > 0) {
        memcpy(out, *s, had);
        out[had] = sep;
    }
    strcpy(out + had + (had > 0), add);
    free(*s);
    *s = out;
}

bool unit_word(const char **p, char *out, size_t len)
{
    const char *c = *p;
    size_t      n = 0;
    char        quote = '\0';

    while (*c == ' ' || *c == '\t') {
        c++;
    }
    if (*c == '\0' || *c == '\n') {
        *p = c;
        return false;
    }
    for (; *c != '\0' && *c != '\n' && (quote != '\0' || (*c != ' ' && *c != '\t')); c++) {
        if (quote == '\0' && (*c == '"' || *c == '\'')) {
            quote = *c;
        } else if (*c == quote) {
            quote = '\0';
        } else {
            if (*c == '\\' && quote != '\'' && c[1] != '\0' && c[1] != '\n') {
                c++;
            }
            if (n + 1 < len) {
                out[n++] = *c;
            }
        }
    }
    out[n] = '\0';
    *p = c;
    return true;
}

bool unit_in_list(const char *list, const char *name)
{
    char word[ESPIX_SVC_NAME_MAX];
    while (list != NULL && unit_word(&list, word, sizeof(word))) {
        if (strcmp(word, name) == 0) {
            return true;
        }
    }
    return false;
}

/* systemd.time(7): "5min 20s", "6h", "100ms", or plain seconds. -1 for anything else. */
static int64_t parse_span(const char *v)
{
    static const struct { const char *unit; int64_t us; } units[] = {
        { "us", 1 }, { "ms", 1000 }, { "s", S }, { "sec", S }, { "second", S }, { "seconds", S },
        { "m", 60 * S }, { "min", 60 * S }, { "minute", 60 * S }, { "minutes", 60 * S },
        { "h", 3600 * S }, { "hr", 3600 * S }, { "hour", 3600 * S }, { "hours", 3600 * S },
        { "d", 86400 * S }, { "day", 86400 * S }, { "days", 86400 * S },
        { "w", 7 * 86400 * S }, { "week", 7 * 86400 * S }, { "weeks", 7 * 86400 * S },
    };
    if (strcmp(v, "infinity") == 0) {
        return INT64_MAX / 4;
    }
    int64_t total = 0;
    while (*v != '\0') {
        char      *end = NULL;
        const long n   = strtol(v, &end, 10);
        if (end == v || n < 0) {
            return -1;
        }
        end += strspn(end, " ");
        const size_t len = strcspn(end, " 0123456789");
        int64_t      mul = (len == 0) ? S : 0;
        for (size_t i = 0; i < sizeof(units) / sizeof(units[0]) && mul == 0; i++) {
            if (strlen(units[i].unit) == len && strncmp(units[i].unit, end, len) == 0) {
                mul = units[i].us;
            }
        }
        if (mul == 0) {
            return -1;
        }
        total += n * mul;
        v = end + len;
        v += strspn(v, " ");
    }
    return total;
}

static bool parse_bool(const char *v)
{
    return strcmp(v, "yes") == 0 || strcmp(v, "true") == 0 || strcmp(v, "on") == 0 || strcmp(v, "1") == 0;
}

/* ------------------------------------------------------------- the format --- */

typedef enum { K_TEXT, K_NAMES, K_COMMANDS, K_ENV, K_SPAN, K_BOOL, K_COUNT, K_TYPE, K_ACCESS, K_RESTART,
               K_SUCCESS, K_IGNORED } key_kind_t;

#define OFF(m) offsetof(unit_conf_t, m)

static const struct {
    const char *section, *key;
    key_kind_t  kind;
    size_t      off;
} s_keys[] = {
    { "Unit",    "Description",           K_TEXT,     OFF(description) },
    { "Unit",    "Documentation",         K_IGNORED,  0 },
    { "Unit",    "After",                 K_NAMES,    OFF(after) },
    { "Unit",    "Before",                K_NAMES,    OFF(before) },
    { "Unit",    "Requires",              K_NAMES,    OFF(requires) },
    { "Unit",    "Wants",                 K_NAMES,    OFF(wants) },
    { "Unit",    "ConditionPathExists",   K_COMMANDS, OFF(paths) },
    { "Unit",    "StartLimitIntervalSec", K_SPAN,     OFF(limit_us) },
    { "Unit",    "StartLimitBurst",       K_COUNT,    OFF(limit_burst) },
    { "Service", "Type",                  K_TYPE,     0 },
    { "Service", "RemainAfterExit",       K_BOOL,     OFF(remain) },
    { "Service", "ExecStartPre",          K_COMMANDS, OFF(exec_pre) },
    { "Service", "ExecStart",             K_COMMANDS, OFF(exec_start) },
    { "Service", "ExecStop",              K_COMMANDS, OFF(exec_stop) },
    { "Service", "Restart",               K_RESTART,  0 },
    { "Service", "RestartSec",            K_SPAN,     OFF(restart_us) },
    { "Service", "RestartMaxDelaySec",    K_SPAN,     OFF(restart_max_us) },
    { "Service", "SuccessExitStatus",     K_SUCCESS,  0 },
    { "Service", "NotifyAccess",          K_ACCESS,   0 },
    { "Service", "TimeoutStartSec",       K_SPAN,     OFF(start_us) },
    { "Service", "TimeoutStopSec",        K_SPAN,     OFF(stop_us) },
    { "Service", "User",                  K_TEXT,     OFF(user) },
    { "Service", "Group",                 K_TEXT,     OFF(group) },
    { "Service", "DynamicUser",           K_BOOL,     OFF(dynamic) },
    { "Service", "StateDirectory",        K_NAMES,    OFF(state) },
    { "Service", "RuntimeDirectory",      K_NAMES,    OFF(runtime) },
    { "Service", "WorkingDirectory",      K_TEXT,     OFF(dir) },
    { "Service", "Environment",           K_ENV,      OFF(env) },
    { "Timer",   "OnBootSec",             K_SPAN,     OFF(on_boot_us) },
    { "Timer",   "OnUnitActiveSec",       K_SPAN,     OFF(on_active_us) },
    { "Timer",   "OnUnitInactiveSec",     K_SPAN,     OFF(on_inactive_us) },
    { "Timer",   "Unit",                  K_TEXT,     OFF(timer_unit) },
    { "Install", "WantedBy",              K_IGNORED,  0 },
};

/* One key's value into the unit; false when it is not one the key takes. */
static bool set_key(unit_conf_t *c, key_kind_t kind, size_t off, const char *v)
{
    char **const str = (char **)((char *)c + off);
    char         word[ESPIX_PATH_MAX];

    switch (kind) {
    case K_TEXT:
        free(*str);
        *str = NULL;
        if (v[0] != '\0') {
            str_append(str, v, ' ');
        }
        return true;
    case K_NAMES:
    case K_COMMANDS:
    case K_ENV:
        if (v[0] == '\0') {             /* an empty value empties the list */
            free(*str);
            *str = NULL;
        } else if (kind == K_ENV) {
            while (unit_word(&v, word, sizeof(word))) {
                if (strchr(word, '=') == NULL) {
                    return false;
                }
                str_append(str, word, '\n');
            }
        } else {
            str_append(str, v, (kind == K_NAMES) ? ' ' : '\n');
        }
        return true;
    case K_SPAN: {
        const int64_t us = parse_span(v);
        if (us < 0) {
            return false;
        }
        *(int64_t *)((char *)c + off) = us;
        return true;
    }
    case K_BOOL:
        *(bool *)((char *)c + off) = parse_bool(v);
        return true;
    case K_COUNT:
        *(uint32_t *)((char *)c + off) = (uint32_t)strtoul(v, NULL, 10);
        return true;
    case K_TYPE:
        c->oneshot = strcmp(v, "oneshot") == 0;
        c->notify  = strcmp(v, "notify") == 0;
        return c->oneshot || c->notify || strcmp(v, "simple") == 0 || strcmp(v, "exec") == 0;
    case K_ACCESS:
        c->notify_all = strcmp(v, "all") == 0;
        return c->notify_all || strcmp(v, "main") == 0;
    case K_RESTART: {
        static const char *const names[] = {
            [RESTART_NO] = "no", [RESTART_ON_SUCCESS] = "on-success", [RESTART_ON_FAILURE] = "on-failure",
            [RESTART_ON_ABNORMAL] = "on-abnormal", [RESTART_ALWAYS] = "always",
        };
        for (int i = 0; i <= RESTART_ALWAYS; i++) {
            if (strcmp(v, names[i]) == 0) {
                c->restart = (unit_restart_t)i;
                return true;
            }
        }
        return false;
    }
    case K_SUCCESS:
        while (unit_word(&v, word, sizeof(word))) {
            char      *end = NULL;
            const long n   = strtol(word, &end, 10);
            if (*end != '\0' || n < 0 || n > 255) {
                return false;
            }
            c->success[n / 32] |= 1u << (n % 32);
        }
        return true;
    case K_IGNORED:
        return true;
    }
    return false;
}

/* `text` is cut up on the way. */
static void parse(const char *name, char *text, unit_conf_t *c)
{
    char section[16] = "";
    int  lineno = 0;

    for (char *line = text, *next; line != NULL; line = next) {
        lineno++;
        next = strchr(line, '\n');
        while (next != NULL && next > line && next[-1] == '\\') {      /* continued on the next line */
            next[-1] = ' ';
            next[0]  = ' ';
            next = strchr(next, '\n');
            lineno++;
        }
        if (next != NULL) {
            *next++ = '\0';
        }
        line += strspn(line, " \t");
        size_t len = strlen(line);
        while (len > 0 && isspace((unsigned char)line[len - 1])) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#' || line[0] == ';') {
            continue;
        }
        if (line[0] == '[' && line[len - 1] == ']') {
            line[len - 1] = '\0';
            strlcpy(section, line + 1, sizeof(section));
            c->install = c->install || strcmp(section, "Install") == 0;
            continue;
        }
        char *const eq = strchr(line, '=');
        if (eq == NULL) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s:%d: no '=', ignoring the line", name, lineno);
            continue;
        }
        char *v = eq + 1;
        v += strspn(v, " \t");
        for (char *e = eq; e >= line && (*e == '=' || *e == ' ' || *e == '\t'); e--) {
            *e = '\0';
        }

        size_t i = 0;
        const size_t n = sizeof(s_keys) / sizeof(s_keys[0]);
        while (i < n && (strcmp(s_keys[i].section, section) != 0 || strcmp(s_keys[i].key, line) != 0)) {
            i++;
        }
        if (i == n) {
            if (strncmp(line, "X-", 2) != 0 && strncmp(section, "X-", 2) != 0) {
                espix_klog(ESPIX_KLOG_WARN, TAG, "%s:%d: %s= in [%s] is not supported, ignoring it", name, lineno,
                           line, section);
            }
        } else if (!set_key(c, s_keys[i].kind, s_keys[i].off, v)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s:%d: %s=%s is not supported, ignoring it", name, lineno, line, v);
        }
    }
}

void unit_conf_free(unit_conf_t *c)
{
    char *const strings[] = { c->description, c->after, c->before, c->requires, c->wants, c->paths, c->exec_pre,
                              c->exec_start, c->exec_stop, c->user, c->group, c->dir, c->state, c->runtime, c->env,
                              c->timer_unit };
    for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
        free(strings[i]);
    }
    memset(c, 0, sizeof(*c));
}

static void conf_parse(const char *name, char *text, unit_conf_t *c)
{
    memset(c, 0, sizeof(*c));
    c->success[0]     = 1;                      /* 0 */
    c->restart_us     = -1;
    c->restart_max_us = -1;
    c->start_us       = -1;
    c->stop_us        = 5 * S;
    c->limit_us       = 10 * S;
    c->limit_burst    = 5;
    c->timer          = strstr(name, ".timer") != NULL;
    parse(name, text, c);

    if (c->start_us < 0) {
        c->start_us = c->oneshot ? 0 : 90 * S;
    }
    /* Left to itself the delay grows from a second to a minute; one that is given stays, as systemd's does. */
    if (c->restart_max_us < c->restart_us) {
        c->restart_max_us = c->restart_us;
    }
    if (c->restart_us < 0) {
        c->restart_us     = 1 * S;
        c->restart_max_us = (c->restart_max_us < 0) ? 60 * S : c->restart_max_us;
    }
}

/* A file's text, or NULL and errno. */
static char *read_file(const char *path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    char *text = NULL;
    if (fstat(fd, &st) == 0 && st.st_size <= UNIT_MAX && (text = svc_calloc((size_t)st.st_size + 1)) != NULL &&
        read(fd, text, (size_t)st.st_size) != (ssize_t)st.st_size) {
        free(text);
        text = NULL;
    }
    close(fd);
    return text;
}

bool unit_conf_load(const char *name, unit_conf_t *c)
{
    char path[sizeof(UNIT_ETC_DIR) + 1 + ESPIX_SVC_NAME_MAX];
    snprintf(path, sizeof(path), UNIT_ETC_DIR "/%s", name);

    char      *text = read_file(path);
    const bool etc  = text != NULL;
    if (!etc) {
        if (errno != ENOENT && errno != ENOTDIR) {
            espix_klog(ESPIX_KLOG_ERROR, TAG, "%s: %s", path, strerror(errno));
        }
        const char *const own = builtin_text(name);
        text = (own != NULL) ? svc_calloc(strlen(own) + 1) : NULL;
        if (text == NULL) {
            return false;
        }
        strcpy(text, own);
    }
    conf_parse(name, text, c);
    c->etc = etc;
    free(text);
    return true;
}

bool unit_condition_met(const unit_conf_t *c)
{
    bool either = false, one = false;
    for (const char *p = c->paths, *end; p != NULL; p = (*end != '\0') ? end + 1 : NULL) {
        end = p + strcspn(p, "\n");
        const bool any = *p == '|';
        p += any;
        const bool no = *p == '!';
        p += no;
        char        path[ESPIX_PATH_MAX];
        struct stat st;
        snprintf(path, sizeof(path), "%.*s", (int)(end - p), p);
        const bool met = (stat(path, &st) == 0) != no;
        if (!any && !met) {
            return false;
        }
        either = either || any;
        one    = one || (any && met);
    }
    return one || !either;
}

static bool unit_name_ok(const char *name)
{
    const char *const dot = strrchr(name, '.');
    return dot != NULL && dot != name && strlen(name) < ESPIX_SVC_NAME_MAX &&
           (strcmp(dot, ".service") == 0 || strcmp(dot, ".timer") == 0);
}

char *unit_names(void)
{
    char *names = NULL;
    for (size_t i = 0; i < BUILTINS; i++) {
        str_append(&names, s_builtin[i].name, '\n');
    }
    DIR *const d = opendir(UNIT_ETC_DIR);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        if (unit_name_ok(e->d_name) && builtin_text(e->d_name) == NULL) {
            str_append(&names, e->d_name, '\n');
        }
    }
    if (d != NULL) {
        closedir(d);
    }
    if (names != NULL) {
        str_append(&names, "", '\n');           /* the last name ends too */
        for (char *p = names; (p = strchr(p, '\n')) != NULL; p++) {
            *p = '\0';
        }
    }
    return names;
}

/* --------------------------------------------------------------- enabling --- */

static void wants_path(char *path, size_t len, const char *name)
{
    snprintf(path, len, WANTS_DIR "/%s", name);
}

bool unit_enabled(const char *name)
{
    char        path[sizeof(WANTS_DIR) + 1 + ESPIX_SVC_NAME_MAX];
    struct stat st;
    wants_path(path, sizeof(path), name);
    if (espix_fs_lstat(path, &st) == 0) {
        return true;
    }
    /* No directory to say so: the defaults, or a root that cannot be written would have no sshd. */
    for (size_t i = 0; i < sizeof(s_default) / sizeof(s_default[0]) && stat(WANTS_DIR, &st) != 0; i++) {
        if (strcmp(s_default[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t write_file(const char *path, const char *text)
{
    FILE *const f = fopen(path, "w");
    if (f == NULL) {
        return ESP_FAIL;
    }
    const bool ok = fputs(text, f) >= 0;
    return (fclose(f) == 0 && ok) ? ESP_OK : ESP_FAIL;
}

esp_err_t unit_enable(const char *name, bool on)
{
    char path[sizeof(WANTS_DIR) + 1 + ESPIX_SVC_NAME_MAX];
    wants_path(path, sizeof(path), name);
    if (on) {
        char        unit[sizeof(UNIT_LIB_DIR) + 1 + ESPIX_SVC_NAME_MAX];
        struct stat st;
        snprintf(unit, sizeof(unit), UNIT_ETC_DIR "/%s", name);
        if (stat(unit, &st) != 0) {
            snprintf(unit, sizeof(unit), UNIT_LIB_DIR "/%s", name);
        }
        return (espix_fs_symlink(unit, path) == 0 || errno == EEXIST) ? ESP_OK : ESP_FAIL;
    }
    return (unlink(path) == 0 || errno == ENOENT) ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------- /etc/units, the format before --- */

#define OLD_UNITS "/etc/units"

/* The next blank-separated word of *p, ended in place; NULL at the end. */
static char *old_word(char **p)
{
    char *w = *p + strspn(*p, " \t\n");
    if (*w == '\0') {
        return NULL;
    }
    char *e = w + strcspn(w, " \t\n");
    *p = (*e != '\0') ? e + 1 : e;
    *e = '\0';
    return w;
}

/* Whether the kernel's own unit does the same: the one command, on the same schedule. */
static bool same_as_builtin(const char *base, const char *command, const char *every)
{
    char name[ESPIX_SVC_NAME_MAX];
    bool same = false;
    for (int timer = 0; timer <= (every != NULL); timer++) {
        snprintf(name, sizeof(name), "%s.%s", base, timer ? "timer" : "service");
        const char *const own = builtin_text(name);
        char *const text = (own != NULL) ? svc_calloc(strlen(own) + 1) : NULL;
        if (text == NULL) {
            return false;
        }
        unit_conf_t c;
        conf_parse(name, strcpy(text, own), &c);
        same = timer ? c.on_active_us == parse_span(every)
                     : c.exec_start != NULL && strcmp(c.exec_start, command) == 0;
        unit_conf_free(&c);
        free(text);
        if (!same) {
            return false;
        }
    }
    return same;
}

/* One line of it: "name always|once|every N [success=..] [requires=..] command". */
static void convert_line(char *line, const char *wants)
{
    char *p = line;
    char *const base = old_word(&p), *const when = old_word(&p);
    if (base == NULL || base[0] == '#' || when == NULL || strlen(base) + sizeof(".service") > ESPIX_SVC_NAME_MAX) {
        return;
    }
    const char *const every = (strcmp(when, "every") == 0) ? old_word(&p) : NULL;
    char deps[128] = "", success[64] = "", command[ESPIX_PATH_MAX];
    char *w = old_word(&p);
    for (; w != NULL && (strncmp(w, "success=", 8) == 0 || strncmp(w, "requires=", 9) == 0); w = old_word(&p)) {
        const bool req = w[0] == 'r';
        char      *save = NULL;
        for (char *t = strtok_r(strchr(w, '=') + 1, ",", &save); t != NULL; t = strtok_r(NULL, ",", &save)) {
            char *const  to  = req ? deps : success;
            const size_t len = req ? sizeof(deps) : sizeof(success);
            strlcat(to, t, len);
            strlcat(to, req ? ".service " : " ", len);
        }
    }
    if (w == NULL) {
        return;
    }
    snprintf(command, sizeof(command), "%s%s", (w[0] == '/') ? "" : "/bin/", w);
    p[strcspn(p, "\n")] = '\0';
    p += strspn(p, " \t");
    if (*p != '\0') {
        strlcat(command, " ", sizeof(command));
        strlcat(command, p, sizeof(command));
    }

    char path[sizeof(WANTS_DIR) + 8 + ESPIX_SVC_NAME_MAX], text[1024];
    if (!same_as_builtin(base, command, every)) {
        const bool always = strcmp(when, "always") == 0;
        size_t n = (size_t)snprintf(text, sizeof(text), "[Unit]\nDescription=%s, from " OLD_UNITS "\n", base);
        if (deps[0] != '\0') {
            n += (size_t)snprintf(text + n, sizeof(text) - n, "Requires=%s\nAfter=%s\n", deps, deps);
        }
        n += (size_t)snprintf(text + n, sizeof(text) - n, "\n[Service]\nExecStart=%s\n%s", command,
                              always ? "Restart=always\n" : every ? "Type=oneshot\n"
                                                                  : "Type=oneshot\nRemainAfterExit=yes\n");
        if (success[0] != '\0') {
            n += (size_t)snprintf(text + n, sizeof(text) - n, "SuccessExitStatus=%s\n", success);
        }
        if (every == NULL) {
            strlcat(text, "\n[Install]\nWantedBy=multi-user.target\n", sizeof(text));
        }
        snprintf(path, sizeof(path), UNIT_ETC_DIR "/%s.service", base);
        (void)write_file(path, text);
        (void)espix_fs_chmod(path, 0600);       /* as the old file was: a command may hold a password */
        if (every != NULL) {
            snprintf(text, sizeof(text), "[Unit]\nDescription=%s, from " OLD_UNITS "\n\n[Timer]\nOnBootSec=30s\n"
                     "OnUnitActiveSec=%s\n\n[Install]\nWantedBy=timers.target\n", base, every);
            snprintf(path, sizeof(path), UNIT_ETC_DIR "/%s.timer", base);
            (void)write_file(path, text);
        }
    }
    snprintf(path, sizeof(path), "%s/%s.%s", wants, base, (every != NULL) ? "timer" : "service");
    (void)write_file(path, "");
    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: from " OLD_UNITS, strrchr(path, '/') + 1);
}

static void convert(FILE *f, const char *wants)
{
    char line[ESPIX_PATH_MAX];
    while (fgets(line, sizeof(line), f) != NULL) {
        convert_line(line, wants);
    }
}

void unit_files_init(void)
{
    static const char *const dirs[] = { "/etc/systemd", UNIT_ETC_DIR, WANTS_DIR ".new" };
    struct stat st;

    (void)espix_fs_texts_add(UNIT_LIB_DIR, s_builtin, BUILTINS);

    if (espix_fs_root_state() != ESPIX_FS_ROOT_RW) {
        return;
    }
    if (stat(WANTS_DIR, &st) == 0) {
        /* A boot after the one that converted it, which an older image could still have been put back from. */
        if (stat(OLD_UNITS, &st) == 0 && rename(OLD_UNITS, OLD_UNITS "-") == 0) {
            espix_klog(ESPIX_KLOG_INFO, TAG, OLD_UNITS " is " UNIT_ETC_DIR " now; the old file is " OLD_UNITS "-");
        }
        return;
    }
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (mkdir(dirs[i], 0755) != 0 && errno != EEXIST) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: %s", dirs[i], strerror(errno));
            return;
        }
    }
    FILE *const old = fopen(OLD_UNITS, "r");
    if (old != NULL) {
        convert(old, WANTS_DIR ".new");
        fclose(old);
    } else {
        for (size_t i = 0; i < sizeof(s_default) / sizeof(s_default[0]); i++) {
            char path[sizeof(WANTS_DIR) + 8 + ESPIX_SVC_NAME_MAX];
            snprintf(path, sizeof(path), WANTS_DIR ".new/%s", s_default[i]);
            (void)write_file(path, "");
        }
    }
    /* Last and at once: until it is there, none of this has happened. */
    if (rename(WANTS_DIR ".new", WANTS_DIR) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, WANTS_DIR ": %s", strerror(errno));
    }
}
