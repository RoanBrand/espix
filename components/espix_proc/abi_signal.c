/*
 * POSIX signals for loadable apps.
 *
 * Two jobs. The first is the signal API itself -- signal(), sigaction(),
 * kill(), raise(), getpid(), pause(), sigprocmask(), sigpending(). None of that
 * exists on this platform: ESP-IDF ships the signal *vocabulary* and no
 * machinery at all. <signal.h> declares the lot, the toolchain defines almost
 * none of it (libc's signal.o holds a single unused variable), kill() resolves
 * to a stub returning ENOSYS, and raise() resolves to one that calls abort().
 * IDF's pthread has no pthread_kill, and its pthread_sigmask is a no-op that
 * returns success while doing nothing. FreeRTOS-Plus-POSIX, vendored as
 * components/rt, is the message-queue slice only; upstream never implemented
 * signals either. So this is written from scratch, and because that namespace
 * is unclaimed it can be written under the real names rather than as an
 * espix_signal_* dialect: an app registers a handler the ordinary Unix way.
 *
 * The second job is the delivery points. A handler here runs in the app's own
 * task, synchronously, at a point where the app has called into espix -- and
 * then returns, and execution carries on where it was. That last part is what
 * makes it feel like Unix. What it is not is asynchronous: a real kernel
 * interrupts the thread at an arbitrary instruction and builds a signal frame
 * on its stack, and doing that here would mean rewriting a FreeRTOS task's
 * saved program counter on windowed-register Xtensa.
 *
 * The honest limit of that trade: a pure compute loop which never calls into
 * espix has no delivery point and never sees a signal. espix_sigcheck() is
 * exported for exactly that app, and SIGKILL is the answer when it is somebody
 * else's binary.
 *
 * Why a resolver and not just another symbol table: sleep() and usleep() are
 * also published as plain libc, and the resolver is searched before every
 * table, so the interruptible versions here are the ones an app gets.
 *
 * Note that every function here is prefixed and mapped to its POSIX name by
 * that resolver, rather than being *named* signal() and kill(). The names
 * espix could safely define are not the same set as the names apps need:
 * sleep() and usleep() are real functions in the firmware already, and getpid()
 * and raise() are force-linked by esp_libc with -u, so defining any of those
 * would be a duplicate symbol. Prefixing all of them keeps one rule instead of
 * four exceptions.
 */

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_elf.h"
#include "private/elf_symbol.h"

#include "esp_timer.h"

#include "espix_kernel.h"
#include "espix_proc_priv.h"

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

/*
 * The handler table is allocated on first use and lives on the process slot.
 * Only the process itself ever writes it, from its own task, so no lock is
 * needed here; the table is freed with the slot's other resources, which
 * happens only after the task is gone.
 *
 * SIG_DFL is 0 and SIG_IGN is 1, so a calloc'd table already reads as "every
 * signal at its default".
 */
static espix_sigact_t *action_table(espix_proc_slot_t *slot)
{
    if (slot->sig_actions == NULL) {
        slot->sig_actions = calloc(NSIG, sizeof(*slot->sig_actions));
    }
    return slot->sig_actions;
}

static bool catchable(int sig)
{
    const uint32_t bit = espix_sigbit(sig);

    return bit != 0 && (bit & ESPIX_SIG_UNCATCHABLE) == 0;
}

static void (*espix_abi_signal(int sig, void (*handler)(int)))(int)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL || !catchable(sig)) {
        errno = EINVAL;
        return SIG_ERR;
    }

    espix_sigact_t *tab = action_table(slot);
    if (tab == NULL) {
        errno = ENOMEM;
        return SIG_ERR;
    }

    void (*prev)(int) = tab[sig].handler;
    tab[sig] = (espix_sigact_t){ .handler = handler, .flags = SA_RESTART };    /* as glibc's signal() */
    return prev;
}

/*
 * sa_mask, SA_NODEFER, SA_RESETHAND and SA_SIGINFO are honoured around the
 * handler (run_handler() in proc.c), and SA_RESTART by waitpid(): the other
 * calls a signal ends here are sleeps and select(), which POSIX never restarts.
 */
static int espix_abi_sigaction(int sig, const struct sigaction *act,
                               struct sigaction *old)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL || !catchable(sig)) {
        errno = EINVAL;
        return -1;
    }

    espix_sigact_t *tab = action_table(slot);
    if (tab == NULL) {
        errno = ENOMEM;
        return -1;
    }

    /* Read first: act and old may be one variable. */
    const struct sigaction want = (act != NULL) ? *act : (struct sigaction){ 0 };
    if (old != NULL) {
        memset(old, 0, sizeof(*old));
        old->sa_handler = tab[sig].handler;
        old->sa_mask    = (sigset_t)tab[sig].mask;
        old->sa_flags   = tab[sig].flags;
    }
    if (act != NULL) {
        tab[sig] = (espix_sigact_t){ .handler = want.sa_handler,
                                     .mask    = (uint32_t)want.sa_mask & ~ESPIX_SIG_UNCATCHABLE,
                                     .flags   = want.sa_flags };
    }
    return 0;
}

/* -------------------------------------------------------------------- sending */

static int errno_from_esp(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG:   return EINVAL;
    case ESP_ERR_NO_MEM:        return ENOMEM;
    case ESP_ERR_NOT_FOUND:
    case ESP_ERR_INVALID_STATE: return ESRCH;   /* gone, or already finished */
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
static int kill_group(espix_pid_t pgid, int sig)
{
    if (pgid <= 0) {
        errno = ESRCH;
        return -1;
    }
    const esp_err_t err = espix_proc_signal_group(pgid, sig);
    if (err != ESP_OK) {
        errno = errno_from_esp(err);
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
    if (pid == 0) {
        return kill_group(self_pgid(), sig);
    }
    if (pid < 0) {
        return kill_group((espix_pid_t)-pid, sig);
    }

    /*
     * kill(pid, 0) is POSIX's "does this process exist" probe and must not
     * deliver anything. espix_proc_signal() would reject signal 0 as invalid,
     * which is the right answer to a different question.
     */
    if (sig == 0) {
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        espix_proc_slot_t *slot = espix_proc_find((espix_pid_t)pid);
        const bool alive = slot != NULL &&
                           !espix_proc_state_is_finished(slot->info.state);
        xSemaphoreGive(g_espix_proc_lock);

        if (!alive) {
            errno = ESRCH;
            return -1;
        }
        return 0;
    }

    const esp_err_t err = espix_proc_signal((espix_pid_t)pid, sig);
    if (err != ESP_OK) {
        errno = errno_from_esp(err);
        return -1;
    }
    return 0;
}

static int espix_abi_killpg(pid_t pgrp, int sig)
{
    return (pgrp <= 0) ? (errno = EINVAL, -1) : kill_group((espix_pid_t)pgrp, sig);
}

/* Its shell, or 0 when espix started it itself. */
pid_t espix_abi_getppid(void)
{
    const espix_proc_slot_t *const slot = espix_proc_self();
    return (slot != NULL && slot->info.ppid != ESPIX_PID_NONE)
               ? (pid_t)slot->info.ppid : 0;
}

pid_t espix_abi_getpgrp(void)
{
    return (pid_t)self_pgid();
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

static int espix_abi_raise(int sig)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL) {
        errno = EPERM;
        return -1;
    }

    const int rc = espix_abi_kill((pid_t)slot->info.pid, sig);

    /* POSIX requires the signal be delivered before raise() returns. Nothing
     * else would: signalling yourself cannot wake you, since you are running. */
    if (rc == 0) {
        (void)espix_sigcheck_mask();
    }
    return rc;
}

/* --------------------------------------------------------------------- masks */

static int espix_abi_sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL) {
        errno = EINVAL;
        return -1;
    }

    /* SIGKILL and SIGSTOP cannot be blocked, and POSIX says to ignore the
     * attempt rather than fail it. Read first: set and old may be one variable. */
    const uint32_t v = (set != NULL) ? (uint32_t)*set & ~ESPIX_SIG_UNCATCHABLE : 0;

    if (old != NULL) {
        *old = (sigset_t)slot->sig_blocked;
    }
    if (set == NULL) {
        return 0;
    }

    switch (how) {
    case SIG_BLOCK:   slot->sig_blocked |= v;  break;
    case SIG_UNBLOCK: slot->sig_blocked &= ~v; break;
    case SIG_SETMASK: slot->sig_blocked  = v;  break;
    default:
        errno = EINVAL;
        return -1;
    }
    return 0;
}

/* The process's mask: an M-mode app's threads share one. */
static int espix_abi_pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    return (espix_abi_sigprocmask(how, set, old) == 0) ? 0 : errno;
}

static int espix_abi_sigpending(sigset_t *set)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL || set == NULL) {
        errno = EINVAL;
        return -1;
    }
    *set = (sigset_t)slot->sig_pending;
    return 0;
}

/* ------------------------------------------------------- interruptible sleeps */

/*
 * The point of interposing these.
 *
 * espix_proc_signal() notifies the target on ESPIX_NOTIFY_SIG_IDX, and these
 * wait on it. Without that a process sitting in sleep(60) would not reach a
 * delivery point for a minute -- long past the grace period, so it would be
 * deleted mid-sleep with its handler never run and its cleanup never done.
 *
 * The return values follow POSIX: sleep() reports the seconds it did not sleep,
 * nanosleep() fails with EINTR and fills in the remainder. An app whose handler
 * only sets a flag depends on that -- if the sleep silently resumed, the flag
 * would go unread until it expired.
 */
static unsigned espix_abi_sleep(unsigned seconds)
{
    const TickType_t deadline =
        xTaskGetTickCount() + ticks_from_us((uint64_t)seconds * 1000000ULL);

    for (;;) {
        if (espix_sigcheck_mask() != 0) {
            const int32_t left = (int32_t)(deadline - xTaskGetTickCount());

            if (left <= 0) {
                return 0;
            }
            return espix_sleep_secs_left(pdTICKS_TO_MS((TickType_t)left));
        }

        const int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        if (left <= 0) {
            return 0;
        }
        sig_wait((TickType_t)left);
    }
}

static int espix_abi_usleep(useconds_t usec)
{
    if (usec < SHORT_SLEEP_US) {
        (void)espix_sigcheck_mask();
        return usleep(usec);            /* the firmware's own, sub-tick aware */
    }

    const TickType_t deadline = xTaskGetTickCount() + ticks_from_us(usec);

    for (;;) {
        if (espix_sigcheck_mask() != 0) {
            errno = EINTR;
            return -1;
        }

        const int32_t left = (int32_t)(deadline - xTaskGetTickCount());
        if (left <= 0) {
            return 0;
        }
        sig_wait((TickType_t)left);
    }
}

int espix_abi_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (req == NULL || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L ||
        req->tv_sec < 0) {
        errno = EINVAL;
        return -1;
    }

    const uint64_t us = (uint64_t)req->tv_sec * 1000000ULL +
                        (uint64_t)req->tv_nsec / 1000ULL;

    /*
     * Short enough not to be worth interrupting -- and delegated to usleep()
     * rather than to nanosleep(), because ESP-IDF does not implement
     * nanosleep() either. It is declared in <time.h> and defined nowhere, so
     * calling it here is a link error and an app calling it would have failed
     * to load. Publishing this is therefore how apps get nanosleep() at all.
     */
    if (us < SHORT_SLEEP_US) {
        (void)espix_sigcheck_mask();
        if (rem != NULL) {
            rem->tv_sec  = 0;
            rem->tv_nsec = 0;
        }
        return usleep((useconds_t)us);
    }

    const TickType_t deadline = xTaskGetTickCount() + ticks_from_us(us);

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

/* Wait under mask until a handler has run, then put the mask back. */
static int espix_abi_sigsuspend(const sigset_t *mask)
{
    espix_proc_slot_t *slot = espix_proc_self();

    if (slot == NULL || mask == NULL) {
        errno = EINVAL;
        return -1;
    }
    const uint32_t saved = slot->sig_blocked;
    slot->sig_blocked = (uint32_t)*mask & ~ESPIX_SIG_UNCATCHABLE;
    while (espix_sigcheck_mask() == 0) {
        sig_wait(portMAX_DELAY);
    }
    slot->sig_blocked = saved;
    errno = EINTR;
    return -1;
}

static int espix_abi_pause(void)
{
    for (;;) {
        if (espix_sigcheck_mask() != 0) {
            errno = EINTR;
            return -1;         /* pause() has no success case */
        }

        sig_wait(portMAX_DELAY);
    }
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

unsigned espix_abi_alarm(unsigned seconds)
{
    espix_proc_slot_t *slot = espix_proc_self();
    if (slot == NULL) {
        errno = EINVAL;                 /* not an espix process */
        return 0;
    }

    /* POSIX: the seconds remaining on the previous alarm, rounded up. */
    const int64_t left = alarm_left_us(slot);
    const unsigned remaining =
        (left > 0) ? (unsigned)((left + 999999) / 1000000) : 0;

    if (!alarm_arm(slot, (int64_t)seconds * 1000000, 0)) {
        errno = ENOMEM;
        return 0;
    }
    return remaining;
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

static const abi_sym_t s_signal_syms[] = {
    /* Dispositions. */
    ABI_SYM("signal",      espix_abi_signal),
    ABI_SYM("sigaction",   espix_abi_sigaction),

    /* Sending. getpid() and raise() are here because an app cannot reach the
     * firmware's own -- those resolve to ENOSYS and abort() respectively. */
    ABI_SYM("kill",        espix_abi_kill),
    ABI_SYM("raise",       espix_abi_raise),
    ABI_SYM("getpid",      espix_abi_getpid),
    ABI_SYM("getppid",     espix_abi_getppid),
    ABI_SYM("getpgrp",     espix_abi_getpgrp),
    ABI_SYM("getsid",      espix_abi_getsid),
    ABI_SYM("killpg",      espix_abi_killpg),

    /* The timer signal. There is no other source of SIGALRM, so without these
     * an app cannot interrupt its own sleep() on a deadline. */
    ABI_SYM("alarm",       espix_abi_alarm),
    ABI_SYM("setitimer",   espix_abi_setitimer),

    /* Masks. sigemptyset and friends are macros in <signal.h>, so an app gets
     * them at compile time and there is nothing to publish. */
    ABI_SYM("sigprocmask", espix_abi_sigprocmask),
    ABI_SYM("pthread_sigmask", espix_abi_pthread_sigmask),
    ABI_SYM("sigpending",  espix_abi_sigpending),
    ABI_SYM("sigsuspend",  espix_abi_sigsuspend),

    /*
     * The delivery points. These shadow the loader's own libc entries, which is
     * the entire reason this is a resolver: an app's sleep() has to be one that
     * a signal can cut short.
     */
    ABI_SYM("sleep",       espix_abi_sleep),
    ABI_SYM("usleep",      espix_abi_usleep),
    ABI_SYM("nanosleep",   espix_abi_nanosleep),
    ABI_SYM("pause",       espix_abi_pause),
    ABI_SYM("vTaskDelay",  espix_abi_vTaskDelay),

    /* For an app that blocks on nothing and would otherwise never be reachable.
     * espix_app_stopping() is published by abi_cxx.cpp and is the older, simpler
     * form of the same question. */
    ABI_SYM("espix_sigcheck", espix_sigcheck),
};

void espix_proc_abi_signal_register(void)
{
    espix_abi_resolver_add(s_signal_syms,
                           sizeof(s_signal_syms) / sizeof(s_signal_syms[0]));

    espix_klog(ESPIX_KLOG_DEBUG, TAG, "signal syscalls published to apps");
}
