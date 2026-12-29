/*
 * Peripheral surface for loadable apps.
 *
 * espix drives no RMT channel and configures no GPIO of its own, so none of
 * this is here for the firmware's benefit. It is here because espix is a
 * platform for other people's apps, and an app that cannot reach a peripheral
 * is not much of an app. The same argument the network ABI makes in
 * espix_net/abi.c: this is a surface espix owns and publishes, not one it
 * inherits from whatever the loader happened to ship.
 *
 * Naming a symbol in this table does two jobs at once. It publishes it to apps,
 * and — because the table takes its address — it forces the linker to keep the
 * driver in the firmware at all. Without the reference, --gc-sections would
 * drop code nothing else calls, and the export would resolve to nothing.
 *
 * That is the real cost of this file: the RMT and GPIO drivers are now linked
 * into every espix build. Measure it before adding more.
 *
 * The list below is not a guess. It is what an Arduino sketch driving a WS2812
 * through Adafruit_NeoPixel actually left undefined, read off the built app
 * with readelf and checked against the firmware's own symbol table.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/termios.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "soc/gpio_struct.h"
#include "soc/uart_struct.h"

#include "esp_log.h"

#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/select.h>

#include "lwip/sockets.h"

#include "esp_elf.h"

#include "esp_vfs.h"
#include "esp_vfs_eventfd.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_proc.h"
#include "espix_shell.h"
#include "espix_tty.h"
#include "espix_proc_priv.h"

#define TAG "abi"

/* Provided by libgcc for 64-bit division, which Arduino's timing helpers do.
 * Declared rather than included: there is no header for it. */
extern unsigned long long __udivdi3(unsigned long long a, unsigned long long b);

/* libgcc soft-double helpers elf_loader's table used to answer for (R-P3.1). */
extern int __ltdf2(double a, double b);
extern int __gtdf2(double a, double b);
extern unsigned int __fixunsdfsi(double a);
extern double __floatunsidf(unsigned int i);
extern double __divdf3(double a, double b);

/* ROM printf. Arduino's logging macros reach for it directly. */
extern int ets_printf(const char *fmt, ...);

/*
 * libgcc's soft-double helpers. The S31 FPU is single precision, so double
 * arithmetic and comparison in an app land in these; the firmware links libgcc
 * and the table only takes their addresses. Declared here because there is no
 * header for them, exactly as __udivdi3 is above.
 */
extern double    __adddf3(double, double);
extern double    __subdf3(double, double);
extern double    __muldf3(double, double);
extern long long __divdi3(long long, long long);
extern int       __eqdf2(double, double);
extern float     __addsf3(float, float);
extern float     __subsf3(float, float);
extern float     __mulsf3(float, float);
extern float     __divsf3(float, float);
extern int       __eqsf2(float, float);
extern int       __nesf2(float, float);
extern int       __ltsf2(float, float);
extern int       __lesf2(float, float);
extern int       __gtsf2(float, float);
extern int       __gesf2(float, float);
extern int       __unordsf2(float, float);
extern int       __fixsfsi(float);
extern float     __floatsisf(int);
extern double    __extendsfdf2(float);
extern int       __fixdfsi(double);
extern double    __floatsidf(int);
extern int       __gedf2(double, double);
extern int       __ledf2(double, double);
extern float     __truncdfsf2(double);

/* The rest of libgcc a 64-bit-aware or ordered-double app reaches for. */
extern long long __moddi3(long long, long long);
extern double    __floatdidf(long long);
extern int       __unorddf2(double, double);

/* Byte swaps. Xtensa reaches for these where RISC-V with Zbb inlines them, so
 * the S3 app build needs __bswapsi2 and the S31's does not -- found by building
 * Mosquitto for esp32s3 and reading its undefined names. Both libgccs carry
 * them, so neither target has to be guarded out. */
extern unsigned int       __bswapsi2(unsigned int);
extern unsigned long long __bswapdi2(unsigned long long);

#define TICK_US (1000000 / configTICK_RATE_HZ)
/* A wait this much short of its time has had it: the tick that ended it came a little before the last. */
#define EARLY_US 100

/* lwIP's sockets are the last descriptors there are. */
static bool has_socket(int nfds, const fd_set *rd, const fd_set *wr, const fd_set *er)
{
    for (int fd = LWIP_SOCKET_OFFSET; fd < nfds; fd++) {
        if ((rd != NULL && FD_ISSET(fd, rd)) || (wr != NULL && FD_ISSET(fd, wr)) || (er != NULL && FD_ISSET(fd, er))) {
            return true;
        }
    }
    return false;
}

/*
 * What to ask of esp_vfs_select() to wait `us`, above 0. It adds a tick for the one already begun, whose
 * age is known here: asked for one less than the ticks to come, it returns on the first at or after the
 * time. With a socket it is lwIP that waits, and no time at all is a look rather than a tick.
 */
static struct timeval select_wait(int64_t us, bool socket)
{
    const int64_t ticks = MAX((us + espix_tick_age_us() + TICK_US - 1) / TICK_US, 1);
    const int64_t ask = (ticks == 1 && socket) ? us : (ticks - 1) * TICK_US;
    return (struct timeval){ .tv_sec = ask / 1000000, .tv_usec = ask % 1000000 };
}

/*
 * select() with the process's wake eventfd folded in.
 *
 * A process blocked in lwip_select() cannot be reached: the only thing lwIP's
 * select waits on is its own sockets, so a signal has nothing to disturb. The
 * VFS select waits on sockets and VFS fds alike, so this adds the process's
 * wake eventfd (R-P6.6) to the read set and calls esp_vfs_select(). A signal
 * writes it, and then: one that ran a handler (or, for a U-mode thread, is due
 * to) ends the call with EINTR, as POSIX says; a stop parks the caller inside
 * the wait; one whose action is nothing leaves it waiting, with the time left.
 *
 * The eventfd stays internal: it is in the set this call builds, and the bit is
 * cleared again before the caller sees it. The kernel's own U-mode syscalls
 * wait here too.
 */
static int select_also(int nfds, fd_set *readfds, fd_set *writefds, fd_set *errorfds, struct timeval *timeout,
                       const espix_poll_also_t *also)
{
    const int64_t end = (timeout != NULL)
        ? esp_timer_get_time() + (int64_t)timeout->tv_sec * 1000000 + timeout->tv_usec
        : -1;
    fd_set r0, w0, e0, own;
    if (readfds != NULL) {
        r0 = *readfds;
    }
    if (writefds != NULL) {
        w0 = *writefds;
    }
    if (errorfds != NULL) {
        e0 = *errorfds;
    }

    for (;;) {
        uint64_t got;
        const int wake = (also != NULL) ? espix_proc_select_begin_held(&got) : espix_proc_select_begin(&got);
        if (got != 0) {
            espix_proc_select_end();
            errno = EINTR;
            return -1;
        }

        /* A caller that waits on writes alone gets a read set of its own, to carry the wake fd. */
        fd_set *rd = readfds;
        int n = nfds;
        if (wake >= 0 && wake < FD_SETSIZE) {
            if (rd == NULL) {
                FD_ZERO(&own);
                rd = &own;
            }
            FD_SET(wake, rd);
            n = MAX(n, wake + 1);
        }

        struct timeval left, *tvp = NULL;
        if (end >= 0) {
            const int64_t us = end - esp_timer_get_time();
            if (us > 0) {
                left = select_wait(us, has_socket(nfds, readfds, writefds, errorfds));
            } else {
                /* No time at all is a tick to esp_vfs_select() when nothing is ready: the wake fd is. */
                left = (struct timeval){ 0 };
                (void)espix_fs_wake_notify(wake);
            }
            tvp = &left;
        }

        const bool there = also != NULL && also->begin != NULL && also->begin(also->arg);
        if (there) {
            left = (struct timeval){ 0 };
            tvp  = &left;
            (void)espix_fs_wake_notify(wake);
        }
        int rc = esp_vfs_select(n, rd, writefds, errorfds, tvp);
        const int err = errno;
        const bool came = also != NULL && also->end != NULL && also->end(also->arg);

        bool woken = false;
        if (rc > 0 && rd != NULL && wake >= 0 && wake < FD_SETSIZE && FD_ISSET(wake, rd)) {
            FD_CLR(wake, rd);
            (void)espix_fs_wake_drain(wake);
            woken = true;
            rc--;
        }

        /* Cleared before delivery: a handler may call select() again. */
        espix_proc_select_end();

        if (came && rc >= 0) {
            return rc;
        }
        if (!woken && (rc != 0 || end < 0 || esp_timer_get_time() + EARLY_US >= end)) {
            errno = err;
            return rc;
        }
        /*
         * Deliver here, on the app's own task: a default-terminating signal ends
         * the process now instead of waiting for a delivery point that a
         * program blocked in select() would never reach.
         */
        if (woken && ((also != NULL) ? espix_sigcheck_held() : espix_sigcheck_mask()) != 0) {
            errno = EINTR;
            return -1;
        }
        if (rc > 0) {
            return rc;
        }

        /* Nothing to report: wait on, from the caller's sets, for what is left. */
        if (readfds != NULL) {
            *readfds = r0;
        }
        if (writefds != NULL) {
            *writefds = w0;
        }
        if (errorfds != NULL) {
            *errorfds = e0;
        }
        if (end >= 0 && esp_timer_get_time() >= end) {
            if (readfds != NULL) {
                FD_ZERO(readfds);
            }
            if (writefds != NULL) {
                FD_ZERO(writefds);
            }
            if (errorfds != NULL) {
                FD_ZERO(errorfds);
            }
            return 0;
        }
    }
}

int espix_abi_select(int nfds, fd_set *readfds, fd_set *writefds,
                     fd_set *errorfds, struct timeval *timeout)
{
    return select_also(nfds, readfds, writefds, errorfds, timeout, NULL);
}

/*
 * poll(), over espix_abi_select().
 *
 * IDF has a poll() of its own, but it calls the libc select() -- not the one
 * above, which is the only select that folds in the process's wake eventfd. A
 * poll published as it stands would therefore block uninterruptibly: a broker whose
 * whole loop is a poll() could not be stopped by a signal until a client
 * happened to talk to it. So the conversion is IDF's (pollfd to fd_set, an fd
 * the sets cannot hold answered with POLLNVAL) and the wait is espix_abi_select().
 */
int espix_abi_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    return espix_abi_poll_also(fds, nfds, timeout, NULL);
}

int espix_abi_poll_also(struct pollfd *fds, nfds_t nfds, int timeout, const espix_poll_also_t *also)
{
    fd_set readfds, writefds, errorfds;
    int max_fd = -1;

    if (fds == NULL) {
        errno = ENOENT;
        return -1;
    }

    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_ZERO(&errorfds);

    for (nfds_t i = 0; i < nfds; i++) {
        fds[i].revents = 0;

        /* A negative descriptor is ignored, as POSIX says. */
        if (fds[i].fd < 0) {
            continue;
        }
        if (fds[i].fd >= FD_SETSIZE) {
            fds[i].revents = POLLNVAL;
            continue;
        }

        if (fds[i].events & (POLLIN | POLLRDNORM | POLLRDBAND | POLLPRI)) {
            FD_SET(fds[i].fd, &readfds);
            FD_SET(fds[i].fd, &errorfds);
            if (fds[i].fd > max_fd) {
                max_fd = fds[i].fd;
            }
        }
        if (fds[i].events & (POLLOUT | POLLWRNORM | POLLWRBAND)) {
            FD_SET(fds[i].fd, &writefds);
            FD_SET(fds[i].fd, &errorfds);
            if (fds[i].fd > max_fd) {
                max_fd = fds[i].fd;
            }
        }
    }

    struct timeval  behind;
    struct timeval *tvp = NULL;
    if (timeout >= 0) {
        behind.tv_sec  = timeout / 1000;
        behind.tv_usec = (timeout % 1000) * 1000;
        tvp = &behind;
    }

    const int rc = select_also(max_fd + 1, &readfds, &writefds, &errorfds, tvp, also);
    if (rc < 0) {
        /* Includes the signal case: espix_abi_select returned EINTR having already
         * delivered the handler, which is what poll() should report. */
        return rc;
    }

    int ready = 0;
    for (nfds_t i = 0; i < nfds; i++) {
        if (fds[i].revents != 0) {
            /* Already POLLNVAL. */
            ready++;
            continue;
        }
        if (fds[i].fd < 0 || fds[i].fd >= FD_SETSIZE) {
            continue;
        }
        if (FD_ISSET(fds[i].fd, &readfds)) {
            fds[i].revents |= POLLIN;
        }
        if (FD_ISSET(fds[i].fd, &writefds)) {
            fds[i].revents |= POLLOUT;
        }
        if (FD_ISSET(fds[i].fd, &errorfds)) {
            fds[i].revents |= POLLERR;
        }
        if (fds[i].revents != 0) {
            ready++;
        }
    }

    return ready;
}


/* ------------------------------------------------------------------ */
/* An app's terminal                                                    */
/* ------------------------------------------------------------------ */

/*
 * An M-mode app's fds 0-2 are numbers in the system's table, where they are the
 * console's; its terminal is its session's tty (espix_proc_std_tty()). These
 * give it that terminal under the numbers it knows, as a U-mode app's syscalls
 * do. A process without one keeps the system's.
 */
int espix_abi_tty_fd(int fd)
{
    espix_tty_t *const t = (fd >= 0 && fd <= 2) ? espix_proc_std_tty() : NULL;
    const int tfd = (t != NULL) ? espix_tty_fileno(t) : -1;
    return (tfd >= 0) ? tfd : fd;
}

static int abi_app_isatty(int fd)
{
    if (fd >= 0 && fd <= 2) {
        const espix_tty_t *const t = espix_proc_std_tty();
        if (t != NULL) {
            return !espix_tty_is_pipe(t);
        }
    }
    return isatty(fd);
}

static int abi_app_ioctl(int fd, int req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *const arg = va_arg(ap, void *);
    va_end(ap);
    return ioctl(espix_abi_tty_fd(fd), req, arg);
}

static int abi_app_tcgetattr(int fd, struct termios *p)
{
    return tcgetattr(espix_abi_tty_fd(fd), p);
}

static int abi_app_tcsetattr(int fd, int act, const struct termios *p)
{
    return tcsetattr(espix_abi_tty_fd(fd), act, p);
}

static int abi_app_tcflush(int fd, int sel)
{
    return tcflush(espix_abi_tty_fd(fd), sel);
}

static int abi_app_tcdrain(int fd)
{
    return tcdrain(espix_abi_tty_fd(fd));
}

static pid_t abi_app_tcgetpgrp(int fd)
{
    pid_t pg = -1;
    return (ioctl(espix_abi_tty_fd(fd), TIOCGPGRP, &pg) == 0) ? pg : -1;
}

static int abi_app_tcsetpgrp(int fd, pid_t pg)
{
    return ioctl(espix_abi_tty_fd(fd), TIOCSPGRP, &pg);
}

/* stdin, as a set holds it, swapped for its tty and back. */
static int abi_app_select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *errorfds, struct timeval *timeout)
{
    const int tfd = espix_abi_tty_fd(0);
    const bool swap = tfd != 0 && readfds != NULL && nfds > 0 && FD_ISSET(0, readfds);
    if (swap) {
        FD_CLR(0, readfds);
        FD_SET(tfd, readfds);
        nfds = (tfd + 1 > nfds) ? tfd + 1 : nfds;
    }
    const int r = espix_abi_select(nfds, readfds, writefds, errorfds, timeout);
    if (swap && r >= 0) {
        const bool ready = FD_ISSET(tfd, readfds);
        FD_CLR(tfd, readfds);
        if (ready) {
            FD_SET(0, readfds);
        }
    }
    return r;
}

static int abi_app_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    const int tfd = espix_abi_tty_fd(0);
    for (nfds_t i = 0; tfd != 0 && fds != NULL && i < nfds; i++) {
        if (fds[i].fd == 0) {
            fds[i].fd = tfd;
        }
    }
    const int r = espix_abi_poll(fds, nfds, timeout);
    for (nfds_t i = 0; tfd != 0 && fds != NULL && i < nfds; i++) {
        if (fds[i].fd == tfd) {
            fds[i].fd = 0;
        }
    }
    return r;
}

static esp_elf_symbol_table_t s_driver_syms[] = {

    /* RMT. The WS2812 waveform is generated here rather than bit-banged, which
     * is why a 100Hz tick does not disturb it. */
    ESP_ELFSYM_EXPORT(rmt_new_tx_channel),
    ESP_ELFSYM_EXPORT(rmt_new_rx_channel),
    ESP_ELFSYM_EXPORT(rmt_del_channel),
    ESP_ELFSYM_EXPORT(rmt_enable),
    ESP_ELFSYM_EXPORT(rmt_disable),
    ESP_ELFSYM_EXPORT(rmt_transmit),
    ESP_ELFSYM_EXPORT(rmt_new_copy_encoder),
    ESP_ELFSYM_EXPORT(rmt_del_encoder),
    ESP_ELFSYM_EXPORT(rmt_tx_register_event_callbacks),
    ESP_ELFSYM_EXPORT(rmt_rx_register_event_callbacks),

    /* GPIO. */
    ESP_ELFSYM_EXPORT(gpio_config),
    ESP_ELFSYM_EXPORT(gpio_set_level),

    /*
     * Peripheral register blocks. These are addresses the firmware's linker
     * script PROVIDEs; an app is linked with -nostdlib and no peripheral script
     * of its own, so it has no way to know where they are. Arduino's HAL
     * references them directly.
     */
    { "GPIO",  (void *)&GPIO },
    { "UART0", (void *)&UART0 },
    { "UART1", (void *)&UART1 },
    { "UART2", (void *)&UART2 },

    /*
     * FreeRTOS. The loader's built-in table covers almost none of it, and any
     * app that takes a mutex or waits on an event group needs these. Arduino's
     * RMT HAL uses both. vTaskDelay is the resolver's, in abi_signal.c, so a
     * signal can end it.
     */
    ESP_ELFSYM_EXPORT(xTimerPendFunctionCallFromISR),

    ESP_ELFSYM_EXPORT(xEventGroupCreate),
    ESP_ELFSYM_EXPORT(xEventGroupWaitBits),
    ESP_ELFSYM_EXPORT(xEventGroupSetBits),
    ESP_ELFSYM_EXPORT(xEventGroupClearBits),
    ESP_ELFSYM_EXPORT(vEventGroupDelete),
    ESP_ELFSYM_EXPORT(vEventGroupSetBitsCallback),

    ESP_ELFSYM_EXPORT(xQueueCreateMutex),
    ESP_ELFSYM_EXPORT(xQueueGenericSend),
    ESP_ELFSYM_EXPORT(xQueueSemaphoreTake),
    ESP_ELFSYM_EXPORT(vQueueDelete),

    /* Monotonic time, which is how Arduino's millis()/micros() are built. */
    ESP_ELFSYM_EXPORT(esp_timer_get_time),

    /* IDF's heap and logging; libc is the app's own. */
    ESP_ELFSYM_EXPORT(heap_caps_calloc),
    ESP_ELFSYM_EXPORT(heap_caps_malloc),
    ESP_ELFSYM_EXPORT(heap_caps_free),
    /* heap_caps_get_free_size is published from abi_alloc.c instead: that is
     * where the process's own arena is, and the number an app should see is the
     * global pool *plus* what its arena can still serve. */
    ESP_ELFSYM_EXPORT(esp_log),
    ESP_ELFSYM_EXPORT(esp_log_timestamp),
    /* Wrapped, so a signal can interrupt it (R-P6.6). poll() is the same
     * wrapper over the same wait, because IDF's own poll is not. */
    { "select", (void *)abi_app_select },
    { "poll",   (void *)abi_app_poll },
    /* fds 0-2 as the app's terminal: its session's tty. */
    { "ioctl",       (void *)abi_app_ioctl },
    { "isatty",      (void *)abi_app_isatty },
    { "tcgetattr",   (void *)abi_app_tcgetattr },
    { "tcsetattr",   (void *)abi_app_tcsetattr },
    { "tcflush",     (void *)abi_app_tcflush },
    { "tcdrain",     (void *)abi_app_tcdrain },
    { "tcgetpgrp",   (void *)abi_app_tcgetpgrp },
    { "tcsetpgrp",   (void *)abi_app_tcsetpgrp },
    { "cfmakeraw",   (void *)espix_tty_makeraw },
    ESP_ELFSYM_EXPORT(cfgetispeed),
    ESP_ELFSYM_EXPORT(cfgetospeed),
    ESP_ELFSYM_EXPORT(cfsetispeed),
    ESP_ELFSYM_EXPORT(cfsetospeed),
    /* The eventfd behind that wake, for an app that wants one of its own. */
    ESP_ELFSYM_EXPORT(eventfd),
    ESP_ELFSYM_EXPORT(__udivdi3),
    ESP_ELFSYM_EXPORT(vsnprintf),

    /*
     * libgcc's soft-double helpers. The S31 FPU is single precision, so an
     * app's double arithmetic and comparisons land in these; the firmware
     * already links libgcc, and naming them is what pulls the ones it does
     * not otherwise use into the image.
     */
    ESP_ELFSYM_EXPORT(__adddf3),
    ESP_ELFSYM_EXPORT(__subdf3),
    ESP_ELFSYM_EXPORT(__muldf3),
    ESP_ELFSYM_EXPORT(__divdi3),
    ESP_ELFSYM_EXPORT(__eqdf2),
    ESP_ELFSYM_EXPORT(__extendsfdf2),
    ESP_ELFSYM_EXPORT(__fixdfsi),
    ESP_ELFSYM_EXPORT(__floatsidf),
    ESP_ELFSYM_EXPORT(__gedf2),
    ESP_ELFSYM_EXPORT(__ledf2),
    ESP_ELFSYM_EXPORT(__truncdfsf2),
    ESP_ELFSYM_EXPORT(__unorddf2),

    /* 64-bit integer arithmetic and conversion, which Mosquitto reaches for.
     * The firmware already links them (libc's strtod and espix's own commands
     * use them), so these are names rather than new code. */
    ESP_ELFSYM_EXPORT(__moddi3),
    ESP_ELFSYM_EXPORT(__floatdidf),
    ESP_ELFSYM_EXPORT(__bswapsi2),
    ESP_ELFSYM_EXPORT(__bswapdi2),

#if CONFIG_IDF_TARGET_ARCH_XTENSA
    /*
     * The single-precision arithmetic, which is what an Xtensa app build
     * reaches for and a RISC-V one inlines. espix had the double set and the
     * sf<->df conversions, but nothing that did arithmetic on a float -- so
     * Doom, whose engine divides floats, failed to load on the S3 with
     * "undefined symbol: __divsf3".
     *
     * Still guarded, and not out of tidiness: RISC-V libgcc for this target
     * does not contain these at all, so naming them there is a link error
     * against the firmware itself. An app that needs one has been built for a
     * different FPU than the board has.
     */
    ESP_ELFSYM_EXPORT(__addsf3),
    ESP_ELFSYM_EXPORT(__subsf3),
    ESP_ELFSYM_EXPORT(__mulsf3),
    ESP_ELFSYM_EXPORT(__divsf3),
    ESP_ELFSYM_EXPORT(__eqsf2),
    ESP_ELFSYM_EXPORT(__nesf2),
    ESP_ELFSYM_EXPORT(__ltsf2),
    ESP_ELFSYM_EXPORT(__lesf2),
    ESP_ELFSYM_EXPORT(__gtsf2),
    ESP_ELFSYM_EXPORT(__gesf2),
    ESP_ELFSYM_EXPORT(__unordsf2),
    ESP_ELFSYM_EXPORT(__fixsfsi),
    ESP_ELFSYM_EXPORT(__floatsisf),
#endif
    ESP_ELFSYM_EXPORT(__divdf3),
    ESP_ELFSYM_EXPORT(__ltdf2),
    ESP_ELFSYM_EXPORT(__gtdf2),
    ESP_ELFSYM_EXPORT(__fixunsdfsi),
    ESP_ELFSYM_EXPORT(__floatunsidf),

    /* ROM printf: Arduino's logging macros reach for it directly, which is why
     * it stays reachable now that espix owns the name (R-P3.1). */
    ESP_ELFSYM_EXPORT(ets_printf),

    ESP_ELFSYM_END
};

void espix_proc_abi_drivers_register(void)
{
    if (esp_elf_register_symbol(s_driver_syms) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "could not publish peripheral symbols to apps");
        return;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "peripheral syscalls published to apps");
}
