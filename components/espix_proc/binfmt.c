/*
 * What starting a path loads: the program itself, or for a script the interpreter its first line names,
 * as Linux's binfmt_elf and binfmt_script decide it; or nothing, for a program the kernel carries (kcmd.c).
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"

#include "espix_proc_priv.h"
#include "espix_shell.h"

/* How many scripts may stand behind one another: Linux's limit. */
#define DEPTH_MAX 5

static bool blank(char c)
{
    return c == ' ' || c == '\t';
}

/*
 * "#!interpreter [argument]" cut into its two parts, the argument NULL when there is none. It is one
 * argument however many words it has. False for a line that names nothing.
 */
static bool script_line(char *line, char **interp, char **arg)
{
    char *p = line + 2;
    p[strcspn(p, "\n")] = '\0';
    while (blank(*p)) {
        p++;
    }
    for (char *e = p + strlen(p); e > p && blank(e[-1]); ) {
        *--e = '\0';
    }
    *interp = p;
    while (*p != '\0' && !blank(*p)) {
        p++;
    }
    *arg = NULL;
    if (*p != '\0') {
        *p++ = '\0';
        while (blank(*p)) {
            p++;
        }
        *arg = p;
    }
    return **interp != '\0';
}

/* argv for the interpreter: its name, its argument, the script, then what the script was given. */
static bool script_argv(espix_prog_t *g, char *interp, char *arg)
{
    char **const with = heap_caps_malloc(sizeof(char *) * (size_t)(g->argc + 2), MALLOC_CAP_SPIRAM);
    if (with == NULL) {
        return false;
    }
    int n = 0;
    with[n++] = interp;
    if (arg != NULL) {
        with[n++] = arg;
    }
    with[n++] = g->given;
    for (int i = 1; i < g->argc; i++) {
        with[n++] = g->argv[i];
    }
    char **const packed = espix_proc_pack_vec(n, with);
    free(with);
    if (packed == NULL) {
        return false;
    }
    free(g->argv);
    g->argv = packed;
    g->argc = n;
    return true;
}

static int find(espix_prog_t *g)
{
    for (int depth = 0; ; depth++) {
        struct stat st;
        if (espix_fs_resolve(espix_proc_cwd(), g->given, g->abs, sizeof(g->abs)) != ESP_OK) {
            return -ENAMETOOLONG;
        }
        if (stat(g->abs, &st) != 0) {
            return -errno;
        }
        if (!S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR) || (espix_fs_mount_flags(&st) & ESPIX_FS_NOEXEC)) {
            return -EACCES;
        }
        /* The file itself, where a link led to it: /proc/<pid>/exe's name for it, and the kernel's for its own. */
        if (espix_fs_real(g->abs, g->line, sizeof(g->line)) >= 0) {
            strlcpy(g->abs, g->line, sizeof(g->abs));
        }
        if (espix_fs_is_kernel(&st)) {
            g->cmd = espix_shell_find_bin(strrchr(g->abs, '/') + 1);
            return (g->cmd != NULL) ? 0 : -ENOEXEC;
        }

        const int fd = open(g->abs, O_RDONLY);
        if (fd < 0) {
            return -errno;
        }
        char *const line = g->line;
        const ssize_t got = read(fd, line, sizeof(g->line) - 1);
        close(fd);
        line[(got > 0) ? got : 0] = '\0';
        if (got >= 4 && memcmp(line, "\177ELF", 4) == 0) {
            return 0;
        }

        char *interp, *arg;
        if (got < 3 || line[0] != '#' || line[1] != '!' || !script_line(line, &interp, &arg)) {
            return -ENOEXEC;
        }
        if (depth == DEPTH_MAX) {
            return -ELOOP;
        }
        if (strlen(interp) >= sizeof(g->given)) {
            return -ENAMETOOLONG;
        }
        if (!script_argv(g, interp, arg)) {
            return -ENOMEM;
        }
        strlcpy(g->given, interp, sizeof(g->given));
    }
}

int espix_prog_find(const char *path, int argc, char *const argv[], espix_prog_t **out)
{
    if (strlen(path) >= sizeof((*out)->given)) {
        return -ENAMETOOLONG;
    }
    espix_prog_t *const g = heap_caps_calloc(1, sizeof(*g), MALLOC_CAP_SPIRAM);
    if (g == NULL) {
        return -ENOMEM;
    }
    const char *const base = strrchr(path, '/');
    strlcpy(g->name, (base != NULL) ? base + 1 : path, sizeof(g->name));
    strlcpy(g->given, path, sizeof(g->given));
    g->argc = argc;
    g->argv = espix_proc_pack_vec(argc, argv);

    const int r = (g->argv != NULL) ? find(g) : -ENOMEM;
    if (r != 0) {
        espix_prog_free(g);
        return r;
    }
    *out = g;
    return 0;
}

void espix_prog_free(espix_prog_t *g)
{
    if (g != NULL) {
        free(g->argv);
        free(g);
    }
}
