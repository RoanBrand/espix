/*
 * The kernel's half of an app's POSIX calls: espix_syscall(), which libespix calls
 * for every syscall on the S3 (a U-mode app traps instead), /dev/log, which puts
 * what syslog() sends there in the kernel log, and the interface list getifaddrs() reads.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "esp_elf.h"

#include "espix_kernel.h"
#include "espix_proc_priv.h"
#include "espix_posix.h"

#define TAG "abi"

static espix_klog_level_t level_of(int priority)
{
    switch (LOG_PRI(priority)) {
    case LOG_EMERG:
    case LOG_ALERT:
    case LOG_CRIT:
    case LOG_ERR:
        return ESPIX_KLOG_ERROR;
    case LOG_WARNING:
        return ESPIX_KLOG_WARN;
    case LOG_DEBUG:
        return ESPIX_KLOG_DEBUG;
    default:
        return ESPIX_KLOG_INFO;
    }
}

/* A message as every libc sends it: "<pri>Mmm dd hh:mm:ss tag[pid]: text", of which only the text is always there. */
static void syslog_sink(char *text, size_t len, const struct espix_ucred *who)
{
    (void)len;
    enum { STAMP = 16 };
    char  tag[48 + ESPIX_PROC_NAME_MAX] = "";
    char *p   = text;
    int   pri = LOG_NOTICE;
    if (*p == '<') {
        pri = (int)strtol(p + 1, &p, 10);
        p += *p == '>';
    }
    if (strlen(p) >= STAMP && p[3] == ' ' && p[6] == ' ' && p[9] == ':' && p[12] == ':' && p[STAMP - 1] == ' ') {
        p += STAMP;
    }
    const size_t n = strcspn(p, ": \n");
    if (p[n] == ':' && p[n + 1] == ' ') {
        snprintf(tag, 48, "%.*s", (int)n, p);
        p += n + 2;
    }
    if (tag[0] == '\0' || tag[0] == '[') {
        char name[ESPIX_PROC_NAME_MAX] = "";
        (void)espix_proc_name_of(who->pid, name, sizeof(name));
        memmove(tag + strlen(name), tag, strlen(tag) + 1);
        memcpy(tag, name, strlen(name));
    }
    for (char *line; (line = strsep(&p, "\n")) != NULL; ) {
        if (*line != '\0') {
            espix_klog(level_of(pri), tag, "%s", line);
        }
    }
}

void espix_syslog_init(void)
{
    (void)espix_proc_serve_unix("/run/systemd/journal/dev-log", syslog_sink);
}

/* The syscall a POSIX app makes, by number, called directly. */
static esp_elf_symbol_table_t s_posix_syms[] = {
    { "espix_syscall", (void *)espix_posix_syscall },
    ESP_ELFSYM_END
};

static espix_proc_rtnl_fn s_rtnl;

void espix_proc_set_rtnl(espix_proc_rtnl_fn fn)
{
    s_rtnl = fn;
}

static espix_proc_ifreq_fn s_ifreq;

void espix_proc_set_ifreq(espix_proc_ifreq_fn fn)
{
    s_ifreq = fn;
}

int espix_proc_ifreq(uint32_t req, struct espix_ifreq *r)
{
    return (s_ifreq != NULL) ? s_ifreq(req, r) : -ENODEV;
}

size_t espix_proc_rtnl(const void *req, size_t len, uint32_t port, bool root, void *out, size_t cap)
{
    return (s_rtnl != NULL) ? s_rtnl(req, len, port, root, out, cap) : 0;
}

void espix_proc_abi_posix_register(void)
{
    if (esp_elf_register_symbol(s_posix_syms) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "could not publish espix_syscall to apps");
    }
}
