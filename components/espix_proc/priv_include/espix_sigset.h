/*
 * Signal-set and sleep arithmetic, with no FreeRTOS or IDF in it, so the host
 * unit tests (test_apps/host) can compile it as it is.
 */
#pragma once

#include <signal.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A set of signals, laid out as Linux's: signal n is bit n - 1. */
typedef uint64_t espix_sigmask_t;

/* Bit for `sig`, or 0 if it is not a signal. */
static inline espix_sigmask_t espix_sigbit(int sig)
{
    return (sig > 0 && sig < NSIG) ? (espix_sigmask_t)1 << (sig - 1) : 0;
}

/* Signals that cannot be caught, blocked or ignored, as POSIX requires. */
#define ESPIX_SIG_UNCATCHABLE (espix_sigbit(SIGKILL) | espix_sigbit(SIGSTOP))

/*
 * In the mask espix_sigcheck_mask() returns: this process has been asked to
 * terminate, so one call answers both questions a blocking call needs to ask.
 * The signals beside it are caught ones, which SIGKILL never is.
 */
#define ESPIX_SIG_STOPPING espix_sigbit(SIGKILL)

/*
 * Ticks for a duration, rounded up since a sleep may not end early, and
 * saturating one short of `forever` rather than wrapping:
 * sleep(UINT_MAX) is silly but must not become a short nap, and `forever`
 * itself (portMAX_DELAY) means something else to a wait.
 */
static inline uint32_t espix_ticks_from_us(uint64_t us, uint32_t hz,
                                           uint32_t forever)
{
    const uint64_t t = (us * hz + 999999ULL) / 1000000ULL;

    return (t >= (uint64_t)forever) ? (forever - 1) : (uint32_t)t;
}

#ifdef __cplusplus
}
#endif
