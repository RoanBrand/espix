/* `pkg`: programs by their name. See docs/PACKAGES.md. */
#include <stdio.h>
#include <string.h>

#include "espix_cmds_priv.h"
#include "espix_pkg.h"

typedef struct {
    espix_session_t       *s;
    bool                   yes;
    espix_fetch_progress_t fetch;
} who_t;

static void say(void *ctx, const char *text)
{
    espix_puts(((who_t *)ctx)->s, text);
}

static void warn(void *ctx, const char *text)
{
    espix_eprintf(((who_t *)ctx)->s, "pkg: %s\n", text);
}

static bool ask(void *ctx, const char *question)
{
    who_t *const w = ctx;
    char         line[16];
    bool         owned;

    if (w->yes) {
        return true;
    }
    espix_puts(w->s, question);
    FILE *const in  = espix_cmd_stdin(w->s, &owned);
    const bool  yes = in != NULL && fgets(line, sizeof(line), in) != NULL && (line[0] == 'y' || line[0] == 'Y');
    if (in != NULL) {
        espix_cmd_stdin_done(in, owned);
    }
    return yes;
}

static bool stopping(void *ctx)
{
    return espix_shell_stopping(((who_t *)ctx)->s);
}

static int run(void *ctx, int argc, char **argv)
{
    return espix_shell_run_words(((who_t *)ctx)->s, argc, argv);
}

static void progress(void *ctx, const char *path, size_t done, size_t total)
{
    who_t *const w = ctx;

    if (total >= 64 * 1024) {
        espix_cmds_fetch_progress(&w->fetch, path, done, total);
        w->fetch.decile = (done == total) ? 0 : w->fetch.decile;
    }
}

static int usage(espix_session_t *s)
{
    espix_eprintf(s, "usage: pkg update | search [text] | info <name> | list | files <name>\n"
                     "       sudo pkg install [-y] [--replace] <name or .deb>... | upgrade [name...] | remove <name>...\n");
    return 2;
}

static int cmd_pkg(espix_session_t *s, int argc, char **argv)
{
    who_t w       = { .s = s, .fetch = { .s = s } };
    bool  replace = false;
    int   n       = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-y") == 0) {
            w.yes = true;
        } else if (strcmp(argv[i], "--replace") == 0) {
            replace = true;
        } else if (argv[i][0] == '-') {
            espix_eprintf(s, "pkg: unknown option %s\n", argv[i]);
            return 2;
        } else {
            argv[1 + n++] = argv[i];
        }
    }
    const espix_pkg_ui_t ui = { .say = say, .warn = warn, .ask = ask, .stopping = stopping, .run = run, .progress = progress,
                                .ctx = &w };
    const char *const what = (n > 0) ? argv[1] : "";
    char **const      rest = argv + 2;

    n--;
    return (strcmp(what, "update") == 0 && n == 0)  ? espix_pkg_update(&ui)
         : (strcmp(what, "search") == 0 && n <= 1)  ? espix_pkg_search(&ui, (n == 1) ? rest[0] : NULL)
         : (strcmp(what, "info") == 0 && n == 1)    ? espix_pkg_info(&ui, rest[0])
         : (strcmp(what, "list") == 0 && n == 0)    ? espix_pkg_list(&ui)
         : (strcmp(what, "files") == 0 && n == 1)   ? espix_pkg_files(&ui, rest[0])
         : (strcmp(what, "install") == 0 && n >= 1) ? espix_pkg_install(&ui, n, rest, replace)
         : (strcmp(what, "upgrade") == 0)           ? espix_pkg_upgrade(&ui, n, rest)
         : (strcmp(what, "remove") == 0 && n >= 1)  ? espix_pkg_remove(&ui, n, rest)
                                                    : usage(s);
}

static espix_cmd_t s_pkg_cmds[] = {
    { .name = "pkg", .fn = cmd_pkg, .stack = 8192, .help = "install, update and remove programs by their name",
      .usage = "pkg update | search [text] | info <name> | list | files <name> | install <name> | upgrade | remove <name>" },
};

void espix_cmds_register_pkg(void)
{
    espix_cmds_register_table(s_pkg_cmds, sizeof(s_pkg_cmds) / sizeof(s_pkg_cmds[0]));
}
