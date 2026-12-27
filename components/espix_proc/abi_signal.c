/*
 * Signals and sleeps for an app without an MMU, behind the system calls (umode_sys.c); a U-mode
 * app's are umode_sig.c's, and sending, sleeping and the interval timer are the same for both.
 *
 * IDF has the signal vocabulary and no machinery, so this is from scratch. A handler here runs in
 * the app's own task, in place, at a delivery point: where the app has called into the kernel. It is
 * not asynchronous: a loop that never makes a call never sees a signal, and SIGKILL is the answer.
 */

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "private/elf_symbol.h"

#include "esp_timer.h"

#include "espix_kernel.h"
#include "espix_posix.h"
#include "linux_abi.h"
#if CONFIG_ESPIX_UMODE
#include "espix_umode.h"
#endif

#define TAG "abi"

/* Below this, a sleep is shorter than the interruption is worth: a few ticks
 * at CONFIG_FREERTOS_HZ, and IDF's usleep busy-waits under a tick
 * rather than yielding, which is behaviour worth keeping rather than
 * reimplementing. */
#define SHORT_SLEEP_US 20000

static TickType_t ticks_from_us(uint64_t us)
{
    return (TickType_t)espix_ticks_from_us(us, configTICK_RATE_HZ, portMAX_DELAY);
}

/* Block until `ticks` pass or a signal is sent. Never ends any other wait: see
 * ESPIX_NOTIFY_SIG_IDX. A token left from a signal already delivered just ends
 * one wait early, and every caller loops on its own deadline. */
static void sig_wait(TickType_t ticks)
{
    (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, ticks);
}

/* ------------------------------------------------------------------ handlers */

/* The table is made on first use, zeroed: every signal at its default. */
int espix_sig_act_set(espix_proc_slot_t *slot, int sig, const espix_sigact_t *act)
{
    espix_sigact_t *fresh = NULL;
    if (slot->sig_actions == NULL) {
        fresh = heap_caps_calloc(NSIG, sizeof(*fresh), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fresh == NULL) {
            return -ENOMEM;
        }
    }
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    if (slot->sig_actions == NULL) {
        slot->sig_actions = fresh;
        fresh = NULL;
    }
    slot->sig_actions[sig] = *act;
    slot->sig_actions[sig].mask &= ~ESPIX_SIG_UNCATCHABLE;
    xSemaphoreGive(g_espix_proc_lock);
    free(fresh);
    return 0;
}

static bool in_user_mode(const espix_um_thread_t *t)
{
    return t->proc->as != NULL;
}

/*
 * sa_mask, SA_NODEFER, SA_RESETHAND and SA_SIGINFO are honoured around the
 * handler (run_handler() in proc.c), and SA_RESTART by a wait for a child: the other
 * calls a signal ends here are sleeps and polls, which POSIX never restarts.
 */
int32_t espix_sig_action(espix_um_thread_t *t, int sig, const espix_sigact_t *act, espix_sigact_t *old)
{
    const espix_sigmask_t bit = espix_sigbit(sig);
    if (bit == 0 || (act != NULL && (bit & ESPIX_SIG_UNCATCHABLE))) {
        return -EINVAL;
    }
    *old = espix_sig_act(t->slot, sig);
    if (act == NULL) {
        return 0;
    }
    const int r = espix_sig_act_set(t->slot, sig, act);
#if CONFIG_ESPIX_UMODE
    if (r == 0 && in_user_mode(t)) {
        espix_um_sig_discard(t, sig);
    }
#endif
    return r;
}

/* A fault's code is 1 for every signal one raises: SEGV_MAPERR, BUS_ADRALN, ILL_ILLOPC, FPE_INTDIV, TRAP_BRKPT. */
struct espix_siginfo espix_siginfo_fault(int sig, uint32_t addr)
{
    return (struct espix_siginfo){ .signo = sig, .code = 1, .addr = addr };
}

struct espix_siginfo espix_siginfo_from(int sig, const espix_sigfrom_t *from)
{
    return (struct espix_siginfo){ .signo = sig, .code = from->code, .pid = from->pid, .uid = from->uid,
                                   .status = from->value };
}

/* ------------------------------------------------------- on their way to a process */

struct espix_sig_note {
    struct espix_sig_note *next;
    espix_um_thread_t     *to;      /* the one thread it is for, or NULL */
    int                    sig;
    espix_sigfrom_t        from;
};

#define SIG_RTMIN 32

bool espix_sig_post_locked(espix_proc_slot_t *slot, espix_um_thread_t *to, int sig, const espix_sigfrom_t *from)
{
    volatile espix_sigmask_t *const set = (to != NULL) ? &to->sig_pending : &slot->sig_pending;
    /* Another of these is the same one; and only an app takes them, while it lives. */
    if (!(sig < SIG_RTMIN && (*set & espix_sigbit(sig))) && slot->app != NULL && !slot->released) {
        struct espix_sig_note **at = &slot->sig_notes;
        int n = 0;
        for (; *at != NULL; at = &(*at)->next) {
            n++;
        }
        struct espix_sig_note *const note = (n < ESPIX_SIG_QUEUE_MAX) ? heap_caps_malloc(sizeof(*note), MALLOC_CAP_SPIRAM) : NULL;
        if (note != NULL) {
            *note = (struct espix_sig_note){ .to = to, .sig = sig, .from = *from };
            *at = note;
        } else if (sig >= SIG_RTMIN && from->code < 0) {
            return false;
        }
    }
    *set |= espix_sigbit(sig);
    return true;
}

int espix_sig_take_locked(espix_proc_slot_t *slot, espix_um_thread_t *t, espix_sigmask_t want, espix_sigfrom_t *from)
{
    espix_um_thread_t *const to = (t != NULL && (t->sig_pending & want)) ? t : NULL;
    volatile espix_sigmask_t *const set = (to != NULL) ? &to->sig_pending : &slot->sig_pending;
    const int sig = __builtin_ffsll((long long)(*set & want));
    *from = (espix_sigfrom_t){ .code = LX_SI_KERNEL };
    bool found = false, more = false;
    for (struct espix_sig_note **at = &slot->sig_notes; *at != NULL && !more;) {
        struct espix_sig_note *const note = *at;
        const bool is = note->sig == sig && note->to == to;
        if (!is || found) {
            more = is;
            at = &note->next;
            continue;
        }
        *from = note->from;
        *at   = note->next;
        found = true;
        free(note);
    }
    if (!more) {
        *set &= ~espix_sigbit(sig);
    }
    return sig;
}

void espix_sig_forget_locked(espix_proc_slot_t *slot, const espix_um_thread_t *t)
{
    for (struct espix_sig_note **at = &slot->sig_notes; *at != NULL;) {
        struct espix_sig_note *const note = *at;
        if (t == NULL || note->to == t) {
            *at = note->next;
            free(note);
        } else {
            at = &note->next;
        }
    }
}

/* -------------------------------------------------------------------- sending */

int espix_sig_errno(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG:   return EINVAL;
    case ESP_ERR_NO_MEM:        return ENOMEM;
    case ESP_ERR_NOT_FOUND:
    case ESP_ERR_INVALID_STATE: return ESRCH;   /* gone, or already finished */
    case ESP_ERR_NOT_ALLOWED:   return EPERM;
    case ESP_ERR_INVALID_SIZE:  return EAGAIN;
    default:                    return EINVAL;
    }
}

/* The caller's process group, or 0 when it is not a process. */
static espix_pid_t self_pgid(void)
{
    const espix_proc_slot_t *const slot = espix_proc_self();
    return (slot != NULL) ? slot->info.pgid : 0;
}

/* kill() for pid 0 (the caller's group) and -pgid (that group). */
static int kill_group(espix_pid_t pgid, int sig, const espix_sigfrom_t *from)
{
    if (pgid <= 0) {
        errno = ESRCH;
        return -1;
    }
    const esp_err_t err = espix_proc_signal_group_as(pgid, sig, from);
    if (err != ESP_OK) {
        errno = espix_sig_errno(err);
        return -1;
    }
    /* POSIX: a signal the caller sent itself is delivered before kill()
     * returns, as raise() does. */
    if (pgid == self_pgid()) {
        (void)espix_sigcheck_mask();
    }
    return 0;
}

int espix_abi_kill(pid_t pid, int sig)
{
    const espix_proc_slot_t *const self = espix_proc_self();
    const espix_sigfrom_t from = { LX_SI_USER, (self != NULL) ? self->info.pid : 0, (self != NULL) ? self->info.uid : 0, 0 };
    if (pid <= 0) {
        return kill_group((pid == 0) ? self_pgid() : (espix_pid_t)-pid, sig, &from);
    }

    const esp_err_t err = espix_proc_signal_as((espix_pid_t)pid, sig, &from);
    if (err != ESP_OK) {
        errno = espix_sig_errno(err);
        return -1;
    }
    return 0;
}

/* Its shell, or 0 when espix started it itself. */
pid_t espix_abi_getppid(void)
{
    const espix_proc_slot_t *const slot = espix_proc_self();
    return (slot != NULL && slot->info.ppid != ESPIX_PID_NONE)
               ? (pid_t)slot->info.ppid : 0;
}

pid_t espix_abi_getsid(pid_t pid)
{
    const espix_proc_slot_t *const self = espix_proc_self();
    const espix_pid_t sid = (pid == 0)
        ? ((self != NULL) ? self->info.sid : ESPIX_PID_NONE)
        : espix_proc_sid_of((espix_pid_t)pid);
    if (sid == ESPIX_PID_NONE) {
        errno = ESRCH;
        return -1;
    }
    return (pid_t)sid;
}

pid_t espix_abi_getpid(void)
{
    espix_proc_slot_t *slot = espix_proc_self();

    /* Real getpid() cannot fail. A kernel task asking is not a process, and 0
     * is the least misleading thing to say. */
    return (slot != NULL) ? (pid_t)slot->info.pid : 0;
}

/* --------------------------------------------------------------------- masks */

/* The mask a thread's calls change: its own in U-mode; without an MMU the process's, which its threads share. */
static volatile espix_sigmask_t *mask_of(espix_um_thread_t *t)
{
    return in_user_mode(t) ? &t->sig_blocked : &t->slot->sig_blocked;
}

/* SIGKILL and SIGSTOP cannot be blocked, and POSIX says to ignore the attempt rather than fail it. */
int32_t espix_sig_procmask(espix_um_thread_t *t, int how, const espix_sigmask_t *set, espix_sigmask_t *old)
{
    volatile espix_sigmask_t *const m = mask_of(t);
    const espix_sigmask_t v = (set != NULL) ? *set & ~ESPIX_SIG_UNCATCHABLE : 0;
    *old = *m;
    if (set == NULL) {
        return 0;
    }
    switch (how) {
    case SIG_BLOCK:   *m |= v;  break;
    case SIG_UNBLOCK: *m &= ~v; break;
    case SIG_SETMASK: *m  = v;  break;
    default:          return -EINVAL;
    }
    return 0;
}

espix_sigmask_t espix_sig_pending(espix_um_thread_t *t)
{
    return (t->sig_pending | t->slot->sig_pending) & *mask_of(t);
}

/* ------------------------------------------------------- interruptible sleeps */

/*
 * espix_proc_signal() notifies the target on ESPIX_NOTIFY_SIG_IDX, and this
 * waits on it. Without that a process sitting in sleep(60) would not reach a
 * delivery point for a minute -- long past the grace period, so it would be
 * deleted mid-sleep with its handler never run and its cleanup never done.
 *
 * It fails with EINTR and fills in the remainder. An app whose handler only sets
 * a flag depends on that -- if the sleep silently resumed, the flag would go
 * unread until it expired.
 */
int espix_abi_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (req == NULL || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L ||
        req->tv_sec < 0) {
        errno = EINVAL;
        return -1;
    }

    const uint64_t us = (uint64_t)req->tv_sec * 1000000ULL +
                        (uint64_t)req->tv_nsec / 1000ULL;

    /* Short enough not to be worth interrupting. */
    if (us < SHORT_SLEEP_US) {
        (void)espix_sigcheck_mask();
        if (rem != NULL) {
            rem->tv_sec  = 0;
            rem->tv_nsec = 0;
        }
        return usleep((useconds_t)us);
    }

    const TickType_t deadline = xTaskGetTickCount() + ticks_from_us((uint64_t)((int64_t)us + espix_tick_age_us()));

    for (;;) {
        if (espix_sigcheck_mask() != 0) {
            const int32_t left = (int32_t)(deadline - xTaskGetTickCount());

            if (rem != NULL) {
                const uint32_t ms = (left > 0)
                                        ? pdTICKS_TO_MS((TickType_t)left) : 0;
                rem->tv_sec  = (time_t)(ms / 1000u);
                rem->tv_nsec = (long)(ms % 1000u) * 1000000L;
            }
            errno = EINTR;
            return -1;
        }

        const int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        if (left <= 0) {
            if (rem != NULL) {
                rem->tv_sec  = 0;
                rem->tv_nsec = 0;
            }
            return 0;
        }
        sig_wait((TickType_t)left);
    }
}

int32_t espix_sig_timedwait(espix_um_thread_t *t, espix_sigmask_t set, int ms, struct espix_siginfo *info)
{
    const TickType_t deadline = xTaskGetTickCount() + ticks_from_us((uint64_t)MAX(ms, 0) * 1000 + (uint64_t)espix_tick_age_us());
    for (;;) {
        espix_sigfrom_t from;
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        const int sig = espix_sig_take_locked(t->slot, t, set & ~ESPIX_SIG_UNCATCHABLE, &from);
        xSemaphoreGive(g_espix_proc_lock);
        if (sig != 0) {
            *info = espix_siginfo_from(sig, &from);
            return sig;
        }
        if (espix_sigcheck_mask() != 0) {
            return -EINTR;
        }
        const int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        if (ms >= 0 && (ms == 0 || left <= 0)) {
            return -EAGAIN;
        }
        sig_wait((ms < 0) ? portMAX_DELAY : (TickType_t)left);
    }
}

/* Wait under mask until a handler has run, then put the mask back. */
int32_t espix_sig_suspend(espix_um_thread_t *t, espix_sigmask_t mask)
{
#if CONFIG_ESPIX_UMODE
    if (in_user_mode(t)) {
        return espix_um_sigsuspend(t, mask);
    }
#endif
    espix_proc_slot_t *const slot = t->slot;
    const espix_sigmask_t saved = slot->sig_blocked;
    slot->sig_blocked = mask & ~ESPIX_SIG_UNCATCHABLE;
    while (espix_sigcheck_mask() == 0) {
        sig_wait(portMAX_DELAY);
    }
    slot->sig_blocked = saved;
    return -EINTR;
}

/*
 * An app's raw vTaskDelay(), which Arduino's delay() and Doom both use. Not a
 * delivery point -- no handler runs here -- but a signal ends it early, so the
 * app reaches its next check now rather than when the delay runs out.
 */
static void espix_abi_vTaskDelay(TickType_t ticks)
{
    if (ticks == 0 || espix_proc_self() == NULL) {
        vTaskDelay(ticks);
        return;
    }
    sig_wait(ticks);
}

/* --------------------------------------------------------------- the overrides */
/*
 * abi_sym_t and ABI_SYM now live in espix_proc_priv.h, and the resolver itself
 * in abi_resolver.c: elf_set_symbol_resolver() takes one function for the whole
 * system, and this was never the only subsystem that needs to shadow a libc
 * name. See the header of that file.
 */

/* ------------------------------------------------------- the timer signal */
/*
 * SIGALRM, and the two calls that ask for it. Nothing else generates it: the
 * delivery path -- the pending bit, the handler, the interruption of sleep()
 * -- was already complete, but an app had no way to set a deadline, because
 * alarm() and setitimer() are absent from the loader's tables now.
 *
 * One timer per process, because POSIX allows one alarm and one ITIMER_REAL.
 * Created on first use, deleted with the slot's other resources, so a process
 * that never asks for a timer costs one NULL pointer.
 */
static void alarm_fired(void *arg)
{
    espix_proc_slot_t *slot = arg;

    /* A repeating timer's next deadline, so setitimer(..., old) stays
     * meaningful. A one-shot leaves it; esp_timer_is_active() says it is over. */
    if (slot->alarm_interval_us > 0) {
        slot->alarm_deadline_us = esp_timer_get_time() + slot->alarm_interval_us;
    }

    (void)espix_proc_signal(slot->info.pid, SIGALRM);
}

static bool alarm_arm(espix_proc_slot_t *slot, int64_t value_us,
                      int64_t interval_us)
{
    if (slot->alarm_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = alarm_fired,
            .arg      = slot,
            .name     = "sig:alrm",
        };
        esp_timer_handle_t timer = NULL;
        if (esp_timer_create(&args, &timer) != ESP_OK) {
            return false;
        }
        slot->alarm_timer = timer;
    }

    esp_timer_handle_t timer = slot->alarm_timer;
    (void)esp_timer_stop(timer);
    slot->alarm_deadline_us = 0;
    slot->alarm_interval_us = 0;

    if (value_us <= 0) {
        return true;                    /* disarmed */
    }

    const esp_err_t err = (interval_us > 0)
        ? esp_timer_start_periodic(timer, (uint64_t)interval_us)
        : esp_timer_start_once(timer, (uint64_t)value_us);
    if (err != ESP_OK) {
        return false;
    }

    slot->alarm_deadline_us = esp_timer_get_time() + value_us;
    slot->alarm_interval_us = interval_us;
    return true;
}

/* Microseconds left on the timer, or 0 when it is not running. */
static int64_t alarm_left_us(const espix_proc_slot_t *slot)
{
    if (slot->alarm_timer == NULL ||
        !esp_timer_is_active((esp_timer_handle_t)slot->alarm_timer) ||
        slot->alarm_deadline_us <= 0) {
        return 0;
    }

    const int64_t left = slot->alarm_deadline_us - esp_timer_get_time();
    return (left > 0) ? left : 0;
}

int espix_abi_setitimer(int which, const struct itimerval *newv,
                        struct itimerval *oldv)
{
    espix_proc_slot_t *slot = espix_proc_self();

    /* The real-time timer is the one with a source here; there is no separate
     * CPU time to account against for ITIMER_VIRTUAL or ITIMER_PROF. */
    if (slot == NULL || which != ITIMER_REAL) {
        errno = EINVAL;
        return -1;
    }

    if (oldv != NULL) {
        const int64_t left = alarm_left_us(slot);
        const int64_t iv   = (slot->alarm_interval_us > 0)
                                 ? slot->alarm_interval_us : 0;
        oldv->it_value.tv_sec     = (time_t)(left / 1000000);
        oldv->it_value.tv_usec    = (suseconds_t)(left % 1000000);
        oldv->it_interval.tv_sec  = (time_t)(iv / 1000000);
        oldv->it_interval.tv_usec = (suseconds_t)(iv % 1000000);
    }

    if (newv == NULL) {
        return 0;                       /* a query only */
    }

    const int64_t value    = (int64_t)newv->it_value.tv_sec * 1000000 +
                             (int64_t)newv->it_value.tv_usec;
    const int64_t interval = (int64_t)newv->it_interval.tv_sec * 1000000 +
                             (int64_t)newv->it_interval.tv_usec;

    if (value <= 0) {
        (void)alarm_arm(slot, 0, 0);    /* POSIX: a zero it_value disarms */
        return 0;
    }
    if (!alarm_arm(slot, value, (interval > 0) ? interval : 0)) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

/* The rest of the signal API is libespix's, over the system calls. */
static const abi_sym_t s_signal_syms[] = {
    ABI_SYM("vTaskDelay",  espix_abi_vTaskDelay),

    /* A delivery point for an app that blocks on nothing and would otherwise never be reachable. */
    ABI_SYM("espix_sigcheck", espix_sigcheck),
};

void espix_proc_abi_signal_register(void)
{
    espix_abi_resolver_add(s_signal_syms,
                           sizeof(s_signal_syms) / sizeof(s_signal_syms[0]));

    espix_klog(ESPIX_KLOG_DEBUG, TAG, "delivery points published to apps");
}
