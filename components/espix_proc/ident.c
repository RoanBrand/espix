/*
 * The calling process's identity, for the kernel and the syscall layer. espix
 * keeps one uid and one gid per process, with no saved set, so uid and euid are
 * the same number and root giving up its uid gives it up for good.
 */

#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_proc.h"
#include "espix_proc_priv.h"

/* A task that is not a process: never 0, which would say "you are root". */
#define IDENT_UNKNOWN 65534

static uint16_t ident_uid(void)
{
    uint16_t uid = 0;
    return espix_proc_cred_of_task(xTaskGetCurrentTaskHandle(), &uid, NULL, NULL, NULL) ? uid : IDENT_UNKNOWN;
}

static uint16_t ident_gid(void)
{
    uint16_t gid = 0;
    return espix_proc_cred_of_task(xTaskGetCurrentTaskHandle(), NULL, &gid, NULL, NULL) ? gid : IDENT_UNKNOWN;
}

uid_t getuid(void)  { return (uid_t)ident_uid(); }
uid_t geteuid(void) { return (uid_t)ident_uid(); }
gid_t getgid(void)  { return (gid_t)ident_gid(); }
gid_t getegid(void) { return (gid_t)ident_gid(); }

/* The caller's slot when it holds its own credentials; a shell's and a builtin's are its session's. */
static espix_proc_slot_t *cred_self(void)
{
    espix_proc_slot_t *const s = espix_proc_self();
    if (s == NULL || s->info.kind == ESPIX_PROC_SESSION || s->info.kind == ESPIX_PROC_BUILTIN) {
        return NULL;
    }
    return s;
}

static int set_id(uint32_t id, bool is_gid)
{
    if (id >= 0xFFFF) {
        return -EINVAL;
    }
    espix_proc_slot_t *const s = cred_self();
    if (s == NULL) {
        return -EPERM;
    }
    int r = 0;
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    uint16_t *const field = is_gid ? &s->info.gid : &s->info.uid;
    if (s->info.uid == 0 || id == *field) {
        *field = (uint16_t)id;
    } else {
        r = -EPERM;
    }
    xSemaphoreGive(g_espix_proc_lock);
    return r;
}

int espix_proc_setuid(uint32_t uid) { return set_id(uid, false); }
int espix_proc_setgid(uint32_t gid) { return set_id(gid, true); }

int espix_proc_setgroups(int n, const uint32_t *groups)
{
    espix_proc_slot_t *const s = cred_self();
    if (s == NULL || s->info.uid != 0) {
        return -EPERM;
    }
    if (n < 0 || n > ESPIX_NGROUPS_MAX) {
        return -EINVAL;
    }
    uint16_t set[ESPIX_NGROUPS_MAX];
    for (int i = 0; i < n; i++) {
        if (groups[i] >= 0xFFFF) {
            return -EINVAL;
        }
        set[i] = (uint16_t)groups[i];
    }
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    /* An unlocked reader sees the old set, a shorter one, or the new one, never a mix. */
    __atomic_store_n(&s->info.ngroups, 0, __ATOMIC_RELEASE);
    memcpy(s->info.groups, set, (size_t)n * sizeof(set[0]));
    __atomic_store_n(&s->info.ngroups, (uint8_t)n, __ATOMIC_RELEASE);
    xSemaphoreGive(g_espix_proc_lock);
    return 0;
}
