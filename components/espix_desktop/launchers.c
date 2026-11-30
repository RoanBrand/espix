/*
 * Launchers: freedesktop.org desktop entries, the `.desktop` files Linux desktops read.
 *
 * The start menu lists the applications in /usr/share/applications and the user's own in
 * ~/.local/share/applications, a user's file replacing the system's of the same name; the
 * desktop shows the entries in ~/Desktop as icons. Of the format: [Desktop Entry] with
 * Type=Application, Name, Exec, Icon, Terminal, NoDisplay and Hidden. espix adds two keys:
 * X-Espix-StopDesktop, for a full-screen app that needs the desktop's memory before it loads,
 * and X-Espix-Color, an icon tile's colour.
 *
 * An entry starts one of three ways: in the desktop's terminal (Terminal=true), beside the
 * desktop, where it opens a window or takes the screen as it runs (the default), or with the
 * desktop stopped for it and started again after (X-Espix-StopDesktop=true).
 */

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"

#include "espix_icons.h"
#include "espix_kernel.h"

#include "desk.h"

#define TAG "desktop"

#define DIR_SYSTEM  "/usr/share/applications"
#define DIR_USER    DESK_HOME "/.local/share/applications"
#define DIR_DESKTOP DESK_HOME "/Desktop"

#define LINE_MAX_LEN 256
#define ENTRY_ARGS   16

/* Icon names, as Lucide spells them; only some are drawn at a tile's size. */
static const struct {
    const char *name;
    const char *glyph;
    bool        large;
} s_icons[] = {
    { "app-window", ESPIX_ICON_APP_WINDOW, true },  { "terminal", ESPIX_ICON_TERMINAL, true },
    { "folder", ESPIX_ICON_FOLDER, true },          { "settings", ESPIX_ICON_SETTINGS, true },
    { "hard-drive", ESPIX_ICON_HARD_DRIVE, true },  { "gamepad-2", ESPIX_ICON_GAMEPAD_2, true },
    { "sparkles", ESPIX_ICON_SPARKLES, true },      { "file", ESPIX_ICON_FILE, false },
    { "file-text", ESPIX_ICON_FILE_TEXT, false },   { "image", ESPIX_ICON_IMAGE, false },
    { "music", ESPIX_ICON_MUSIC, false },           { "film", ESPIX_ICON_FILM, false },
    { "info", ESPIX_ICON_INFO, false },             { "monitor", ESPIX_ICON_MONITOR, false },
    { "cpu", ESPIX_ICON_CPU, false },               { "network", ESPIX_ICON_NETWORK, false },
    { "wifi", ESPIX_ICON_WIFI, false },             { "bluetooth", ESPIX_ICON_BLUETOOTH, false },
    { "speaker", ESPIX_ICON_SPEAKER, false },       { "download", ESPIX_ICON_DOWNLOAD, false },
    { "search", ESPIX_ICON_SEARCH, false },         { "usb", ESPIX_ICON_USB, false },
    { "house", ESPIX_ICON_HOUSE, false },
};

/* A tile's colour when the entry names none, by its id, so an app keeps its colour. */
static const uint32_t s_tiles[] = { 0x2980B9, 0x27AE60, 0xD35400, 0x8E44AD, 0x16A085, 0xC0392B, 0x7F8C8D };

static uint32_t fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;

    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

static bool is_true(const char *v)
{
    return strcmp(v, "true") == 0;
}

/* A string value's escapes undone: \s \n \t \r \\. */
static void unescape(char *s)
{
    char *w = s;

    for (char *r = s; *r != '\0'; r++) {
        if (*r == '\\' && r[1] != '\0') {
            r++;
            *w++ = (*r == 's') ? ' ' : (*r == 'n') ? '\n' : (*r == 't') ? '\t' : (*r == 'r') ? '\r' : *r;
        } else {
            *w++ = *r;
        }
    }
    *w = '\0';
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) {
        *--e = '\0';
    }
    return s;
}

/* Exec without its field codes (%f, %u and the rest): nothing is passed to an entry started from here. */
static void drop_codes(char *s)
{
    char *w = s;

    for (char *r = s; *r != '\0'; r++) {
        if (*r == '%' && r[1] != '\0') {
            r++;
            if (*r == '%') {
                *w++ = '%';
            }
            continue;
        }
        *w++ = *r;
    }
    *w = '\0';
}

static bool entry_load(const char *path, const char *id, desk_entry_t *e)
{
    FILE *f = fopen(path, "r");

    if (f == NULL) {
        return false;
    }
    memset(e, 0, sizeof(*e));
    strlcpy(e->id, id, sizeof(e->id));

    char line[LINE_MAX_LEN];
    bool group = false, app = false, hidden = false, coloured = false;

    while (fgets(line, sizeof(line), f) != NULL) {
        char *l = trim(line);
        if (l[0] == '#' || l[0] == '\0') {
            continue;
        }
        if (l[0] == '[') {
            group = strcmp(l, "[Desktop Entry]") == 0;
            continue;
        }
        char *eq = strchr(l, '=');
        if (!group || eq == NULL) {
            continue;
        }
        *eq = '\0';
        char *key = trim(l), *val = trim(eq + 1);
        if (strchr(key, '[') != NULL) {
            continue;           /* a translation */
        }
        unescape(val);
        if (strcmp(key, "Type") == 0) {
            app = strcmp(val, "Application") == 0;
        } else if (strcmp(key, "Name") == 0) {
            strlcpy(e->name, val, sizeof(e->name));
        } else if (strcmp(key, "Exec") == 0) {
            drop_codes(val);
            strlcpy(e->exec, trim(val), sizeof(e->exec));
        } else if (strcmp(key, "Icon") == 0) {
            strlcpy(e->icon, val, sizeof(e->icon));
        } else if (strcmp(key, "Terminal") == 0) {
            e->terminal = is_true(val);
        } else if (strcmp(key, "NoDisplay") == 0) {
            e->nodisplay = is_true(val);
        } else if (strcmp(key, "Hidden") == 0) {
            hidden = is_true(val);
        } else if (strcmp(key, "X-Espix-StopDesktop") == 0) {
            e->stop = is_true(val);
        } else if (strcmp(key, "X-Espix-Color") == 0 && val[0] == '#' && strlen(val) == 7) {
            e->colour = lv_color_hex((uint32_t)strtoul(val + 1, NULL, 16));
            coloured  = true;
        }
    }
    fclose(f);
    if (!app || hidden || e->exec[0] == '\0') {
        return false;
    }
    if (e->name[0] == '\0') {
        strlcpy(e->name, id, sizeof(e->name));
    }
    if (!coloured) {
        e->colour = lv_color_hex(s_tiles[fnv(2166136261u, id, strlen(id)) % (sizeof(s_tiles) / sizeof(s_tiles[0]))]);
    }
    return true;
}

/* dir/name into path; false when it does not fit. */
static bool join(char *path, size_t len, const char *dir, const char *name)
{
    return strlcpy(path, dir, len) < len && strlcat(path, "/", len) < len && strlcat(path, name, len) < len;
}

/* The id a file name gives, or false for a file that is no entry. */
static bool entry_id(const char *file, char *id, size_t len)
{
    const size_t n = strlen(file);

    if (n <= 8 || n - 8 >= len || strcmp(file + n - 8, ".desktop") != 0) {
        return false;
    }
    memcpy(id, file, n - 8);
    id[n - 8] = '\0';
    return true;
}

/* Every entry in dir into out[*n...], a later one replacing an earlier of the same id. */
static void entries_read(const char *dir, desk_entry_t *out, int *n, int max)
{
    DIR *d = opendir(dir);

    if (d == NULL) {
        return;
    }
    for (struct dirent *de; (de = readdir(d)) != NULL;) {
        char id[sizeof(out->id)], path[ESPIX_PATH_MAX];
        if (!entry_id(de->d_name, id, sizeof(id)) || !join(path, sizeof(path), dir, de->d_name)) {
            continue;
        }
        int at = *n;
        for (int i = 0; i < *n; i++) {
            if (strcmp(out[i].id, id) == 0) {
                at = i;
                break;
            }
        }
        if (at == max) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: more than %d entries; %s left out", dir, max, de->d_name);
            continue;
        }
        if (entry_load(path, id, &out[at])) {
            *n += (at == *n);
        } else if (at < *n) {
            out[at] = out[--*n];        /* a user's Hidden=true takes the system's away */
        }
    }
    closedir(d);
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(((const desk_entry_t *)a)->name, ((const desk_entry_t *)b)->name);
}

int entries_apps(desk_entry_t *out, int max)
{
    int n = 0;

    entries_read(DIR_SYSTEM, out, &n, max);
    entries_read(DIR_USER, out, &n, max);
    for (int i = 0; i < n;) {
        if (out[i].nodisplay) {
            out[i] = out[--n];
        } else {
            i++;
        }
    }
    qsort(out, (size_t)n, sizeof(*out), by_name);
    return n;
}

int entries_desktop(desk_entry_t *out, int max)
{
    int n = 0;

    entries_read(DIR_DESKTOP, out, &n, max);
    qsort(out, (size_t)n, sizeof(*out), by_name);
    return n;
}

static uint32_t dir_stamp(uint32_t h, const char *dir)
{
    DIR *d = opendir(dir);

    if (d == NULL) {
        return h;
    }
    for (struct dirent *de; (de = readdir(d)) != NULL;) {
        char        path[ESPIX_PATH_MAX];
        struct stat st;
        h = fnv(h, de->d_name, strlen(de->d_name));
        if (join(path, sizeof(path), dir, de->d_name) && stat(path, &st) == 0) {
            h = fnv(h, &st.st_size, sizeof(st.st_size));
            h = fnv(h, &st.st_mtime, sizeof(st.st_mtime));
        }
    }
    closedir(d);
    return h;
}

uint32_t entries_apps_stamp(void)
{
    return dir_stamp(dir_stamp(2166136261u, DIR_SYSTEM), DIR_USER);
}

uint32_t entries_desktop_stamp(void)
{
    return dir_stamp(2166136261u, DIR_DESKTOP);
}

const char *entry_glyph(const desk_entry_t *e, bool large)
{
    for (size_t i = 0; i < sizeof(s_icons) / sizeof(s_icons[0]); i++) {
        if (strcmp(s_icons[i].name, e->icon) == 0 && (s_icons[i].large || !large)) {
            return s_icons[i].glyph;
        }
    }
    return ESPIX_ICON_APP_WINDOW;
}

/*
 * Exec's words into argv, the spec's quoting undone: a word in double quotes keeps its spaces,
 * and a backslash in one escapes the next character. The first word is a program on PATH or a path.
 */
static int exec_split(const char *exec, char *buf, size_t len, char *argv[], int max)
{
    int    argc = 0;
    size_t w    = 0;

    for (const char *r = exec; *r != '\0' && argc < max;) {
        while (*r == ' ') {
            r++;
        }
        if (*r == '\0') {
            break;
        }
        argv[argc++] = &buf[w];
        bool quoted = false;
        for (; *r != '\0' && (quoted || *r != ' '); r++) {
            if (*r == '"') {
                quoted = !quoted;
            } else if (quoted && *r == '\\' && r[1] != '\0') {
                if (w + 1 < len) {
                    buf[w++] = *++r;
                }
            } else if (w + 1 < len) {
                buf[w++] = *r;
            }
        }
        if (w < len) {
            buf[w++] = '\0';
        }
    }
    argv[argc] = NULL;
    return argc;
}

static void program_path(const char *word, char *path, size_t len)
{
    if (strchr(word, '/') != NULL) {
        strlcpy(path, word, len);
    } else {
        snprintf(path, len, "/bin/%s", word);
    }
}

/* fopen, not access(): LittleFS never implemented access(). */
bool entry_installed(const desk_entry_t *e)
{
    char  buf[sizeof(e->exec)], path[ESPIX_PATH_MAX];
    char *argv[ENTRY_ARGS + 1];

    if (exec_split(e->exec, buf, sizeof(buf), argv, ENTRY_ARGS) == 0) {
        return false;
    }
    program_path(argv[0], path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    fclose(f);
    return true;
}

void entry_launch(const desk_entry_t *e)
{
    if (e->terminal) {
        terminal_open(e->exec);
        return;
    }
    char  buf[sizeof(e->exec)], path[ESPIX_PATH_MAX];
    char *argv[ENTRY_ARGS + 1];
    const int argc = exec_split(e->exec, buf, sizeof(buf), argv, ENTRY_ARGS);

    if (argc == 0) {
        return;
    }
    program_path(argv[0], path, sizeof(path));
    argv[0] = path;
    desk_launch(argc, argv, e->stop);
}

void entry_open_file(const char *path)
{
    if (path == NULL) {
        return;
    }
    const char *slash = strrchr(path, '/');
    char        id[sizeof(((desk_entry_t *)0)->id)];
    desk_entry_t *e = heap_caps_malloc(sizeof(*e), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (e == NULL) {
        return;
    }
    if (entry_id(slash != NULL ? slash + 1 : path, id, sizeof(id)) && entry_load(path, id, e)) {
        entry_launch(e);
    } else {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: not an application's entry", path);
    }
    heap_caps_free(e);
}
