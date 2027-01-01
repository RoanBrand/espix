/* What of pkg is this board's: its files' owners and modes, its network, and what it has to offer. */
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_psram.h"
#include "sdkconfig.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_net.h"
#include "espix_svc.h"
#include "espix_syscall.h"
#include "pkg.h"

#define STR_(x) #x
#define STR(x)  STR_(x)

static atomic_flag s_busy = ATOMIC_FLAG_INIT;

bool pkg_os_lock(void)
{
    return !atomic_flag_test_and_set(&s_busy);
}

void pkg_os_unlock(void)
{
    atomic_flag_clear(&s_busy);
}

esp_err_t espix_pkg_init(void)
{
    pkg_finish_cut();
    return ESP_OK;
}

const char *pkg_arch(void)
{
    return CONFIG_IDF_TARGET;
}

bool pkg_board(pkg_list_t *l)
{
    static char has[96];
    pkg_t *const p  = pkg_add(l);
    int          n  = snprintf(has, sizeof(has), "espix-abi-" STR(ESPIX_ABI_VERSION));

#if CONFIG_SPIRAM
    n += snprintf(has + n, sizeof(has) - (size_t)n, ", psram-mb (= %u)", (unsigned)(esp_psram_get_size() >> 20));
#endif
#if CONFIG_ESPIX_UMODE
    n += snprintf(has + n, sizeof(has) - (size_t)n, ", mmu");
#endif
    (void)n;
    if (p != NULL) {
        *p = (pkg_t){ .name = "espix", .version = espix_version(), .arch = "all", .provides = has, .essential = true };
    }
    return p != NULL;
}

int pkg_os_lstat(const char *path, uint32_t *mode, bool *kernels)
{
    struct stat st;

    if (espix_fs_lstat(path, &st) != 0) {
        return -1;
    }
    *mode = st.st_mode;
    if (kernels != NULL) {
        *kernels = espix_fs_is_kernel(&st);
    }
    return 0;
}

int pkg_os_symlink(const char *target, const char *path)
{
    return espix_fs_symlink(target, path);
}

bool pkg_os_attrs(const char *path, unsigned mode, unsigned uid, unsigned gid, bool link)
{
    return link ? espix_fs_lchown(path, (uint16_t)uid, (uint16_t)gid) == ESP_OK
                : espix_fs_chown(path, (uint16_t)uid, (uint16_t)gid) == ESP_OK && espix_fs_chmod(path, mode) == ESP_OK;
}

uint64_t pkg_os_free(void)
{
    espix_fs_info_t i = { 0 };

    return (espix_fs_stat_root(&i) == ESP_OK) ? (uint64_t)(i.total_bytes - i.used_bytes) : 0;
}

bool pkg_os_sha256(const char *path, char out[65])
{
    return espix_net_sha256_file(path, 0, out);
}

const char *pkg_os_cache(size_t size)
{
    uint64_t total, avail;

    espix_fs_stat_mem(&total, &avail);
    return (avail > (uint64_t)size + (1u << 20)) ? "/run" : PKG_DIR;
}

static bool copy(const char *from, const char *to)
{
    FILE *const in = fopen(from, "rb"), *const out = (in != NULL) ? fopen(to, "wb") : NULL;
    char *const buf = espix_any_malloc(4096);
    bool        ok  = out != NULL && buf != NULL;

    for (size_t n; ok && (n = fread(buf, 1, 4096, in)) > 0; ) {
        ok = fwrite(buf, 1, n, out) == n;
    }
    ok = ok && !ferror(in);
    free(buf);
    if (in != NULL) {
        fclose(in);
    }
    return out != NULL && fclose(out) == 0 && ok;
}

bool pkg_os_fetch(const espix_pkg_ui_t *ui, const char *url, const char *path, const char *sha256, char *err, size_t len)
{
    espix_fetch_info_t   info = { 0 };
    espix_fetch_status_t st;

    if (url[0] == '/') {
        char is[65];
        st = !copy(url, path)                                                                 ? ESPIX_FETCH_NO_NET
           : (sha256 != NULL && (!pkg_os_sha256(path, is) || strcasecmp(is, sha256) != 0)) ? ESPIX_FETCH_BAD_HASH
                                                                                             : ESPIX_FETCH_OK;
    } else {
        st = espix_net_fetch(url, path, sha256, ui->progress, ui->ctx, &info);
    }
    snprintf(err, len, "%s: %s", url,
             st == ESPIX_FETCH_NO_ROOM    ? "no room for it"
             : st == ESPIX_FETCH_IO       ? strerror(info.err)
             : st == ESPIX_FETCH_BAD_HASH ? "it is not what the index says"
             : info.http_status >= 400    ? "the server has none (sudo pkg update may know a newer one)"
                                          : "it could not be fetched (dmesg says why)");
    return st == ESPIX_FETCH_OK;
}

/* A new one is off. One that runs gets what is new; one that goes is stopped first. */
void pkg_os_unit(const espix_pkg_ui_t *ui, const char *name, pkg_unit_t what)
{
    espix_svc_info_t i;

    if (!espix_svc_find(name, &i)) {
        return;
    }
    const bool runs = i.state != ESPIX_SVC_INACTIVE && i.state != ESPIX_SVC_FAILED;
    if (what == PKG_UNIT_NEW && i.install && !i.enabled) {
        pkg_say(ui, "%s is not started. To have it run, now and at every boot: sudo systemctl enable --now %s\n", name, name);
    } else if (what == PKG_UNIT_CHANGED && runs) {
        espix_svc_restart(name);
    } else if (what == PKG_UNIT_GOES) {
        if (i.enabled) {
            espix_svc_enable(name, false);
        }
        if (runs && espix_svc_stop(name) == ESP_OK) {
            espix_svc_wait(name, &i);
        }
    }
}

void pkg_os_reread_units(void)
{
    espix_svc_reload();
}

void pkg_os_log(const char *text)
{
    espix_klog(ESPIX_KLOG_INFO, "pkg", "%s", text);
}
