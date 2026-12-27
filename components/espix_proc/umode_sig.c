/*
 * Signals for U-mode apps (docs/USER-MODE.md): each process's actions, each
 * thread's mask, and handlers run in U on a frame pushed onto the thread's own
 * stack. A return to U with something due is diverted into a trap
 * (espix_um_return_to()), so all of this runs as the thread's task code, where
 * it may block and touch user memory; never in an interrupt.
 */
#include "sdkconfig.h"

#if CONFIG_ESPIX_UMODE

#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "espix_kernel.h"
#include "espix_umode.h"
#include "linux_abi.h"

#define TAG "umode"

_Static_assert(offsetof(RvExcFrame, mepc) == 0 && offsetof(RvExcFrame, t6) == 31 * sizeof(uint32_t),
               "a frame's first 32 words are pc and x1-x31, as a signal frame's regs are");
_Static_assert(sizeof(struct espix_siginfo) == 128 && offsetof(struct espix_sigframe, uc.mask) == 128 + 20 &&
               offsetof(struct espix_sigframe, uc.regs) == 128 + 160 && sizeof(struct espix_sigframe) == 128 + 816,
               "a signal frame is Linux's struct rt_sigframe");

/* The calling task's thread of slot's process, if it is one that still takes signals. */
static espix_um_thread_t *self_of(const espix_proc_slot_t *slot)
{
    espix_um_thread_t *const t = pvTaskGetThreadLocalStoragePointer(NULL, ESPIX_TLS_UM_IDX);
    return (t != NULL && t->slot == slot && !t->gone) ? t : NULL;
}

static bool does_nothing(void (*handler)(int), int sig)
{
    return handler == SIG_IGN || (handler == SIG_DFL && espix_sig_default_ignores(sig));
}

/* Signals whose action is nothing. Read unlocked: words. */
static espix_sigmask_t ignored(const espix_proc_slot_t *slot)
{
    espix_sigmask_t m = 0;
    for (int sig = 1; sig < NSIG; sig++) {
        if (does_nothing(espix_sig_act(slot, sig).handler, sig)) {
            m |= espix_sigbit(sig);
        }
    }
    return m;
}

static int lowest(espix_sigmask_t m)
{
    return __builtin_ffsll((long long)m);
}

/*
 * A process's signal goes to one thread: the first that returns to U with it
 * unblocked, or a blocked call's, which claims it here so that only its wait
 * ends with EINTR. Signals that do nothing are left for the return to U.
 */
espix_sigmask_t espix_um_sig_claim(espix_proc_slot_t *slot)
{
    espix_um_thread_t *const t = self_of(slot);
    if (t == NULL || ((t->sig_pending | slot->sig_pending) & ~t->sig_blocked) == 0) {
        return 0;
    }
    const espix_sigmask_t want = ~t->sig_blocked & ~ignored(slot);
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    espix_sigmask_t got = t->sig_pending & want;
    if (got == 0) {
        espix_sigfrom_t from;
        const int sig = espix_sig_take_locked(slot, NULL, want, &from);
        if (sig != 0) {
            (void)espix_sig_post_locked(slot, t, sig, &from);
        }
        got = espix_sigbit(sig);
    }
    xSemaphoreGive(g_espix_proc_lock);
    return got;
}

int espix_um_termsig(const espix_proc_slot_t *slot)
{
    const espix_um_thread_t *const t = self_of(slot);
    const espix_sigmask_t pending = slot->sig_pending | ((t != NULL) ? t->sig_pending : 0);
    const espix_sigmask_t blocked = (t != NULL) ? t->sig_blocked : 0;
    return ((pending & ~blocked) != 0) ? lowest(pending & ~blocked & espix_sig_terminating(slot)) : 0;
}

bool espix_um_sig_blocks(const espix_proc_slot_t *slot, int sig)
{
    const espix_um_thread_t *const t = self_of(slot);
    return t != NULL && (t->sig_blocked & espix_sigbit(sig)) != 0;
}

/* The thread's own first, then the process's. */
static int take(espix_um_thread_t *t, espix_sigfrom_t *from)
{
    espix_proc_slot_t *const slot = t->slot;
    if (((t->sig_pending | slot->sig_pending) & ~t->sig_blocked) == 0) {
        return 0;
    }
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    const int sig = espix_sig_take_locked(slot, t, ~t->sig_blocked, from);
    xSemaphoreGive(g_espix_proc_lock);
    return sig;
}

/* sig's action, reset to SIG_DFL first if it asked to be. */
static espix_sigact_t action_of(espix_proc_slot_t *slot, int sig)
{
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    const espix_sigact_t act = espix_sig_act(slot, sig);
    if (act.flags & SA_RESETHAND) {
        slot->sig_actions[sig].handler = SIG_DFL;
    }
    xSemaphoreGive(g_espix_proc_lock);
    return act;
}

/* sp is on the thread's alternate stack. */
static bool on_altstack(const espix_um_thread_t *t, uint32_t sp)
{
    return sp > t->altstack.sp && sp - t->altstack.sp <= t->altstack.size;
}

/* The frame onto the thread's stack and u into the handler; false when the stack cannot take it. */
static bool push(espix_um_thread_t *t, RvExcFrame *u, int sig, const espix_sigact_t *act,
                 const struct espix_siginfo *info)
{
    struct espix_sigframe f = { .info = *info };
    f.uc.mask  = t->suspended ? t->sig_saved : t->sig_blocked;
    f.uc.stack = (struct espix_sigstack){ .sp = t->altstack.sp, .size = t->altstack.size,
                                          .flags = (t->altstack.size == 0) ? ESPIX_SS_DISABLE
                                                 : on_altstack(t, u->sp) ? ESPIX_SS_ONSTACK : 0 };
    memcpy(f.uc.regs, u, sizeof(f.uc.regs));
    memcpy(f.uc.fregs, t->fpu, sizeof(f.uc.fregs));     /* the trap took it out of the FPU */
    const bool alt = (act->flags & SA_ONSTACK) && t->altstack.size != 0 && !on_altstack(t, u->sp);
    const uint32_t top = alt ? t->altstack.sp + t->altstack.size : u->sp;
    const uint32_t sp = (top - sizeof(f)) & ~15u;
    if (espix_um_copyout(t->proc->as, sp, &f, sizeof(f)) != 0) {
        return false;
    }
    t->suspended   = false;
    t->sig_blocked = (t->sig_blocked | act->mask | ((act->flags & SA_NODEFER) ? 0 : espix_sigbit(sig))) &
                     ~ESPIX_SIG_UNCATCHABLE;
    u->sp   = sp;
    u->a0   = (uint32_t)sig;
    u->a1   = sp + offsetof(struct espix_sigframe, info);
    u->a2   = sp + offsetof(struct espix_sigframe, uc);
    u->ra   = ESPIX_UM_SIGRET_PC;
    u->mepc = (uint32_t)act->handler;
    return true;
}

static void __attribute__((noreturn)) bad_frame(espix_um_thread_t *t, uint32_t sp)
{
    espix_klog(ESPIX_KLOG_WARN, TAG, "pid %d: no signal frame at sp 0x%08x", (int)t->slot->info.pid,
               (unsigned)sp);
    espix_um_exit_sig(t, SIGSEGV);
}

/* What SA_RESTART restarts: not the sleeps and waits whose time would start again, as on Linux. */
static bool restartable(uint32_t nr)
{
    return nr != ESPIX_SYS_CLOCK_NANOSLEEP && nr != ESPIX_SYS_RT_SIGSUSPEND && nr != ESPIX_SYS_FUTEX &&
           nr != ESPIX_SYS_PPOLL && nr != ESPIX_SYS_PSELECT6 && nr != ESPIX_SYS_RT_SIGTIMEDWAIT;
}

void espix_um_sig_deliver(espix_um_thread_t *t, RvExcFrame *u)
{
    espix_proc_slot_t *const slot = t->slot;
    espix_um_proc_t *const p = t->proc;
    const bool intr = t->sys_intr;
    t->sys_intr = false;
    for (;;) {
        if (slot->stop_requested || p->exiting) {
            espix_um_exit_sig(t, SIGKILL);
        }
        if (slot->sig_stop_req) {
            (void)espix_sigcheck_mask();    /* parks until the stop is lifted */
            continue;
        }
        espix_sigfrom_t from;
        const int sig = take(t, &from);
        if (sig == 0) {
            break;
        }
        const espix_sigact_t act = action_of(slot, sig);
        if (does_nothing(act.handler, sig)) {
            continue;
        }
        if (act.handler == SIG_DFL && espix_sig_default_stops(sig)) {
            (void)espix_proc_signal(slot->info.pid, SIGSTOP);
            continue;
        }
        if (act.handler == SIG_DFL) {
            espix_um_exit_sig(t, sig);
        }
        if (intr && (act.flags & SA_RESTART) && restartable(t->sys_nr)) {
            u->mepc -= 4;
            u->a0 = t->sys_a0;
        }
        const struct espix_siginfo info = espix_siginfo_from(sig, &from);
        if (!push(t, u, sig, &act, &info)) {
            bad_frame(t, u->sp);
        }
        return;
    }
    if (t->suspended) {
        t->suspended   = false;
        t->sig_blocked = t->sig_saved;
    }
}

void espix_um_sig_return(espix_um_thread_t *t, RvExcFrame *u)
{
    struct espix_sigframe f;
    if (espix_um_copyin(t->proc->as, &f, u->sp, sizeof(f)) != 0) {
        bad_frame(t, u->sp);
    }
    memcpy(u, f.uc.regs, sizeof(f.uc.regs));
    memcpy(t->fpu, f.uc.fregs, sizeof(t->fpu));     /* the return to U loads it */
    t->sig_blocked = f.uc.mask & ~ESPIX_SIG_UNCATCHABLE;
}

bool espix_um_sig_fault(espix_um_thread_t *t, RvExcFrame *u, int sig)
{
    if (t->sig_blocked & espix_sigbit(sig)) {
        return false;
    }
    const espix_sigact_t act = action_of(t->slot, sig);
    if (act.handler == SIG_DFL || act.handler == SIG_IGN) {
        return false;
    }
    const struct espix_siginfo info = espix_siginfo_fault(sig, u->mtval);
    return push(t, u, sig, &act, &info);
}

/* ------------------------------------------------------------------ */
/* Syscalls                                                            */
/* ------------------------------------------------------------------ */

/* A signal set to do nothing is discarded if pending, as POSIX asks. */
void espix_um_sig_discard(espix_um_thread_t *t, int sig)
{
    if (does_nothing(espix_sig_act(t->slot, sig).handler, sig)) {
        espix_sigfrom_t from;
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        while (espix_sig_take_locked(t->slot, t, espix_sigbit(sig), &from) != 0) {
        }
        xSemaphoreGive(g_espix_proc_lock);
    }
}

/* The mask comes back once a handler has run under it (push()), or on the return to U without one. */
int32_t espix_um_sigsuspend(espix_um_thread_t *t, espix_sigmask_t mask)
{
    t->sig_saved   = t->sig_blocked;
    t->suspended   = true;
    t->sig_blocked = mask & ~ESPIX_SIG_UNCATCHABLE;
    while (espix_sigcheck_mask() == 0) {
        (void)ulTaskNotifyTakeIndexed(ESPIX_NOTIFY_SIG_IDX, pdTRUE, portMAX_DELAY);
    }
    return -EINTR;
}

int32_t espix_um_raise(espix_um_thread_t *t, int sig)
{
    if (espix_sigbit(sig) == 0) {
        return -EINVAL;
    }
    if (sig == SIGKILL) {
        espix_um_exit_sig(t, SIGKILL);
    }
    if (sig == SIGSTOP) {
        return (espix_proc_signal(t->slot->info.pid, SIGSTOP) == ESP_OK) ? 0 : -ESRCH;
    }
    const espix_sigfrom_t from = { LX_SI_TKILL, t->slot->info.pid, t->slot->info.uid, 0 };
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    const bool sent = espix_sig_post_locked(t->slot, t, sig, &from);
    xSemaphoreGive(g_espix_proc_lock);
    return sent ? 0 : -EAGAIN;
}

int32_t espix_um_tkill(espix_um_thread_t *t, espix_pid_t tid, int sig)
{
    if (tid == t->tid) {
        return (sig == 0) ? 0 : espix_um_raise(t, sig);
    }
    if (sig != 0 && espix_sigbit(sig) == 0) {
        return -EINVAL;
    }
    espix_proc_slot_t *const slot = t->slot;
    espix_um_thread_t *to = NULL;
    int32_t r = -ESRCH;
    for (;;) {
        /* Under the lock a thread that is listed has not ended. */
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        TaskHandle_t task = slot->info.task;
        const bool found = tid == slot->info.pid || espix_pthread_find_locked(slot, tid, &task);
        to = (found && task != NULL) ? pvTaskGetThreadLocalStoragePointer(task, ESPIX_TLS_UM_IDX) : NULL;
        if (!found || to != NULL) {
            break;
        }
        xSemaphoreGive(g_espix_proc_lock);
        vTaskDelay(1);      /* made, and not running yet */
    }
    if (to != NULL && !to->gone) {
        r = 0;
        if (sig != 0 && (espix_sigbit(sig) & ESPIX_SIG_UNCATCHABLE) == 0) {
            const espix_sigfrom_t from = { LX_SI_TKILL, slot->info.pid, slot->info.uid, 0 };
            r = espix_sig_post_locked(slot, to, sig, &from) ? 0 : -EAGAIN;
            espix_proc_wake_locked(slot);
        }
    }
    xSemaphoreGive(g_espix_proc_lock);
    /* SIGKILL and SIGSTOP are the whole process's whichever thread they name. */
    return (r == 0 && (espix_sigbit(sig) & ESPIX_SIG_UNCATCHABLE)) ? espix_um_raise(t, sig) : r;
}

int32_t espix_um_sigaltstack(espix_um_thread_t *t, uint32_t sp, const struct espix_sigstack *set, struct espix_sigstack *old)
{
    const bool on = t->altstack.size != 0 && on_altstack(t, sp);
    *old = t->altstack;
    old->flags = (t->altstack.size == 0) ? ESPIX_SS_DISABLE : on ? ESPIX_SS_ONSTACK : 0;
    if (set == NULL) {
        return 0;
    }
    if (on) {
        return -EPERM;
    }
    if (set->flags & ~(ESPIX_SS_ONSTACK | ESPIX_SS_DISABLE)) {
        return -EINVAL;
    }
    if (set->flags & ESPIX_SS_DISABLE) {
        t->altstack = (struct espix_sigstack){ 0 };
        return 0;
    }
    if (set->size < ESPIX_SS_MIN) {
        return -ENOMEM;
    }
    t->altstack = *set;
    return 0;
}

#endif /* CONFIG_ESPIX_UMODE */
