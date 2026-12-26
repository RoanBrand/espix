/*
 * `upgrade`: get a kernel image into /boot and hand it to the loader, which
 * installs it on the next boot; then bring that release's files. See docs/OTA.md.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_ota_ops.h"

#include "espix_cmds_priv.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_ota.h"

static const char *state_name(int state)
{
    switch ((esp_ota_img_states_t)state) {
    case ESP_OTA_IMG_NEW:            return "NEW";
    case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING_VERIFY";
    case ESP_OTA_IMG_VALID:          return "VALID";
    case ESP_OTA_IMG_INVALID:        return "INVALID";
    case ESP_OTA_IMG_ABORTED:        return "ABORTED";
    case ESP_OTA_IMG_UNDEFINED:      return "-";
    default:                         return "unknown";
    }
}

static int show_slots(espix_session_t *s)
{
    espix_ota_slot_t slots[4];
    const size_t n = espix_ota_slots(slots, sizeof(slots) / sizeof(slots[0]));

    char good[ESPIX_OTA_NAME_MAX] = {0};
    char prev[ESPIX_OTA_NAME_MAX] = {0};
    char pend[ESPIX_OTA_NAME_MAX] = {0};
    espix_ota_state(good, sizeof(good), prev, sizeof(prev), pend, sizeof(pend));

    if (n == 0) {
        espix_eprintf(s, "upgrade: no application partitions found\n");
        return 1;
    }

    espix_printf(s, "%-8s %-10s %-10s %-8s %-14s %-8s %s\n",
                 "SLOT", "OFFSET", "SIZE", "ROLE", "STATE", "VERSION", "BUILD");
    for (size_t i = 0; i < n; i++) {
        const espix_ota_slot_t *t = &slots[i];

        espix_printf(s, "%-8s 0x%06x   0x%06x   %-8s %-14s %-8s %s\n",
                     t->name, (unsigned)t->offset, (unsigned)t->size,
                     (t->role[0] != 0) ? t->role : "-",
                     state_name(t->state),
                     (t->version[0] != 0) ? t->version : "-",
                     (t->build[0] != 0) ? t->build : "-");
    }

    /* What the loader would install, which is the half a slot table cannot
     * show: images that are files until the loader writes one. */
    DIR *d = opendir(ESPIX_OTA_BOOT_DIR);
    if (d == NULL) {
        return 0;
    }

    espix_printf(s, "\n%-32s %s\n", "IMAGE", "ROLE");
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const size_t l = strlen(de->d_name);

        if (strncmp(de->d_name, "espix-", 6) != 0 || l < 5 ||
            strcmp(de->d_name + l - 4, ".bin") != 0) {
            continue;
        }
        const char *role = (strcmp(de->d_name, pend) == 0) ? "pending"
                         : (strcmp(de->d_name, good) == 0) ? "good"
                         : (strcmp(de->d_name, prev) == 0) ? "previous"
                         : "-";
        espix_printf(s, "%-32s %s\n", de->d_name, role);
    }
    closedir(d);
    return 0;
}

typedef struct {
    espix_session_t *s;
    int              last_decile;
} progress_ctx_t;

#define PROGRESS_STEP (256 * 1024)

static void report_progress(void *ctx, const char *path, size_t done,
                            size_t total)
{
    progress_ctx_t *p = ctx;

    (void)path;         /* one file at a time, and its name is printed already */

    if (total > 0) {
        const int pct = (int)((done * 100) / total);
        if (pct / 10 != p->last_decile) {
            p->last_decile = pct / 10;
            espix_printf(p->s, "\r  downloading %3d%%", pct);
        }
        if (done == total) {
            espix_printf(p->s, "\n");
        }
        return;
    }

    if (done / PROGRESS_STEP != 0) {
        espix_printf(p->s, "\r  %u KiB downloaded", (unsigned)(done / 1024));
    }
}

/* One line a file. */
static void report_file(void *ctx, const char *path, size_t done, size_t total)
{
    progress_ctx_t *p = ctx;

    if (total > 0 && done == total) {
        espix_printf(p->s, "  %s\n", path);
    }
}

/* Last path component of a URL, without any query or fragment. */
static void url_basename(const char *url, char *out, size_t len)
{
    const char *p = strrchr(url, '/');
    p = (p != NULL) ? p + 1 : url;

    size_t i = 0;
    while (p[i] != 0 && p[i] != '?' && p[i] != '#' && i + 1 < len) {
        out[i] = p[i];
        i++;
    }
    out[i] = 0;
    if (i == 0) {
        strlcpy(out, "kernel.bin", len);
    }
}

/* Download, verify, queue: the tail every install path shares. */
static int fetch_and_queue(espix_session_t *s, const char *url, const char *name,
                           const char *sha256)
{
    char err[192];
    progress_ctx_t p = { .s = s, .last_decile = -1 };

    espix_printf(s, "upgrade: fetching %s\n", url);
    const esp_err_t e = espix_ota_download(url, name, sha256,
                                           report_progress, &p, err, sizeof(err));
    if (e != ESP_OK) {
        espix_eprintf(s, "upgrade: %s\n", (err[0] != 0) ? err : esp_err_to_name(e));
        return 1;
    }
    espix_printf(s, "upgrade: %s\n", err);

    if (espix_ota_queue(name, err, sizeof(err)) != ESP_OK) {
        espix_eprintf(s, "upgrade: %s\n", (err[0] != 0) ? err : "cannot queue it");
        return 1;
    }
    espix_printf(s, "upgrade: %s; run 'reboot' to install it\n", err);
    return 0;
}

static bool confirmed(espix_session_t *s, bool assume_yes)
{
    if (assume_yes) {
        return true;
    }
    char ans[8];
    if (s == NULL || s->read_line == NULL ||
        s->read_line(s, "Proceed? [y/N] ", ans, sizeof(ans)) < 0) {
        espix_eprintf(s, "upgrade: no answer\n");
        return false;
    }
    if (ans[0] != 'y' && ans[0] != 'Y') {
        espix_printf(s, "upgrade: cancelled\n");
        return false;
    }
    return true;
}

/* The running release's programs, libraries and loader. */
static int update_files(espix_session_t *s, const espix_ota_manifest_t *m, bool check_only,
                        bool assume_yes)
{
    espix_printf(s, "espix %s is running, but not yet with its programs and libraries\n",
                 m->version);
    if (check_only) {
        return 100;
    }
    if (!confirmed(s, assume_yes)) {
        return 1;
    }

    char err[192];
    unsigned changed = 0;
    progress_ctx_t p = { .s = s, .last_decile = -1 };
    if (espix_ota_files_update(m, false, report_file, &p, &changed, err, sizeof(err)) != ESP_OK) {
        espix_eprintf(s, "upgrade: %s\n", err);
        return 1;
    }
    espix_printf(s, "upgrade: %u files updated\n", changed);
    return 0;
}

/* Room in /boot for the new image, asking before the only way back is given up. */
static bool make_room(espix_session_t *s, size_t size, bool assume_yes)
{
    if (espix_ota_make_room(size, false)) {
        return true;
    }
    if (assume_yes) {
        espix_eprintf(s, "upgrade: no room beside the running kernel's copy in /boot; "
                         "without -y, upgrade offers to go on without it\n");
        return false;
    }
    espix_printf(s, "There is no room beside the running kernel's copy in /boot. Without the copy "
                    "an\nupdate that does not start needs a flash over serial.\n");
    if (!confirmed(s, false)) {
        return false;
    }
    if (!espix_ota_make_room(size, true)) {
        espix_eprintf(s, "upgrade: still no room: %u KB are needed on /\n",
                      (unsigned)(size / 1024));
        return false;
    }
    return true;
}

static bool update_loader(espix_session_t *s, const espix_ota_manifest_t *m)
{
    progress_ctx_t p = { .s = s, .last_decile = -1 };
    unsigned changed;
    char err[192];

    if (m->files[0] != 0 &&
        espix_ota_files_update(m, true, report_file, &p, &changed, err, sizeof(err)) != ESP_OK) {
        espix_eprintf(s, "upgrade: %s\n", err);
        return false;
    }
    return true;
}

/* The new kernel is larger than this board's slot. */
static int grow_slot(espix_session_t *s, const espix_ota_manifest_t *m, bool assume_yes)
{
    const size_t slot = espix_ota_slot_size();
    char why[64];

    if (m->slot < m->size || m->files[0] == 0) {
        espix_eprintf(s, "upgrade: its kernel needs %u KB and this board's slot has %u; it takes "
                         "a flash over serial\n", (unsigned)(m->size / 1024),
                      (unsigned)(slot / 1024));
        return 1;
    }
    if (espix_ota_grow_failed(why, sizeof(why))) {
        espix_printf(s, "The last try to make room for its kernel failed: %s.\n", why);
    }
    espix_printf(s, "Its kernel is larger than this board has room for. The next restart makes "
                    "that room by\nmoving / up %u KB, which takes a minute or two; 'upgrade' "
                    "once more then installs it.\n", (unsigned)((m->slot - slot) / 1024));
    if (!confirmed(s, assume_yes)) {
        return 1;
    }
    if (!espix_ota_make_room(m->slot - slot, false)) {
        espix_eprintf(s, "upgrade: / is too full to get smaller; free %u KB\n",
                      (unsigned)((m->slot - slot) / 1024));
        return 1;
    }
    if (!update_loader(s, m)) {
        return 1;
    }
    const esp_err_t e = espix_ota_grow_slot(m->slot);
    if (e != ESP_OK) {
        espix_eprintf(s, "upgrade: cannot ask the loader: %s\n", esp_err_to_name(e));
        return 1;
    }
    espix_printf(s, "upgrade: run 'reboot' to start\n");
    return 0;
}

/* The repo half: check the manifest, then download what it points at. */
static int run_manifest_into(espix_session_t *s, espix_ota_manifest_t *m, bool check_only,
                             bool assume_yes)
{
    const char *src = espix_ota_source();
    char err[192];

    espix_printf(s, "upgrade: checking %s\n", src);

    /* Say why before trying, rather than after a long timeout: with no default
     * route there is nothing to reach and the reason is knowable here. */
    char ifname[ESPIX_IF_NAME_MAX];
    uint32_t gw;
    if (!espix_net_default_route(ifname, sizeof(ifname), &gw)) {
        espix_eprintf(s, "upgrade: no route to the network\n");
        return 1;
    }

    const esp_err_t e = espix_ota_check(src, m, err, sizeof(err));
    if (e != ESP_OK) {
        espix_eprintf(s, "upgrade: %s\n", (err[0] != '\0') ? err : esp_err_to_name(e));
        return 1;
    }

    switch (espix_ota_compare(m->version, m->build)) {
    case ESPIX_OTA_UPDATE_UP_TO_DATE:
        if (m->files[0] != 0 && strcmp(m->build, espix_build_id()) == 0 &&
            !espix_ota_files_current()) {
            return update_files(s, m, check_only, assume_yes);
        }
        espix_printf(s, "espix %s is up to date (build %s)\n",
                     espix_version(), espix_build_id());
        return 0;
    case ESPIX_OTA_UPDATE_UNKNOWN:
        espix_eprintf(s, "upgrade: cannot tell whether %s is newer\n", m->version);
        return 1;
    default:
        break;
    }

    espix_printf(s, "update available: espix %s", m->version);
    if (m->build[0] != '\0') {
        espix_printf(s, " (build %.9s)", m->build);
    }
    espix_printf(s, "\n");

    if (check_only) {
        return 100;         /* dnf check-update's "updates are available" */
    }

    if (!espix_ota_meets_min(m)) {
        espix_eprintf(s, "upgrade: this update needs espix %s or newer; this is %s\n",
                      m->min_version, espix_version());
        return 1;
    }

    if (m->size > espix_ota_slot_size()) {
        return grow_slot(s, m, assume_yes);
    }

    if (!confirmed(s, assume_yes) || !make_room(s, m->size, assume_yes) || !update_loader(s, m)) {
        return 1;
    }

    char name[ESPIX_OTA_NAME_MAX];
    if (m->build[0] != '\0') {
        snprintf(name, sizeof(name), "espix-%s-%.9s.bin", m->version, m->build);
    } else {
        snprintf(name, sizeof(name), "espix-%s.bin", m->version);
    }
    const int rc = fetch_and_queue(s, m->url, name, m->sha256);
    if (rc == 0 && m->files[0] != 0) {
        espix_printf(s, "After that, 'upgrade' once more brings its programs and libraries.\n");
    }
    return rc;
}

static int run_manifest(espix_session_t *s, bool check_only, bool assume_yes)
{
    espix_ota_manifest_t *m = heap_caps_malloc_prefer(sizeof(*m), 2, MALLOC_CAP_SPIRAM,
                                                      MALLOC_CAP_DEFAULT);
    if (m == NULL) {
        espix_eprintf(s, "upgrade: out of memory\n");
        return 1;
    }
    const int rc = run_manifest_into(s, m, check_only, assume_yes);
    free(m);
    return rc;
}

static int cmd_upgrade(espix_session_t *s, int argc, char **argv)
{
    if (!espix_ota_enabled()) {
        espix_eprintf(s, "upgrade: this build has no firmware update support\n");
        return 1;
    }

    if (argc == 2 && strcmp(argv[1], "--slots") == 0) {
        return show_slots(s);
    }
    if (argc == 2 && strcmp(argv[1], "--check") == 0) {
        return run_manifest(s, true, false);
    }

    if (s == NULL || s->uid != 0) {
        espix_eprintf(s, "upgrade: only root can install a firmware image\n");
        return 1;
    }

    if (!espix_ota_available()) {
        espix_eprintf(s, "upgrade: this image has no loader slot (ota1) to install from\n");
        return 1;
    }

    if (argc == 1) {
        return run_manifest(s, false, false);
    }
    if (argc == 2 && (strcmp(argv[1], "-y") == 0 || strcmp(argv[1], "--yes") == 0)) {
        return run_manifest(s, false, true);
    }

    if (argc == 3 && strcmp(argv[1], "--file") == 0) {
        char err[192];

        /*
         * A path, not a name: the loader installs the image from where it is,
         * so nothing is copied into /boot. It reads only the root filesystem,
         * so a file on a mounted disk would be queued and silently skipped.
         */
        char abs[ESPIX_PATH_MAX];
        if (espix_fs_resolve(s->cwd, argv[2], abs, sizeof(abs)) != ESP_OK) {
            espix_eprintf(s, "upgrade: %s: bad path\n", argv[2]);
            return 1;
        }
        if (!espix_fs_on_rootfs(abs)) {
            espix_eprintf(s, "upgrade: %s: not on the root filesystem, the only "
                             "one the loader can read; copy it to /tmp\n", abs);
            return 1;
        }

        FILE *f = fopen(abs, "rb");
        if (f == NULL) {
            espix_eprintf(s, "upgrade: %s: cannot read it\n", abs);
            return 1;
        }

        /* The application magic, so a truncated upload is refused here rather
         * than by the loader at the next boot. The loader verifies properly;
         * this only catches the obvious. */
        uint8_t magic = 0;
        const size_t got = fread(&magic, 1, 1, f);
        fclose(f);

        if (got != 1 || magic != 0xE9) {
            espix_eprintf(s, "upgrade: %s: not a firmware image\n", abs);
            return 1;
        }

        if (espix_ota_queue(abs, err, sizeof(err)) != ESP_OK) {
            espix_eprintf(s, "upgrade: %s\n", (err[0] != 0) ? err : "cannot queue it");
            return 1;
        }
        espix_printf(s, "upgrade: %s; run 'reboot' to install it\n", err);
        return 0;
    }

    if (argc == 2 && strcmp(argv[1], "--rollback") == 0) {
        char name[ESPIX_OTA_NAME_MAX];
        char err[192];

        if (!espix_ota_previous(name, sizeof(name))) {
            espix_eprintf(s, "upgrade: there is no previous image to roll back to\n");
            return 1;
        }
        espix_printf(s, "upgrade: rolling back to %s\n", name);
        if (espix_ota_queue(name, err, sizeof(err)) != ESP_OK) {
            espix_eprintf(s, "upgrade: %s\n", (err[0] != 0) ? err : "cannot queue it");
            return 1;
        }
        espix_printf(s, "upgrade: %s; run 'reboot' to install it\n", err);
        return 0;
    }

    if (argc == 2 && argv[1][0] != '-') {
        char name[ESPIX_OTA_NAME_MAX];
        url_basename(argv[1], name, sizeof(name));
        return fetch_and_queue(s, argv[1], name, NULL);
    }

    espix_eprintf(s, "usage: upgrade [-y|--check] | --slots | --file <path> | "
                     "--rollback | <url>\n");
    return 1;
}

static espix_cmd_t s_ota_cmds[] = {
    { .name = "upgrade", .fn = cmd_upgrade,
      .help = "update the kernel, then its programs and libraries",
      .usage = "upgrade [-y|--check] | --slots | --file <path> | --rollback | <url>",
      .stack = 10240,

      /*
       * Queueing ends in esp_ota_set_boot_partition(), which validates the
       * loader slot first: image_validate() -> esp_image_verify() mmaps the
       * partition's first page (0x20000, 64K on this part). Mapping rewrites
       * the MMU, and that is done with the external-memory cache frozen -- so
       * the stack under it has to be internal RAM.
       */
      .internal_stack = true },
};

void espix_cmds_register_ota(void)
{
    espix_cmds_register_table(s_ota_cmds,
                              sizeof(s_ota_cmds) / sizeof(s_ota_cmds[0]));
}
