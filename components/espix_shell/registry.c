/*
 * espix command registry.
 *
 * A singly-linked list of caller-owned static structs, kept sorted by name so
 * `help` is alphabetical for free. Registration happens once at boot under a
 * mutex; lookup afterwards is lock-free, which is what lets several sessions
 * dispatch concurrently.
 */

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_shell.h"

static espix_cmd_t       *s_head;
static SemaphoreHandle_t  s_lock;

static void registry_lazy_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

esp_err_t espix_shell_register(espix_cmd_t *cmd)
{
    if (cmd == NULL || cmd->name == NULL || cmd->fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    registry_lazy_init();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    esp_err_t err = ESP_OK;
    espix_cmd_t **link = &s_head;

    while (*link != NULL) {
        const int cmp = strcmp((*link)->name, cmd->name);
        if (cmp == 0) {
            err = ESP_ERR_INVALID_STATE;    /* already registered */
            goto out;
        }
        if (cmp > 0) {
            break;                          /* insertion point */
        }
        link = &(*link)->next;
    }

    cmd->next = *link;
    *link = cmd;

out:
    xSemaphoreGive(s_lock);
    return err;
}

const espix_cmd_t *espix_shell_find(const char *name)
{
    if (name == NULL) {
        return NULL;
    }

    for (const espix_cmd_t *c = s_head; c != NULL; c = c->next) {
        const int cmp = strcmp(c->name, name);
        if (cmp == 0) {
            return c;
        }
        if (cmp > 0) {
            break;                          /* sorted: cannot appear later */
        }
    }
    return NULL;
}

const espix_cmd_t *espix_shell_find_bin(const char *name)
{
    const espix_cmd_t *const c = espix_shell_find(name);
    return (c != NULL && (!c->shell || c->bin)) ? c : NULL;
}

bool espix_shell_replaced(const espix_cmd_t *cmd)
{
    if (cmd->shell) {
        return false;
    }
    char        path[ESPIX_PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "/bin/%s", cmd->name);
    return stat(path, &st) == 0 && !espix_fs_is_kernel(&st);
}

static bool wants_help(const espix_cmd_t *cmd, int argc, char **argv)
{
    /* echo and test say what they are given, as coreutils' and the shells' do. */
    return argc == 2 && strcmp(argv[1], "--help") == 0 && !cmd->shell;
}

void espix_cmd_describe(const espix_cmd_t *cmd, espix_session_t *s)
{
    /* A piece at a time: espix_printf() stops at 256 bytes. */
    espix_puts(s, "usage: ");
    espix_puts(s, (cmd->usage != NULL) ? cmd->usage : cmd->name);
    espix_puts(s, "\n");
    espix_puts(s, (cmd->help != NULL) ? cmd->help : "");
    espix_puts(s, "\n");
}

int espix_cmd_run(const espix_cmd_t *cmd, espix_session_t *s, int argc, char **argv)
{
    if (wants_help(cmd, argc, argv)) {
        espix_cmd_describe(cmd, s);
        return 0;
    }
    return cmd->fn(s, argc, argv);
}

/* What reading a command's entry in /bin gives; key is its place in the registry. */
static size_t bin_text(char *buf, size_t cap, int32_t key)
{
    const espix_cmd_t *c = s_head;
    while (c != NULL && key-- > 0) {
        c = c->next;
    }
    if (c == NULL) {
        return 0;
    }
    const char *const help = (c->help != NULL) ? c->help : "";
    const int n = snprintf(buf, cap, "%s: %.*s\nPart of the kernel. A file at /bin/%s is used instead of it.\n",
                           c->name, (int)strcspn(help, "\n"), help, c->name);
    return (n < 0) ? 0 : ((size_t)n < cap) ? (size_t)n : cap - 1;
}

void espix_shell_publish_bin(void)
{
    int32_t key = 0;
    for (const espix_cmd_t *c = s_head; c != NULL; c = c->next, key++) {
        if (c->shell && !c->bin) {
            continue;
        }
        const esp_err_t err = espix_fs_bin_add(c->name, bin_text, key);
        if (err != ESP_OK) {
            espix_klog(ESPIX_KLOG_ERROR, "shell", "/bin/%s: %s", c->name, esp_err_to_name(err));
        }
    }
}

void espix_shell_foreach(espix_cmd_iter_fn cb, void *ctx)
{
    if (cb == NULL) {
        return;
    }
    for (const espix_cmd_t *c = s_head; c != NULL; c = c->next) {
        if (!cb(ctx, c)) {
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Line-editor callbacks                                               */
/* ------------------------------------------------------------------ */

/*
 * Completion and hints are pure registry lookups, so they live here rather than
 * in either transport — the console and an SSH session pass the same two
 * function pointers to their own editor instances, which is what makes TAB and
 * the usage hint behave identically over both.
 */

typedef struct {
    const char                   *prefix;
    size_t                        prefix_len;
    void                         *cb_ctx;
    esp_linenoise_completion_cb_t cb;
} completion_ctx_t;

static bool completion_visit(void *ctx, const espix_cmd_t *cmd)
{
    completion_ctx_t *c = ctx;

    if (strncmp(cmd->name, c->prefix, c->prefix_len) == 0) {
        c->cb(c->cb_ctx, cmd->name);
    }
    return true;
}

void espix_shell_completion(const char *buf, void *cb_ctx,
                            esp_linenoise_completion_cb_t cb)
{
    /* Only the command word completes; argument completion needs per-command
     * knowledge and can come later. */
    if (buf == NULL || strchr(buf, ' ') != NULL) {
        return;
    }

    completion_ctx_t ctx = {
        .prefix     = buf,
        .prefix_len = strlen(buf),
        .cb_ctx     = cb_ctx,
        .cb         = cb,
    };
    espix_shell_foreach(completion_visit, &ctx);
}

char *espix_shell_hint(const char *buf, int *color, int *bold)
{
    if (buf == NULL || buf[0] == '\0' || strchr(buf, ' ') != NULL) {
        return NULL;
    }

    const espix_cmd_t *cmd = espix_shell_find(buf);
    if (cmd == NULL || cmd->usage == NULL) {
        return NULL;
    }

    /* Printed verbatim and, with no free-hints callback registered, not owned
     * by the editor — so a static buffer is safe here. */
    static char hint[ESPIX_PRINT_MAX];
    snprintf(hint, sizeof(hint), " %s", cmd->usage);

    *color = 33;    /* dim yellow */
    *bold  = 0;
    return hint;
}
