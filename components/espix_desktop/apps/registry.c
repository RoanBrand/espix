/*
 * The apps the desktop ships with, by name: what the start menu lists, what `desktop open`
 * takes, and which app opens which kind of file. Adding an app is a row here.
 */

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "espix_icons.h"
#include "espix_kernel.h"

#include "desk.h"

static const char *const s_text[]  = { "txt", "md", "c", "h", "py", "sh", "conf", "json", "log",
                                       "csv", "ini", "service", NULL };
static const char *const s_image[] = { "jpg", "jpeg", NULL };
static const char *const s_audio[] = { "mp3", "wav", "aac", "flac", NULL };
static const char *const s_video[] = { "mjpg", "mjpeg", "avi", NULL };
static const char *const s_entry[] = { "desktop", NULL };

static void editor_open(const char *path);

static const desk_app_t s_apps[] = {
    { "files",    "Files",    ESPIX_ICON_FOLDER,    true,  NULL,    files_open },
    { "terminal", "Terminal", ESPIX_ICON_TERMINAL,  true,  NULL,    terminal_open },
    { "settings", "Settings", ESPIX_ICON_SETTINGS,  true,  NULL,    settings_open },
    { "about",    "About",    ESPIX_ICON_INFO,      true,  NULL,    about_open },
    { "editor",   "Editor",   ESPIX_ICON_FILE_TEXT, false, s_text,  editor_open },
    { "photo",    "Photo",    ESPIX_ICON_IMAGE,     false, s_image, photo_open },
    { "music",    "Music",    ESPIX_ICON_MUSIC,     false, s_audio, music_open },
    { "video",    "Video",    ESPIX_ICON_FILM,      false, s_video, video_open },
    { "launch",   "Launch",   ESPIX_ICON_APP_WINDOW, false, s_entry, entry_open_file },
};
#define APP_N (sizeof(s_apps) / sizeof(s_apps[0]))

/* A text file in nano, in a terminal of its own. */
static void editor_open(const char *path)
{
    char cmd[ESPIX_PATH_MAX + 16];

    if (path == NULL) {
        terminal_open("nano");
        return;
    }
    snprintf(cmd, sizeof(cmd), "nano '%s'", path);
    terminal_open(cmd);
}

const desk_app_t *apps_all(size_t *n)
{
    *n = APP_N;
    return s_apps;
}

const desk_app_t *apps_find(const char *name)
{
    for (size_t i = 0; i < APP_N; i++) {
        if (strcmp(s_apps[i].name, name) == 0) {
            return &s_apps[i];
        }
    }
    return NULL;
}

bool apps_open_file(const char *path)
{
    const char *dot = strrchr(path, '.');

    if (dot == NULL || strchr(dot, '/') != NULL) {
        return false;
    }
    for (size_t i = 0; i < APP_N; i++) {
        for (const char *const *e = s_apps[i].exts; e != NULL && *e != NULL; e++) {
            if (strcasecmp(dot + 1, *e) == 0) {
                s_apps[i].open(path);
                return true;
            }
        }
    }
    return false;
}
