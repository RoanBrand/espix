/*
 * /etc/fstab: where a disk's volumes are mounted when it is attached. docs/USB-HOST.md has the format.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "espix_auth.h"
#include "espix_kernel.h"
#include "espix_mount.h"
#include "espix_mount_priv.h"

#define TAG "fstab"

#define FSTAB_PATH "/etc/fstab"

/* The device column is wider than a name: "PARTUUID=" and eleven bytes of identity is 20. */
#define FIELD_MAX 24

/* Who gets a volume whose line names nobody: nobody is logged in to be asked, and it is not root's. */
#define DEFAULT_OWNER "esp"

/* All commented out: nothing is mounted until someone says so. */
static const char TEMPLATE[] =
    "# espix fstab -- not Linux's.\n"
    "#\n"
    "#   <device>       <mount point>   [owner]   [options]\n"
    "#\n"
    "# device       sda1, sd*1, or an identity blkid prints: LABEL=, UUID=, PARTUUID=\n"
    "# mount point  %s becomes the device name\n"
    "# owner        an account name, a uid, or - for root; " DEFAULT_OWNER " if left out\n"
    "# options      comma-separated, as Linux writes them: noauto, ro, rw, nosuid, noexec,\n"
    "#              uid=, gid=, umask=; an ext volume is read-only unless rw is given\n"
    "#\n"
    "# An identity must match exactly one volume.\n"
    "#\n"
    "#   sd*1   /media/%s   esp\n"
    "#   sda4   /srv/backup -        noauto\n"
    "#   sda2   /media/%s   -        ro\n";

/* `*` matches any run of characters, and that is the whole pattern language. */
static bool glob(const char *pat, const char *name)
{
    while (*pat != '\0') {
        if (*pat == '*') {
            pat++;
            if (*pat == '\0') {
                return true;
            }
            for (const char *p = name; *p != '\0'; p++) {
                if (glob(pat, p)) {
                    return true;
                }
            }
            return false;
        }
        if (*name == '\0' || *pat != *name) {
            return false;
        }
        pat++;
        name++;
    }
    return *name == '\0';
}

/* Whether the device column means this volume; `identity` says that it names one by what blkid prints. */
static bool matches(const char *field, const char *name, const char *label, const char *uuid, const char *partuuid,
                    bool *identity)
{
    const struct {
        const char *key, *value;
    } ids[] = { { "LABEL=", label }, { "UUID=", uuid }, { "PARTUUID=", partuuid } };

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        const size_t n = strlen(ids[i].key);
        if (strncmp(field, ids[i].key, n) == 0) {
            *identity = true;
            return ids[i].value[0] != '\0' && strcasecmp(field + n, ids[i].value) == 0;
        }
    }
    return glob(field, name);
}

/* An owner field: an account's name, a number, or `-` for root. */
static bool owner_of(const char *word, uint16_t *uid, uint16_t *gid)
{
    char *end = NULL;
    const unsigned long n = (strcmp(word, "-") == 0) ? 0 : strtoul(word, &end, 10);
    if (end == NULL || (end != word && *end == '\0' && n < UINT16_MAX)) {
        *uid = *gid = (uint16_t)n;
        return true;
    }
    espix_user_t u;
    if (espix_auth_lookup(word, &u) != ESP_OK) {
        return false;
    }
    *uid = u.uid;
    *gid = u.gid;
    return true;
}

/* The mount point, with `%s` replaced by the device's name; false when that is too long. Not by printf: the format is a file's. */
static bool point_for(char out[ESPIX_PATH_MAX], const char *tmpl, const char *name)
{
    const char *const at = strstr(tmpl, "%s");
    const size_t head = (at != NULL) ? (size_t)(at - tmpl) : strlen(tmpl);

    if (head + ((at != NULL) ? strlen(name) + strlen(at + 2) : 0) >= ESPIX_PATH_MAX) {
        return false;
    }
    memcpy(out, tmpl, head);
    out[head] = '\0';
    if (at != NULL) {
        strcat(out, name);
        strcat(out, at + 2);
    }
    return true;
}

/* Make every directory of `path` that is missing. */
static bool make_dirs(char *path)
{
    for (char *p = strchr(path + 1, '/'); p != NULL; p = strchr(p + 1, '/')) {
        *p = '\0';
        const bool ok = mkdir(path, 0755) == 0 || errno == EEXIST;
        *p = '/';
        if (!ok) {
            return false;
        }
    }
    return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static void mount_one(const char *name, const char *point, const espix_mount_opts_t *o)
{
    char        path[ESPIX_PATH_MAX], dev[sizeof("/dev/") + ESPIX_USB_NAME_MAX];
    struct stat st;

    snprintf(dev, sizeof(dev), "/dev/%s", name);
    if (point[0] != '/' || !point_for(path, point, name)) {
        return;
    }
    /* A point that is named outright is the user's to make. */
    if (stat(path, &st) != 0 && strstr(point, "%s") != NULL && make_dirs(path)) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: created the mount point", path);
    }
    const int r = espix_mount(dev, path, o, 0);
    if (r == 0) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "mounted %s at %s", dev, path);
    } else {
        espix_klog(ESPIX_KLOG_WARN, TAG, "cannot mount %s at %s: %s", dev, path, strerror(-r));
    }
}

static void apply_line(char *line, const espix_usb_dev_t *disk)
{
    char field[FIELD_MAX], point[ESPIX_PATH_MAX], owner[ESPIX_USER_MAX] = DEFAULT_OWNER, opts[64] = "";

    line[strcspn(line, "#")] = '\0';
    if (sscanf(line, "%23s %127s %16s %63s", field, point, owner, opts) < 2) {
        return;
    }

    espix_mount_opts_t o = { .fmask = 022, .dmask = 022 };
    if (!owner_of(owner, &o.uid, &o.gid)) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no such account: %s", owner);
        return;
    }
    char *rest = NULL;
    for (char *opt = strtok_r(opts, ",", &rest); opt != NULL; opt = strtok_r(NULL, ",", &rest)) {
        if (strcmp(opt, "noauto") == 0) {
            return;
        }
        if (!espix_mount_option(&o, opt)) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s: option %s is not known; skipped", field, opt);
        }
    }
    o.remount = false;
    o.user    = o.uid;

    /* The disk itself, which has a filesystem when it has no table, and then its partitions. */
    bool hit[1 + ESPIX_USB_MAX_PARTS] = { false }, identity = false;
    int  hits = 0;
    for (size_t i = 0; i <= disk->nparts; i++) {
        const espix_usb_part_t *const p = (i == 0) ? NULL : &disk->parts[i - 1];
        hit[i] = (p == NULL) ? matches(field, disk->name, disk->label, disk->uuid, "", &identity)
                             : matches(field, p->name, p->label, p->uuid, p->partuuid, &identity);
        hits += hit[i];
    }
    if (identity && hits > 1) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s matches %d volumes; mounting none", field, hits);
        return;
    }
    for (size_t i = 0; i <= disk->nparts; i++) {
        if (hit[i]) {
            mount_one((i == 0) ? disk->name : disk->parts[i - 1].name, point, &o);
        }
    }
}

void espix_fstab_apply(const espix_usb_dev_t *disk)
{
    FILE *f = fopen(FSTAB_PATH, "r");
    if (f == NULL) {
        f = fopen(FSTAB_PATH, "w");
        if (f != NULL) {
            fputs(TEMPLATE, f);
            fclose(f);
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s: written, with the examples commented out", FSTAB_PATH);
        }
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f) != NULL) {
        apply_line(line, disk);
    }
    fclose(f);
}
