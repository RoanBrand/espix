/*
 * espix exec: read an ELF off the rootfs, relocate it, and run it as a process.
 *
 * This is the centerpiece path — an app cross-compiled on a PC, deployed as a
 * file, and executed without being linked into the firmware.
 *
 * We read the file ourselves rather than using esp_elf_open(), which resolves
 * names against CONFIG_ELF_FILE_SYSTEM_BASE_PATH only; espix needs to run an
 * ELF at any absolute path the shell hands it.
 */

#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdio-bufio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_elf.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"

#include "espix_audio.h"
#include "espix_display.h"
#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_pm.h"
#include "espix_posix.h"
#include "espix_task.h"
#include "espix_proc.h"
#include "espix_proc_priv.h"
#include "espix_umode.h"
#include "espix_shell.h"
#include "espix_tty.h"

#define TAG "exec"

/* The task a program needs: its stack, where that comes from, and its core. */
typedef struct {
    uint32_t   stack;
    BaseType_t core;
    bool       internal;
} task_shape_t;

static task_shape_t app_task_shape(const char *abs_path, const espix_cmd_t *cmd);
static BaseType_t   app_task_start(espix_proc_slot_t *slot, const task_shape_t *shape);

/* Largest app file read into RAM: a bound for a file that is not an app; past it, the allocation decides. */
#define EXEC_IMAGE_MAX (8 * 1024 * 1024)

static void *image_alloc(size_t size)
{
#if CONFIG_ESPIX_PROC_IMAGE_IN_PSRAM
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
#endif
    return malloc(size);
}

char **espix_proc_pack_vec(int n, char *const *v)
{
    size_t bytes = sizeof(char *) * (size_t)(n + 1);
    for (int i = 0; i < n; i++) {
        bytes += strlen(v[i]) + 1;
    }
    char **vec = image_alloc(bytes);
    if (vec == NULL) {
        return NULL;
    }
    char *strings = (char *)(vec + n + 1);
    for (int i = 0; i < n; i++) {
        const size_t len = strlen(v[i]) + 1;
        memcpy(strings, v[i], len);
        vec[i] = strings;
        strings += len;
    }
    vec[n] = NULL;
    return vec;
}

static esp_err_t load_image(const char *path, uint8_t **out_buf, size_t *out_size)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!S_ISREG(st.st_mode)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (st.st_size == 0 || st.st_size > EXEC_IMAGE_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    const size_t size = (size_t)st.st_size;
    uint8_t *buf = image_alloc(size);
    if (buf == NULL) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    const size_t got = fread(buf, 1, size, f);
    fclose(f);

    if (got != size) {
        free(buf);
        return ESP_FAIL;
    }

    /* Cheapest possible sanity check before handing it to the relocator. */
    if (memcmp(buf, "\177ELF", 4) != 0) {
        free(buf);
        return ESP_ERR_NOT_SUPPORTED;
    }

    *out_buf  = buf;
    *out_size = size;
    return ESP_OK;
}

/*
 * Pack the environment a process inherits into a single allocation, the same
 * shape as argv's and freed on the same path.
 *
 * Flat, and merged here rather than looked up later. The system environment
 * (newlib's `environ` -- TZ and whatever else is machine-wide) goes in first,
 * then the session's exported variables over the top of it. A name in both
 * appears once, with the session's value: that is what "the session wins" means
 * concretely, and doing it at spawn is what lets `unset` actually remove a
 * system variable from the child's view. A lookup that fell back to the global
 * could override but never remove.
 *
 * The result is a NUL-terminated char** of "NAME=value", which is the POSIX
 * layout -- so espix_abi_getenv() is a strncmp loop over it, and it is the
 * thing this would hand an app as `environ` if that is ever wanted.
 */
static bool env_name_is(const char *entry, const char *name)
{
    const size_t n = strlen(name);
    return strncmp(entry, name, n) == 0 && entry[n] == '=';
}

static esp_err_t copy_env(espix_session_t *session, espix_proc_slot_t *slot)
{
    extern char **environ;

    /* Two passes: size it, then fill it. The alternative is a realloc loop for
     * a table that is a dozen entries at most. */
    size_t count = 0;
    size_t bytes = 0;

    for (char **e = environ; e != NULL && *e != NULL; e++) {
        bool shadowed = false;
        for (size_t i = 0; i < ESPIX_ENV_MAX; i++) {
            const char *n = NULL;
            bool        ex = false;
            if (espix_env_at(session, i, &n, NULL, &ex) && ex &&
                env_name_is(*e, n)) {
                shadowed = true;
                break;
            }
        }
        if (!shadowed) {
            count++;
            bytes += strlen(*e) + 1;
        }
    }

    for (size_t i = 0; i < ESPIX_ENV_MAX; i++) {
        const char *n = NULL, *v = NULL;
        bool        ex = false;
        if (espix_env_at(session, i, &n, &v, &ex) && ex) {
            count++;
            bytes += strlen(n) + 1 + strlen(v) + 1;
        }
    }

    if (count == 0) {
        slot->app->env_block = NULL;
        slot->app->envp      = NULL;
        return ESP_OK;
    }

    char **vec = image_alloc(sizeof(char *) * (count + 1) + bytes);
    if (vec == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char  *strings = (char *)(vec + count + 1);
    size_t at      = 0;

    for (char **e = environ; e != NULL && *e != NULL; e++) {
        bool shadowed = false;
        for (size_t i = 0; i < ESPIX_ENV_MAX; i++) {
            const char *n = NULL;
            bool        ex = false;
            if (espix_env_at(session, i, &n, NULL, &ex) && ex &&
                env_name_is(*e, n)) {
                shadowed = true;
                break;
            }
        }
        if (shadowed) {
            continue;
        }
        const size_t len = strlen(*e) + 1;
        memcpy(strings, *e, len);
        vec[at++] = strings;
        strings += len;
    }

    for (size_t i = 0; i < ESPIX_ENV_MAX; i++) {
        const char *n = NULL, *v = NULL;
        bool        ex = false;
        if (espix_env_at(session, i, &n, &v, &ex) && ex) {
            const int len = sprintf(strings, "%s=%s", n, v);
            vec[at++] = strings;
            strings += len + 1;
        }
    }
    vec[at] = NULL;

    slot->app->env_block = vec;
    slot->app->envp      = vec;
    return ESP_OK;
}

/*
 * TEMPORARY: recover the unresolved symbol's name from the kernel log.
 *
 * esp_elf_relocate() knows exactly which name it could not find -- it logs
 * `Can't find symbol %s` or `Can't find common %s` -- and then returns a generic
 * failure, so the name never reaches the caller. espix captures esp_log into
 * the klog ring (CONFIG_ESPIX_KLOG_CAPTURE_ESP_LOG), so the line is *here*,
 * and this reads it back out.
 *
 * This is string-matching another component's log text and it will break
 * silently if Espressif rewords the message. That is survivable because the
 * fallback is exactly what espix printed before this existed, and it is why the
 * caller must treat an empty answer as "say nothing extra" rather than build a
 * sentence around it.
 *
 * DELETE THIS when the loader can report the name itself -- see
 * docs/UPSTREAM.md, which carries the request and points back here. The same
 * arrangement as tools/patch-littlefs.py: temporary by construction, with the
 * condition for removing it written down next to it.
 *
 * Cost: the ring is CONFIG_ESPIX_KLOG_LINES entries of ESPIX_KLOG_LINE_MAX
 * bytes, so this is ~96 short strstr calls, and it runs only after a load has
 * already failed. Nothing on a working path reaches it.
 */
/* A function, then a variable: the loader words the two differently. */
static const char *const k_missing_prefix[] = { "Can't find symbol ", "Can't find common " };

typedef struct {
    uint32_t since;         /* the log's clock when this load began */
    char     name[64];
} missing_sym_t;

static bool missing_sym_visit(void *ctx, const espix_klog_entry_t *e)
{
    missing_sym_t *found = ctx;
    if ((int32_t)(e->ts_ms - found->since) < 0) {
        return true;
    }

    /* Keep looking rather than stopping: the ring is oldest-first and the most
     * recent match is the one this load produced. */
    for (size_t i = 0; i < sizeof(k_missing_prefix) / sizeof(k_missing_prefix[0]); i++) {
        const char *const at = strstr(e->text, k_missing_prefix[i]);
        if (at != NULL) {
            strlcpy(found->name, at + strlen(k_missing_prefix[i]), sizeof(found->name));
            found->name[strcspn(found->name, " \r\n")] = '\0';
        }
    }
    return true;
}

static const char *missing_symbol_name(missing_sym_t *out)
{
    out->name[0] = '\0';
    espix_klog_foreach(missing_sym_visit, out);
    return out->name;
}

/*
 * A loaded process's stdout and stderr, for a foreground process.
 *
 * Deliberately routed through the session rather than bound to whatever the
 * redirection happened to be at spawn time: espix_session_write() resolves
 * `>`, `2>` and `2>&1` on every write, so the process never holds the shell's
 * FILE. See the long note in proc_task() for what holding it cost.
 */
static int proc_write_out(void *cookie, const char *data, int len)
{
    if (len <= 0) {
        return 0;
    }
    return (espix_session_write(cookie, data, (size_t)len, false) < 0) ? -1 : len;
}

static int proc_write_err(void *cookie, const char *data, int len)
{
    if (len <= 0) {
        return 0;
    }
    return (espix_session_write(cookie, data, (size_t)len, true) < 0) ? -1 : len;
}

static int tty_stream_read(void *cookie, char *buf, int len)
{
    const ssize_t n = (len > 0) ? espix_tty_read(cookie, buf, (size_t)len, false) : 0;
    return (n < 0) ? (errno = (int)-n, -1) : (int)n;
}

static int tty_stream_write(void *cookie, const char *buf, int len)
{
    const ssize_t n = (len > 0) ? espix_tty_write(cookie, buf, (size_t)len) : 0;
    return (n < 0) ? (errno = (int)-n, -1) : (int)n;
}

static int tty_stream_write_err(void *cookie, const char *buf, int len)
{
    const ssize_t n = (len > 0) ? espix_tty_write_err(cookie, buf, (size_t)len) : 0;
    return (n < 0) ? (errno = (int)-n, -1) : (int)n;
}

static int tty_stream_close(void *cookie)
{
    espix_tty_put(cookie);
    return 0;
}

/* Stream fd of the terminal t, holding a reference: after a hangup it reads the end and writes fail. */
static FILE *tty_stream(espix_tty_t *t, int fd)
{
    FILE *f = funopen(espix_tty_get(t), (fd == 0) ? tty_stream_read : NULL,
                      (fd == 1) ? tty_stream_write : (fd == 2) ? tty_stream_write_err : NULL,
                      NULL, tty_stream_close);
    if (f == NULL) {
        espix_tty_put(t);
        return NULL;
    }
    setvbuf(f, NULL, (fd == 0) ? _IONBF : _IOLBF, (fd == 0) ? 0 : 128);
    return f;
}

static void redirects_drop(int kfd[3])
{
    for (int fd = 0; fd < 3; fd++) {
        if (kfd[fd] != 0) {
            close(kfd[fd] - 1);
            kfd[fd] = 0;
        }
    }
}

/*
 * What a command line redirects, for the process to own: the shell closes its files as the line returns.
 * A pipeline's end has no descriptor to share; the session's writes lead there while the stage runs.
 */
static bool redirects_take(const espix_session_t *s, int kfd[3])
{
    FILE *const from[3] = { s->redirect_in, s->redirect, s->err_to_out ? s->redirect : s->redirect_err };
    for (int fd = 0; fd < 3; fd++) {
        const int  own  = (from[fd] != NULL) ? fileno(from[fd]) : -1;
        const bool pipe = espix_pipe_is(own);       /* a named one */
        const int  n    = pipe ? espix_pipe_dup(own) : (from[fd] != NULL) ? espix_fs_dup_fd(own) : -1;
        if (n >= 0) {
            if (!pipe) {
                espix_fs_fd_disown(n);
            }
            kfd[fd] = n + 1;
        } else if (from[fd] != NULL && errno != EBADF) {
            redirects_drop(kfd);
            return false;
        }
    }
    return true;
}

/* The same for an app on IDF's libc, which has streams rather than a descriptor table. */
static void redirects_to_streams(espix_proc_slot_t *slot)
{
    int *const kfd = slot->app->std_kfd;
    for (int fd = 0; fd < 3; fd++) {
        FILE *const f = (kfd[fd] != 0) ? fdopen(kfd[fd] - 1, (fd == 0) ? "r" : "w") : NULL;
        if (f == NULL) {
            continue;
        }
        kfd[fd] = 0;
        if (slot->own_std[fd] != NULL) {
            fclose(slot->own_std[fd]);
        }
        slot->std[fd] = slot->own_std[fd] = f;
        if (fd == 0 && !slot->std_tty_ref) {
            slot->std_tty = NULL;
        }
    }
}

/* fd's stream for a process that left its session: its terminal's, or /dev/null. */
static FILE *detached_stream(espix_proc_slot_t *slot, int fd)
{
    FILE *f = (slot->std_tty != NULL) ? tty_stream(slot->std_tty, fd) : NULL;
    return (f != NULL) ? f : fopen("/dev/null", (fd == 0) ? "r" : "w");
}

/*
 * The relocation, on a stack that can survive it.
 *
 * esp_elf_relocate() finishes by flushing the instruction cache, and on this
 * target that flush disables the flash cache (esp_elf_arch_flush:
 * Cache_WriteBack_All, disable, Cache_Invalidate_All, enable). A task whose
 * stack is in PSRAM cannot run with the cache disabled -- PSRAM is reached
 * through it -- and IDF asserts exactly that (esp_task_stack_is_sane_cache_
 * disabled). The app task has a PSRAM stack because a game wants a quarter of
 * a megabyte, so it must not do the relocation itself: this helper has an
 * internal stack and nothing else to do.
 */
typedef struct {
    espix_proc_slot_t *slot;
    int                rc;
    SemaphoreHandle_t  done;
    const uint8_t     *libc_id;     /* the libc.so build the app needs, or NULL */
    const char        *libc_why;    /* why that could not be had */
} relocate_ctx_t;

static void relocate_task(void *arg)
{
    relocate_ctx_t *ctx = arg;

    /* As a thread of the process for the duration, so espix_proc_self() names
     * it and the resolver hands this process its own stdin/stdout/stderr. */
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_PROC_IDX, ctx->slot);
    /* libc.so first, here for the same reason: its load flushes the cache too. */
    if (ctx->libc_id != NULL) {
        ctx->libc_why = espix_libc_acquire(ctx->slot, ctx->libc_id);
    }
    ctx->rc = (ctx->libc_why != NULL) ? -1
            : esp_elf_relocate(&ctx->slot->app->elf, ctx->slot->app->image,
                               ctx->slot->info.image_bytes);
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_PROC_IDX, NULL);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

/*
 * The terminal a program reads, whether it came from /bin or is compiled into
 * the kernel: the session's own stream, a tty's on every transport that has one.
 * An ELF app has had stdin set to this since spawn; a builtin that runs as a
 * process never went through that path, so without this it could only ask for a
 * whole line (read_line, i.e. the shell's editor) and never a key.
 */
FILE *espix_proc_stdin_open(espix_session_t *s)
{
    return (s != NULL && s->open_stream != NULL) ? s->open_stream(s, ESPIX_STREAM_IN) : NULL;
}

/*
 * End the calling process, the way returning from its entry point would.
 *
 * Called by the exit syscall, a fault and a kill. It returns to proc_task()'s
 * setjmp, and the normal teardown runs from there -- which is the whole point:
 * an app's own exit must not skip releasing the image or lose the status.
 *
 * The slot lookup is not paranoia. A process is one espix process but may be
 * several FreeRTOS tasks -- an app that called pthread_create() -- and
 * espix_proc_self() keys on the *calling* task. So an exit() from a thread the
 * app created finds no slot and takes the branch below: longjmp'ing there would
 * land in the app's main frame from another task's stack.
 */
void espix_proc_exit(int status)
{
    espix_proc_slot_t *const slot = espix_proc_self();

    /* A vfork's child on its parent's task: it ends, and the task goes back to the parent. */
    if (slot != NULL && slot->app != NULL && slot->app->vfork_jb != NULL &&
        slot->info.task == xTaskGetCurrentTaskHandle()) {
        espix_posix_vfork_exit(slot, status);
    }

    /*
     * Being *a task of the process* is no longer the same as being the task the
     * jmp_buf belongs to. Since R-P1.10 a thread resolves to the same slot
     * through its thread-local storage, and slot->exit_jmp is a frame in
     * proc_task() -- the task that entered app_main(). A longjmp from any other
     * task would land on that task's stack, which is the corruption this guard
     * has always existed to prevent. Only the process's own task may take it.
     */
    if (slot != NULL && slot->exit_jmp != NULL &&
        slot->info.task == xTaskGetCurrentTaskHandle()) {
        slot->exit_status = status;
        espix_longjmp(*slot->exit_jmp, 1);
    }

    /* A kernel process has no frame to jump to, and no app to tear down: its
     * own task ends it, as returning from its function would. */
    if (slot != NULL && slot->app == NULL &&
        slot->info.task == xTaskGetCurrentTaskHandle()) {
        espix_proc_reap_self(slot, ESPIX_PROC_EXITED, status);
    }

    /*
     * POSIX says exit() from any thread ends the process. espix ends the calling
     * thread instead and says so, because the alternative is undefined behaviour
     * rather than a slower correct answer. Recorded in docs/KNOWN-ISSUES.md: an
     * app that wants its process to end should exit from the task that entered
     * app_main().
     *
     * An app's thread leaves as pthread_exit() would, so it is out of the
     * process's books and a join on it returns. Deleting it bare left an entry
     * naming a freed task, which the process's own end then deleted again.
     */
    espix_klog(ESPIX_KLOG_WARN, TAG,
               "exit(%d) from a task that is not the process's own; "
               "ending that task only", status);
    espix_pthread_exit_self();
    vTaskDelete(NULL);

    /* Deleting the calling task does not return; this is for the compiler, which
     * cannot know that vTaskDelete(NULL) is terminal. Reaching it would be a
     * FreeRTOS bug, so it is unreachable rather than a spin. */
    __builtin_unreachable();
}

static void elf_run_array(void (**array)(void), uint32_t count, bool reverse)
{
    for (uint32_t i = 0; i < count; i++) {
        void (*const fn)(void) = array[reverse ? count - i - 1 : i];
        if (fn != NULL && (uintptr_t)fn != UINTPTR_MAX) {   /* UINTPTR_MAX: a legacy .ctors sentinel */
            fn();
        }
    }
}

/* Destructors run on exit() or a return from main, on the process's own task; never in teardown. */
void espix_proc_app_fini(espix_proc_slot_t *slot)
{
    if (slot == NULL || slot->app == NULL || !slot->app->elf_valid || !slot->app->elf.init_done ||
        slot->info.task != xTaskGetCurrentTaskHandle()) {
        return;
    }
    slot->app->elf.init_done = false;
    elf_run_array(slot->app->elf.fini_array, slot->app->elf.fini_count, slot->app->elf.fini_reverse);
}

/* An exec's end of the old program on the process's own task: its image, memory and handles go; the process stays. */
static void mmode_exec_reset(espix_proc_slot_t *slot)
{
    TaskHandle_t const task = xTaskGetCurrentTaskHandle();
    espix_posix_exec_reset(slot);
    espix_proc_sig_exec(slot);
    espix_libc_release(slot);
    if (slot->app->elf_valid) {
        slot->app->elf.init_done = false;     /* an exec runs no destructors */
        esp_elf_deinit(&slot->app->elf);
        slot->app->elf_valid = false;
    }
    free(slot->app->image);
    slot->app->image = NULL;
    espix_proc_regions_release(slot);
    espix_gfx_recover(slot->info.pid);
    espix_audio_streams_recover((void *)task);
    espix_display_task_gone((void *)task);
    espix_pm_task_gone((void *)task);
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->loading = true;
    xSemaphoreGive(g_espix_proc_lock);
}

/*
 * An exec whose program needs another task than this one -- a bigger stack, an internal one, its own core.
 * The process goes on there, its streams and descriptors as they are, and this task ends. Returns only
 * when there is no such task to be had.
 */
static void task_move(espix_proc_slot_t *slot, const task_shape_t *shape)
{
    TaskStatus_t st;
    vTaskGetInfo(NULL, &st, pdFALSE, eRunning);

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->app->task_moved = true;
    const bool ok = app_task_start(slot, shape) == pdPASS;
    if (ok) {
        slot->cpu_threads_done += st.ulRunTimeCounter;
#if CONFIG_ESPIX_UMODE
        if (slot->app->um != NULL) {
            ((espix_um_thread_t *)slot->app->um)->task = slot->info.task;
        }
#endif
    } else {
        slot->app->task_moved = false;
    }
    xSemaphoreGive(g_espix_proc_lock);
    if (ok) {
        espix_shell_set_current(NULL);
        vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_PROC_IDX, NULL);
        espix_task_end();
    }
}

static void proc_task(void *arg)
{
    espix_proc_slot_t *slot = arg;

    /*
     * Wait until the parent has finished admitting us to the process table.
     *
     * xTaskCreate() starts this task at CONFIG_ESPIX_PROC_PRIORITY, which is
     * *higher* than the serial console's shell, so the child preempts the
     * parent the instant it is created, before espix_proc_spawn_elf()
     * has stored the task handle in the slot. An app that called getpid() or
     * installed a signal handler in that window found no table entry for itself
     * at all: its slot still read task=NULL, state=READY.
     *
     * The parent holds this lock across the whole admission, so taking it here
     * is precisely "wait until I am fully in the table". The mutex carries
     * priority inheritance, so the lower-priority parent is boosted to finish
     * rather than left behind.
     */
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    xSemaphoreGive(g_espix_proc_lock);
    vTaskSetThreadLocalStoragePointer(NULL, ESPIX_TLS_PROC_IDX, slot);

    /* Inherit the launching session so the app's stdio and any espix_printf()
     * from this task reach whoever ran it. */
    espix_shell_set_current(slot->info.session);

    /*
     * Point this process's stdin, stdout and stderr at the session, so an app's
     * own printf() lands where the user is rather than on the serial console,
     * and its getchar() reads what the user sent rather than the UART.
     *
     * They are the process's own -- slot->std, the streams behind its
     * descriptors 0-2 -- so this affects this process alone, and every thread it
     * makes shares them.
     *
     * Three separate objects because they genuinely go to different places:
     * over SSH stdout is CHANNEL_DATA, stderr is CHANNEL_EXTENDED_DATA, and
     * stdin is the queue the connection task fills. They had to be distinct
     * even when two of them landed in the same place: `done:` closes each one
     * it made, so one object behind two of them would be closed twice.
     *
     * What the line redirected to a file is not among them: those are
     * descriptors of the process's own (redirects_take()), in its table from
     * its start, or streams of an app's that has none.
     *
     * A foreground process's streams go through espix_session_write(), which
     * leads a pipeline's stage to its pipe without the process holding the
     * shell's FILE. A backgrounded one outlives the line, so it has the
     * transport's own.
     *
     * All of it is gated on open_stream, which every transport with a terminal
     * has.
     */
    espix_session_t *const session = slot->info.session;

    /* The same process on a new task (task_move()) has its streams already. */
    const bool moved = slot->app->task_moved;
    slot->app->task_moved = false;
    if (!moved) {
        /* The kernel's own until something below replaces them: the console. */
        slot->std[0] = stdin;
        slot->std[1] = stdout;
        slot->std[2] = stderr;
    }

    if (moved) {
        /* nothing to make */
    } else if (slot->detached) {
        /* A fork's child of a process that left its session: the same streams its parent has. */
        for (int fd = 0; fd < 3; fd++) {
            slot->own_std[fd] = detached_stream(slot, fd);
            if (slot->own_std[fd] != NULL) {
                slot->std[fd] = slot->own_std[fd];
            }
        }
    } else if (session != NULL && session->open_stream != NULL) {
        FILE *out = NULL;
        FILE *err = NULL;

        if (slot->foreground) {
            out = funopen(session, NULL, proc_write_out, NULL, NULL);
            err = funopen(session, NULL, proc_write_err, NULL, NULL);
            /* Line buffered, matching what the transport's own streams do:
             * output should appear as it is produced, and a packet per
             * character would be absurd. */
            if (out != NULL) { setvbuf(out, NULL, _IOLBF, 128); }
            if (err != NULL) { setvbuf(err, NULL, _IOLBF, 128); }
        } else {
            out = session->open_stream(session, ESPIX_STREAM_OUT);
            err = session->open_stream(session, ESPIX_STREAM_ERR);
        }

        if (out != NULL) {
            slot->std[1] = slot->own_std[1] = out;
        }
        if (err != NULL) {
            slot->std[2] = slot->own_std[2] = err;
        }

        FILE *const in = session->open_stream(session, ESPIX_STREAM_IN);
        if (in != NULL) {
            slot->std[0]   = slot->own_std[0] = in;
            slot->std_tty  = session->tty;
        }
    }

    /* A vfork's child that exec'd keeps its descriptors: its stdio goes through them, not to the session. */
    espix_posix_std_reroute(slot);

    /*
     * 126 unless something says otherwise, which is what a shell answers for
     * "found it and could not run it" -- cmd_run.c already returns 126 for a
     * missing execute bit and for a bad magic number. These four load failures
     * are the same kind of answer and used to report -1, which is not a valid
     * exit status at all: it shows as `[exit -1]` locally and as 255 over SSH,
     * where it is indistinguishable from ssh's own transport failures.
     */
    volatile int  status = 126;
    volatile bool ran    = false;

    /* exit()'s landing site while the app runs; see the call below. */
    jmp_buf exit_jb;

#if CONFIG_ESPIX_UMODE
    /* A fork's child has its parent's image already. */
    if (slot->app->fork != NULL) {
        goto umode;
    }
#endif

    esp_err_t    err;
    task_shape_t shape;
    goto start;

exec:
    /* The program an exec has put in slot->app, on this task if it will do. */
    slot->app->exec_next = false;
    shape = app_task_shape(slot->app->path, slot->app->cmd);
    if (shape.stack > slot->app->task_stack || (shape.internal && !slot->app->task_internal) ||
        (shape.core != tskNO_AFFINITY && shape.core != slot->app->task_core)) {
        task_move(slot, &shape);
        espix_eprintf(slot->info.session, "espix: %s: no task to run it\n", slot->app->path);
        status = 126;
        goto done;
    }

start:
    if (slot->app->cmd != NULL) {
        ran    = true;
        status = espix_kcmd_run(slot);
        if (slot->app->exec_next) {
            goto exec;
        }
        goto done;
    }

    errno = 0;
    err = load_image(slot->app->path, &slot->app->image, &slot->info.image_bytes);
    if (err != ESP_OK) {
        /* The open's own errno when there is one: a full descriptor table is not a missing file. */
        const int why = errno;
        const char *what = (err == ESP_ERR_NOT_FOUND && why != 0) ? strerror(why) : esp_err_to_name(err);
        espix_klog(ESPIX_KLOG_ERROR, TAG, "pid %d: cannot load %s: %s", (int)slot->info.pid, slot->app->path, what);
        espix_eprintf(slot->info.session, "espix: %s: %s\n", slot->app->path, what);
        /* Not there is 127, as a shell says; there but unreadable, 126. */
        status = (err == ESP_ERR_NOT_FOUND && (why == 0 || why == ENOENT || why == ENOTDIR)) ? 127 : 126;
        goto done;
    }

    /*
     * Refuse an image built for another architecture, and say which.
     *
     * This is the S3-versus-S31 trap that cost a session: an Xtensa app staged
     * by a hand-run build, pushed to an S31 board, loads, gets as far as
     * relocation, and fails with "undefined symbol: __divsf3". That is true and
     * it points at the architecture -- but only if you already suspect it.
     *
     * The machine field in the ELF header says it outright, and reading it
     * costs two bytes. e_machine is at 18 in both ELF32 and ELF64, little
     * endian here, which is also why this does not need the header typedef.
     */
    {
        const uint16_t machine = (uint16_t)(slot->app->image[18] |
                                            ((uint16_t)slot->app->image[19] << 8));
#if CONFIG_IDF_TARGET_ARCH_RISCV
        const uint16_t mine      = 243;         /* EM_RISCV */
        const char    *mine_name = "RISC-V";
#else
        const uint16_t mine      = 94;          /* EM_XTENSA */
        const char    *mine_name = "Xtensa";
#endif
        if (machine != mine) {
            const char *theirs = (machine == 94)  ? "Xtensa"
                               : (machine == 243) ? "RISC-V"
                               : "another architecture";
            espix_klog(ESPIX_KLOG_ERROR, TAG,
                       "pid %d: %s is a %s binary; this kernel runs %s apps",
                       (int)slot->info.pid, slot->app->path, theirs, mine_name);
            espix_eprintf(slot->info.session,
                          "espix: %s: built for %s; this kernel runs %s apps\n",
                          slot->app->path, theirs, mine_name);
            goto done;                          /* status stays 126 */
        }
    }

#if CONFIG_ESPIX_UMODE
    /* A static executable runs in U-mode in its own address space; exit and faults land at exit_jb. */
    if (espix_um_is_exec(slot->app->image, slot->info.image_bytes)) {
umode:
        ran = true;
        for (;;) {
            if (!espix_proc_loaded()) {
                status = 128 + SIGKILL;     /* killed while it loaded: ends as a kill does */
                slot->term_sig = SIGKILL;
                break;
            }
            slot->exit_jmp = &exit_jb;
            const int how = espix_setjmp(exit_jb);
            if (how == 0) {
                const char *why = (slot->app->fork != NULL) ? espix_um_fork_run(slot) : espix_um_exec(slot);
                espix_eprintf(slot->info.session, "espix: %s: %s\n", slot->app->path, why);
                ran = false;
                break;
            }
            if (how != ESPIX_PROC_EXEC_JUMP) {
                status = slot->exit_status;
                break;
            }
            /* An exec: the same process, its new program started from here. */
            slot->exit_jmp = NULL;
            espix_um_exec_reset(slot);
            espix_libc_release(slot);
            goto exec;
        }
        slot->exit_jmp = NULL;
        goto done;
    }
#endif

    if (esp_elf_init(&slot->app->elf) != 0) {
        espix_eprintf(slot->info.session, "espix: %s: ELF init failed\n",
                     slot->app->path);
        goto done;
    }
    slot->app->elf_valid = true;

    /* An app built with its own libc names the libc.so it was linked against; a static one, none. */
    static const uint8_t k_no_libc[ESPIX_LIBC_ID_LEN];
    uint8_t libc_id[ESPIX_LIBC_ID_LEN];
    slot->app->abi = (uint8_t)espix_app_abi(slot->app->image, slot->info.image_bytes, libc_id);
    const char *const refused = espix_abi_refusal(slot->app->abi);
    if (refused != NULL) {
        espix_eprintf(slot->info.session, "espix: %s: %s\n", slot->app->path, refused);
        goto done;
    }
    if (slot->app->abi == 0) {
        redirects_to_streams(slot);
    }
    const bool wants_libc = memcmp(libc_id, k_no_libc, sizeof(libc_id)) != 0;
    espix_libc_app_init(slot);

    missing_sym_t missing = { .since = esp_log_timestamp() };
    relocate_ctx_t rctx = { slot, -1, xSemaphoreCreateBinary(), wants_libc ? libc_id : NULL, NULL };
    if (rctx.done == NULL ||
        xTaskCreate(relocate_task, "espix:elfreloc", 8192, &rctx,
                    CONFIG_ESPIX_PROC_PRIORITY, NULL) != pdPASS) {
        if (rctx.done != NULL) {
            vSemaphoreDelete(rctx.done);
        }
        espix_eprintf(slot->info.session, "espix: %s: no task to relocate\n",
                     slot->app->path);
        goto done;
    }
    (void)xSemaphoreTake(rctx.done, portMAX_DELAY);
    vSemaphoreDelete(rctx.done);

    if (rctx.libc_why != NULL) {
        espix_eprintf(slot->info.session, "espix: %s: %s\n", slot->app->path, rctx.libc_why);
        goto done;
    }
    if (rctx.rc != 0) {
        const char *const sym = missing_symbol_name(&missing);

        if (sym[0] != '\0') {
            espix_eprintf(slot->info.session, "espix: %s: undefined symbol: %s\n",
                         slot->app->path, sym);
        } else {
            /* The fallback is the exact wording from before the lookup existed,
             * so a reworded upstream message costs nothing but the detail. */
            espix_eprintf(slot->info.session, "espix: %s: relocation failed: dmesg has the reason\n",
                         slot->app->path);
        }
        goto done;
    }

    /* Debug, not info: every spawn would otherwise print a line above the
     * app's own output. Still recorded, so `dmesg` can show it. */
    espix_klog(ESPIX_KLOG_DEBUG, TAG, "pid %d: %s relocated (%u bytes)",
               (int)slot->info.pid, slot->info.name,
               (unsigned)slot->info.image_bytes);
    /* The program runs from the loader's copies, which hold nothing of the file's buffer. */
    free(slot->app->image);
    slot->app->image = NULL;

    if (slot->app->elf.entry == NULL) {
        espix_eprintf(slot->info.session, "espix: %s: no entry point\n",
                     slot->app->path);
        goto done;
    }

    /*
     * The confinement starts here, not at spawn: everything above this line is
     * espix loading a program, and everything below it is the program running.
     * See root_active in espix_proc_priv.h -- arming any earlier means the
     * loader cannot read a binary from outside the root, which is every binary.
     * A kill that came during the load ends it here; from here one may delete it.
     */
    if (!espix_proc_loaded()) {
        status = 128 + SIGKILL;         /* killed while it loaded: ends as a kill does */
        slot->term_sig = SIGKILL;
        ran    = true;
        goto done;
    }

    /*
     * Called directly rather than through esp_elf_request(), which is
     * "elf->entry(argc, argv); return 0;" — it throws the app's return value
     * away, so an exit status could never reach the shell. This replicates its
     * only other behaviour (the NULL check above). Do not "fix" this back.
     */
    /*
     * The app runs with a way out that is not "delete this task".
     *
     * The app's exit syscall longjmps back here (espix_proc_exit()), so it lands
     * on the same teardown a normal return from main() gets -- streams closed,
     * the ELF released, the slot marked EXITED with the app's status.
     *
     * The jmp_buf is a local, so it is alive exactly as long as this frame is,
     * and exit_jmp is cleared before the teardown so nothing can jump into a
     * frame on its way out. status is assigned in both arms: the value the entry
     * call would have written is indeterminate after a longjmp.
     */
    ran = true;
    slot->exit_jmp = &exit_jb;

    const int how = espix_setjmp(exit_jb);
    if (how == 0) {
        /* envp too, which a POSIX app's entry sets environ from; an IDF app's app_main() takes two. */
        esp_elf_t *const elf = &slot->app->elf;
        elf->init_done = true;
        elf_run_array(elf->preinit_array, elf->preinit_count, false);
        elf_run_array(elf->init_array, elf->init_count, elf->init_reverse);

        int (*const entry)(int, char **, char **) =
            (int (*)(int, char **, char **))(void (*)(void))elf->entry;
        status = entry(slot->app->argc, slot->app->argv, slot->app->envp);

        /* Returned with a terminating signal still pending -- one that ended a
         * read as EOF rather than jump out of it. It is what ended the app. */
        const int sig = espix_proc_termsig(slot);
        if (sig != 0) {
            status = 128 + sig;
            slot->term_sig = (uint8_t)sig;
        } else {
            espix_proc_app_fini(slot);
        }
    } else if (how == ESPIX_PROC_EXEC_JUMP) {
        /* An exec: the same process, its new program started from here. */
        slot->exit_jmp = NULL;
        mmode_exec_reset(slot);
        goto exec;
    } else {
        status = slot->exit_status;
    }

    slot->exit_jmp = NULL;

done:
    /* A killer stands off from here: the flushes below hold the streams' locks, and a redirect's, the filesystem's. */
    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    slot->exiting = true;
    xSemaphoreGive(g_espix_proc_lock);
    redirects_drop(slot->app->std_kfd);     /* an image that never ran */

    /*
     * Close the session's streams here, while the session still exists.
     *
     * Leaving them to anything later was a use-after-free. These streams write
     * through the session, whose transport for an SSH connection is the channel
     * -- and the channel, its transmit lock included, is freed as soon as the
     * session ends. The session ends when this process is marked finished, three
     * lines below. A close that ran after that took a deleted semaphore handle
     * and panicked in xQueueReceive with a LoadProhibited.
     *
     * That is why `ssh host <cmd>` once truncated an app's output about a third
     * of the time: the device rebooted mid-command. It never touched builtins,
     * which run on the connection's own task and own no streams, nor an
     * interactive session, which outlives the command, nor the console, whose
     * open_stream is NULL.
     *
     * Nothing of this process may touch the session after espix_proc_finish().
     */
    {
#if !CONFIG_ESPIX_UMODE
        /* Nothing guards the end of a stack without an MMU; one used to its last bytes has likely overrun. */
        const UBaseType_t left = uxTaskGetStackHighWaterMark(NULL);
        if (left < 512) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "pid %d: only %u bytes of its stack went unused, so it may have overrun it; "
                       "link it with -Wl,-z,stack-size=",
                       (int)slot->info.pid, (unsigned)left);
        }
#endif
        /* What the app had as stdout and stderr may not be ours -- the console's,
         * or a stream it opened and assigned -- and returning from main() is
         * exit(), which flushes them. Ours are flushed by their fclose below. */
        for (int fd = 1; fd <= 2; fd++) {
            FILE *const f = slot->std[fd];
            if (f != NULL && f != slot->own_std[1] && f != slot->own_std[2]) {
                fflush(f);
            }
        }

        /* Back to the kernel's first, so nothing still running in the process
         * -- a thread the reaper has yet to end -- reaches a stream once it is
         * closed. Each stream we made is closed exactly once, and closing the
         * out/err wrappers flushes them through espix_session_write() while
         * the redirect FILE is still the shell's to close. */
        slot->std[0]  = stdin;
        slot->std[1]  = stdout;
        slot->std[2]  = stderr;
        if (slot->std_tty_ref) {
            espix_tty_put(slot->std_tty);
            slot->std_tty_ref = false;
        }
        slot->std_tty = NULL;

        for (int fd = 2; fd >= 0; fd--) {
            if (slot->own_std[fd] != NULL) {
                fclose(slot->own_std[fd]);
                slot->own_std[fd] = NULL;
            }
        }
    }

    espix_shell_set_current(NULL);

    /*
     * Hand the process to the reaper rather than tearing it down here. The
     * reaper runs release_resources() and finish() and then deletes this task,
     * so prvDeleteTCB -- the PSRAM stack free -- happens on a normal task
     * instead of on the idle task's small internal stack. This does not
     * return. See R-P1.6.
     *
     * The streams were closed above, before this point, and deliberately so:
     * closing a funopen stream writes into the session and can block, which is
     * exactly what must not happen on the reaper.
     */
    espix_proc_reap_self(slot,
                         ran ? ESPIX_PROC_EXITED : ESPIX_PROC_FAULTED,
                         status);
}

void espix_proc_streams_leave(espix_proc_slot_t *slot)
{
    espix_tty_t *const t = slot->std_tty;
    if (slot->detached) {
        return;
    }
    /* A vfork's child has its parent's until an exec gives it its own. */
    if (slot->app->vfork_jb != NULL) {
        slot->detached = true;
        return;
    }
    if (t != NULL && !slot->std_tty_ref) {
        espix_tty_get(t);
        slot->std_tty_ref = true;
    }
    slot->detached = true;
    for (int fd = 0; fd < 3; fd++) {
        FILE *const old = slot->own_std[fd];
        if (old == NULL) {
            continue;
        }
        FILE *const f = detached_stream(slot, fd);
        if (slot->std[fd] == old) {
            slot->std[fd] = (f != NULL) ? f : (fd == 0) ? stdin : (fd == 1) ? stdout : stderr;
        }
        slot->own_std[fd] = f;
        fflush(old);
        /* A thread may hold it still; then it stays, flushed and unreachable. */
        espix_pid_t tids[1];
        TaskHandle_t tasks[1];
        xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
        const bool alone = espix_pthread_list_locked(slot, tids, tasks, 1) == 0;
        xSemaphoreGive(g_espix_proc_lock);
        if (alone) {
            fclose(old);
        }
    }
}

/*
 * Close a stream of a process whose tasks are all gone. What they had not written is dropped, and so is a lock
 * that one of them died with: libc makes another. So nothing here waits, for a terminal or for the dead.
 */
void espix_proc_stream_drop(FILE *f)
{
    if (f == NULL || !(f->flags & __SBUF)) {
        return;
    }
    struct __file_bufio *const b = (struct __file_bufio *)f;
    if ((uintptr_t)f->lock > 1) {       /* 1 is libc's word for a stream without */
        vSemaphoreDelete((SemaphoreHandle_t)f->lock);
        f->lock = NULL;
    }
    b->len = b->off = 0;
    fclose(f);
}

/*
 * Forget a force-killed process's streams, and say whether espix had made any.
 *
 * Deleting the task closes nothing: the streams are slot->std, not libc's, and
 * picolibc keeps no per-task stdio for FreeRTOS's teardown to clean up. That
 * teardown used to fclose them under newlib, from the killer's task or from
 * IDLE, and a process killed mid-write was still holding the FILE's lock and the
 * SSH channel's tx_lock -- so the close blocked forever, stranding the session
 * or, on IDLE, taking the board down.
 *
 * They are closed once its threads have ended too, by espix_proc_stream_drop().
 * Pointing the slot back at the kernel's streams is what keeps a thread the
 * reaper has yet to end from writing into a session that is about to go away.
 *
 * Returns whether espix's streams were installed, so the caller can say so once
 * it has dropped the lock. Called with the process suspended and the table lock
 * held. Idempotent.
 */
bool espix_proc_detach_streams(espix_proc_slot_t *slot)
{
    if (slot == NULL) {
        return false;
    }

    const bool had_ours = (slot->std[0] != NULL && slot->std[0] != stdin)  ||
                          (slot->std[1] != NULL && slot->std[1] != stdout) ||
                          (slot->std[2] != NULL && slot->std[2] != stderr);

    slot->std[0] = stdin;
    slot->std[1] = stdout;
    slot->std[2] = stderr;
    return had_ours;
}

/* Give back a slot whose spawn failed before its task existed. Under the lock. */
static void spawn_abandon(espix_proc_slot_t *slot)
{
    if (slot->app != NULL) {
        free(slot->app->argv_block);
        free(slot->app->env_block);
        free(slot->app);
    }
    espix_trace_drop(slot);
    memset(slot, 0, sizeof(*slot));
}

/* The owner and group a program's set-id bits give it, unless its mount is nosuid; answers the bits that counted. */
static mode_t set_ids(const char *abs, uint16_t *uid, uint16_t *gid)
{
    struct stat st;
    if (stat(abs, &st) != 0 || (espix_fs_mount_flags(&st) & ESPIX_FS_NOSUID)) {
        return 0;
    }
    if (st.st_mode & S_ISUID) {
        *uid = (uint16_t)st.st_uid;
    }
    if (st.st_mode & S_ISGID) {
        *gid = (uint16_t)st.st_gid;
    }
    return st.st_mode & (S_ISUID | S_ISGID);
}

static esp_err_t spawn_prog(espix_prog_t *g, espix_session_t *session, const char *root,
                            bool foreground, const int kfd[3], espix_pid_t *out_pid)
{
    /*
     * Nothing starts once the system is leaving and its services have stopped.
     */
    if (espix_shutdown_closed()) {
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * A root only ever narrows. If the caller is itself confined, the root it
     * asks for must be inside its own -- otherwise a process could escape by
     * spawning a child with a wider view and talking to it.
     *
     * Nothing can reach this today: only the shell spawns, and a session is
     * never confined. It is here because it is the invariant that makes the
     * feature worth anything, and it is cheaper to write now than to remember
     * when espix grows a spawn call for apps.
     */
    const char *const caller_root = espix_proc_root();

    if (caller_root[0] != '\0' &&
        (root == NULL || !espix_fs_within(root, caller_root))) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);

    espix_proc_slot_t *slot = espix_proc_alloc_slot();
    if (slot == NULL) {
        xSemaphoreGive(g_espix_proc_lock);
        return ESP_ERR_NO_MEM;      /* process table full of live processes */
    }

    slot->app = heap_caps_calloc(1, sizeof(*slot->app),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (slot->app == NULL) {
        memset(slot, 0, sizeof(*slot));
        xSemaphoreGive(g_espix_proc_lock);
        return ESP_ERR_NO_MEM;
    }
    slot->info.kind = ESPIX_PROC_APP;

    slot->app->argv_block = slot->app->argv = g->argv;
    slot->app->argc       = g->argc;
    g->argv = NULL;

    /* Copied here, under the table lock and before the task exists, for the
     * same reason the credentials are: the session lives on the caller's stack
     * and a backgrounded process outlives the command that started it. */
    const esp_err_t err = copy_env(session, slot);
    if (err != ESP_OK) {
        spawn_abandon(slot);
        xSemaphoreGive(g_espix_proc_lock);
        return err;
    }

    strlcpy(slot->app->path, g->abs, sizeof(slot->app->path));
    slot->app->cmd = g->cmd;
    memcpy(slot->app->std_kfd, kfd, sizeof(slot->app->std_kfd));
    slot->app->err_to_out = session != NULL && session->err_to_out && kfd[2] == 0;
    strlcpy(slot->info.name, g->name, sizeof(slot->info.name));
    slot->info.pid        = espix_proc_next_pid();

    /* Who asked for it -- usually its shell -- which a child's exit is reported
     * to; and its group, which is the job ^C reaches. */
    {
        const espix_proc_slot_t *const parent = espix_proc_self();
        slot->info.ppid = (parent != NULL) ? parent->info.pid : ESPIX_PID_NONE;
        slot->info.pgid = espix_proc_group_for(parent, 0, slot->info.pid);
        slot->info.sid  = (parent != NULL) ? parent->info.sid : slot->info.pid;
        slot->umask     = (parent != NULL) ? parent->umask : 022;
    }

    slot->info.state      = ESPIX_PROC_READY;
    slot->info.session    = session;

    slot->wake_fd         = -1;     /* made by the first select() */
    slot->foreground      = foreground;
    slot->loading         = true;

    /*
     * Credentials, copied now rather than followed later. A session with no
     * session at all is espix starting something itself, which is root.
     */
    slot->info.uid     = (session != NULL) ? session->uid : 0;
    slot->info.gid     = (session != NULL) ? session->gid : 0;
    slot->info.ngroups = (session != NULL) ? session->ngroups : 0;
    for (uint8_t i = 0; i < slot->info.ngroups; i++) {
        slot->info.groups[i] = session->groups[i];
    }

    /*
     * setuid and setgid: the process takes the *binary's* owner rather than the
     * caller's. This is the one place in espix where a credential comes from
     * somewhere other than the session, so it is the only place privilege can
     * be raised without a password.
     *
     * What keeps that safe is that making a root-owned setuid binary already
     * requires root: espix_fs_chown() refuses to change an owner for anyone
     * else, and chowning clears these bits. Setting setuid on a file you own
     * grants nothing, because it already ran as you.
     *
     * On the S3 this is a guardrail rather than a boundary -- there is no MMU,
     * so a loaded app shares the address space with the kernel either way. It
     * is implemented because the S31 has an MMU and that stops being true.
     */
    const mode_t setid = set_ids(g->abs, &slot->info.uid, &slot->info.gid);
    /* Into the set as well as the primary: the check matches against
     * the set, so a gid that only landed in `gid` would be claimed and
     * never usable. */
    if ((setid & S_ISGID) && slot->info.ngroups < ESPIX_NGROUPS_MAX) {
        slot->info.groups[slot->info.ngroups++] = slot->info.gid;
    }
    if (setid != 0) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: runs as uid %u gid %u", g->name,
                   (unsigned)slot->info.uid, (unsigned)slot->info.gid);
    }

    /*
     * The root, and then the cwd that has to agree with it.
     *
     * Inherited cwd is right for an unconfined process -- a child starts where
     * its parent stood, as everywhere else -- but a confined one cannot start
     * at a session cwd that lies outside its root, or its very first relative
     * path would resolve somewhere it may not name. The root is the sane
     * starting point, and it is the one directory it is guaranteed to have.
     */
    strlcpy(slot->app->root, (root != NULL) ? root : "", sizeof(slot->app->root));

    /*
     * Not armed yet: a root_active set now would confine the *loader*, and the
     * app would die with ESP_ERR_NOT_FOUND on a binary that is plainly there.
     * The block is fresh and zeroed, so this only says it.
     */
    slot->app->root_active = false;

    const char *const start =
        (session != NULL && session->cwd[0] != '\0') ? session->cwd : "/";

    if (slot->app->root[0] != '\0' && !espix_fs_within(start, slot->app->root)) {
        strlcpy(slot->app->cwd, slot->app->root, sizeof(slot->app->cwd));
    } else {
        strlcpy(slot->app->cwd, start, sizeof(slot->app->cwd));
    }

    if (slot->app->root[0] != '\0') {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: rooted at %s", g->name, slot->app->root);
    }
    slot->info.started_us = esp_timer_get_time();
    slot->info.exit_code  = 0;

    /*
     * A PSRAM stack, because an app can need far more than internal RAM holds --
     * the Quake 2 port wants a quarter of a megabyte -- and a stack is the one
     * thing that cannot spill. Deleted with the matching vTaskDeleteWithCaps()
     * on both the self-exit and kill paths.
     */
    const task_shape_t shape = app_task_shape(g->abs, g->cmd);
    if (app_task_start(slot, &shape) != pdPASS) {
        spawn_abandon(slot);
        xSemaphoreGive(g_espix_proc_lock);
        return ESP_ERR_NO_MEM;
    }

    slot->info.state = ESPIX_PROC_RUNNING;
    if (foreground) {
        espix_proc_fg_spawned_locked(session, espix_proc_self(), slot->info.pgid);
    }

    if (out_pid != NULL) {
        *out_pid = slot->info.pid;
    }

    xSemaphoreGive(g_espix_proc_lock);
    return ESP_OK;
}

esp_err_t espix_proc_spawn_elf(const char *abs_path, int argc, char **argv,
                               espix_session_t *session, const char *root,
                               bool foreground, espix_pid_t *out_pid)
{
    if (abs_path == NULL || abs_path[0] != '/' || argc < 1 || argv == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (root != NULL && root[0] != '/') {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_espix_proc_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    espix_prog_t *g = NULL;
    const int r = espix_prog_find(abs_path, argc, argv, &g);
    if (r != 0) {
        errno = -r;
        return (r == -ENOENT) ? ESP_ERR_NOT_FOUND : (r == -EACCES) ? ESP_ERR_NOT_ALLOWED
             : (r == -ENOMEM) ? ESP_ERR_NO_MEM : ESP_ERR_NOT_SUPPORTED;
    }
    int kfd[3] = { 0 };
    const esp_err_t err = (session != NULL && !redirects_take(session, kfd))
                              ? ESP_ERR_NO_MEM : spawn_prog(g, session, root, foreground, kfd, out_pid);
    if (err != ESP_OK) {
        redirects_drop(kfd);
    }
    espix_prog_free(g);
    return err;
}

/* The task an app at abs_path runs on: its stack size and core. */
/* The stack an app links itself to ask for (-z stack-size), as Linux's no-MMU loader reads it: PT_GNU_STACK's size, or 0. */
static uint32_t elf_stack_size(const char *path)
{
    elf32_hdr_t eh;
    uint32_t    size = 0;
    FILE *const f    = fopen(path, "rb");
    if (f != NULL && fread(&eh, 1, sizeof(eh), f) == sizeof(eh) && eh.phentsize == sizeof(elf32_phdr_t)) {
        for (int i = 0; i < eh.phnum; i++) {
            elf32_phdr_t ph;
            if (fseek(f, (long)(eh.phoff + i * sizeof(ph)), SEEK_SET) != 0 || fread(&ph, 1, sizeof(ph), f) != sizeof(ph)) {
                break;
            }
            if (ph.type == PT_GNU_STACK) {
                size = ph.memsz;
                break;
            }
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    return size;
}

/* PIE exists only on the S31's core 1, and moving an app there at its first PIE instruction faulted. */
#if SOC_CPU_HAS_PIE
#define MMODE_CORE 1
#else
#define MMODE_CORE tskNO_AFFINITY
#endif

static task_shape_t app_task_shape(const char *abs_path, const espix_cmd_t *cmd)
{
    if (cmd != NULL) {
        /* What the command asks for is measured from its own frame; the rest is proc_task()'s and kcmd.c's. */
        return (task_shape_t){ .stack = ((cmd->stack != 0) ? cmd->stack : ESPIX_CMD_STACK) + 1024,
                               .core = tskNO_AFFINITY, .internal = cmd->internal_stack };
    }
#if CONFIG_ESPIX_UMODE
    /* A U-mode app's own stack is in its address space; this one is only its kernel stack. No PIE in it; it
     * stays on the core it first runs on, for the FPU. */
    if (espix_um_file_is_exec(abs_path)) {
        return (task_shape_t){ .stack = CONFIG_ESPIX_UM_KSTACK, .core = tskNO_AFFINITY };
    }
#endif
    /* Without an MMU the stack cannot grow, and a syscall runs on it too: the default, or more if the app asks. */
    const uint32_t asked = elf_stack_size(abs_path);
    return (task_shape_t){ .stack = (asked > CONFIG_ESPIX_PROC_STACK_SIZE) ? (asked + 15u) & ~15u
                                                                          : CONFIG_ESPIX_PROC_STACK_SIZE,
                           .core = MMODE_CORE };
}

/* A task of that shape for the process, which slot->info.task then names. Under the lock, which proc_task() waits for. */
static BaseType_t app_task_start(espix_proc_slot_t *slot, const task_shape_t *shape)
{
    /* FreeRTOS truncates task names to configMAX_TASK_NAME_LEN anyway; do it
     * explicitly so the app name, not the "app:" prefix, is what gets cut. */
    char task_name[configMAX_TASK_NAME_LEN];
    snprintf(task_name, sizeof(task_name), "app:%.*s", (int)(sizeof(task_name) - sizeof("app:")), slot->info.name);

    TaskHandle_t task = NULL;
    const BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        proc_task, task_name, shape->stack, slot, CONFIG_ESPIX_PROC_PRIORITY, &task, shape->core,
        shape->internal ? (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : ESPIX_STACK_CAPS);
    if (ok == pdPASS) {
        slot->info.task         = task;
        slot->app->task_stack    = shape->stack;
        slot->app->task_core     = shape->core;
        slot->app->task_internal = shape->internal;
    }
    return ok;
}

static int vec_count(char *const *v)
{
    int n = 0;
    while (v != NULL && v[n] != NULL) {
        n++;
    }
    return n;
}

/* A child's copy of its parent's program: argv, environment and paths. */
static espix_proc_app_t *child_app(const espix_proc_app_t *pa)
{
    espix_proc_app_t *const app = heap_caps_calloc(1, sizeof(*app), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (app == NULL) {
        return NULL;
    }
    /* Without an MMU the program has this very array, and may have put a NULL in it, as find does for -exec. */
    int argc = 0;
    while (argc < pa->argc && pa->argv[argc] != NULL) {
        argc++;
    }
    app->argv_block = espix_proc_pack_vec(argc, pa->argv);
    app->env_block  = (pa->envp != NULL) ? espix_proc_pack_vec(vec_count(pa->envp), pa->envp) : NULL;
    if (app->argv_block == NULL || (pa->envp != NULL && app->env_block == NULL)) {
        free(app->argv_block);
        free(app->env_block);
        free(app);
        return NULL;
    }
    app->argv        = app->argv_block;
    app->argc        = argc;
    app->envp        = app->env_block;
    app->root_active = pa->root_active;
    strlcpy(app->path, pa->path, sizeof(app->path));
    strlcpy(app->cwd, pa->cwd, sizeof(app->cwd));
    strlcpy(app->root, pa->root, sizeof(app->root));
    return app;
}

/* A slot for parent's child, as fork and vfork make one: its identity and place in the tree. Under the lock. */
static espix_proc_slot_t *child_slot_locked(espix_proc_slot_t *parent, espix_proc_app_t *app, espix_sigact_t *acts)
{
    espix_proc_slot_t *const slot = espix_proc_alloc_slot();
    if (slot == NULL) {
        return NULL;
    }
    slot->app          = app;
    slot->info.kind    = ESPIX_PROC_APP;
    slot->info.pid     = espix_proc_next_pid();
    slot->info.ppid    = parent->info.pid;
    slot->info.pgid    = parent->info.pgid;
    slot->info.sid     = parent->info.sid;
    slot->info.session = parent->info.session;
    slot->info.uid     = parent->info.uid;
    slot->info.gid     = parent->info.gid;
    slot->info.ngroups = parent->info.ngroups;
    memcpy(slot->info.groups, parent->info.groups, sizeof(slot->info.groups));
    strlcpy(slot->info.name, parent->info.name, sizeof(slot->info.name));
    slot->info.state      = ESPIX_PROC_READY;
    slot->info.started_us = esp_timer_get_time();
    slot->foreground = parent->foreground;
    slot->umask      = parent->umask;
    slot->wake_fd    = -1;
    slot->detached   = parent->detached;
    slot->trace      = espix_trace_child(parent);
    if (acts != NULL) {
        memcpy(acts, parent->sig_actions, NSIG * sizeof(*acts));
        slot->sig_actions = acts;
    }
    return slot;
}

/* Room for a child's copy of parent's signal actions, if it has any; false when there is none. */
static bool child_acts(const espix_proc_slot_t *parent, espix_sigact_t **acts)
{
    *acts = (parent->sig_actions != NULL)
                ? heap_caps_malloc(NSIG * sizeof(**acts), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    return parent->sig_actions == NULL || *acts != NULL;
}

static void child_app_free(espix_proc_app_t *app)
{
    free(app->argv_block);
    free(app->env_block);
    free(app);
}

int espix_proc_fork(espix_proc_slot_t *parent, void *um_fork, espix_pid_t *out_pid)
{
#if CONFIG_ESPIX_UMODE
    if (espix_shutdown_closed()) {
        return -EAGAIN;
    }
    espix_proc_app_t *const app = child_app(parent->app);
    espix_sigact_t *acts;
    if (app == NULL) {
        return -ENOMEM;
    }
    if (!child_acts(parent, &acts)) {
        child_app_free(app);
        return -ENOMEM;
    }
    app->fork = um_fork;

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    espix_proc_slot_t *const slot = child_slot_locked(parent, app, acts);
    if (slot == NULL) {
        xSemaphoreGive(g_espix_proc_lock);
        app->fork = NULL;
        child_app_free(app);
        free(acts);
        return -EAGAIN;
    }
    slot->loading = true;
    if (parent->std_tty_ref) {
        slot->std_tty     = espix_tty_get(parent->std_tty);
        slot->std_tty_ref = true;
    }

    const task_shape_t shape = { .stack = CONFIG_ESPIX_UM_KSTACK, .core = tskNO_AFFINITY };
    if (app_task_start(slot, &shape) != pdPASS) {
        if (slot->std_tty_ref) {
            espix_tty_put(slot->std_tty);
        }
        app->fork = NULL;           /* the caller still owns it */
        spawn_abandon(slot);
        xSemaphoreGive(g_espix_proc_lock);
        free(acts);
        return -EAGAIN;
    }
    slot->info.state = ESPIX_PROC_RUNNING;
    *out_pid = slot->info.pid;
    xSemaphoreGive(g_espix_proc_lock);
    return 0;
#else
    (void)parent;
    (void)um_fork;
    (void)out_pid;
    return -ENOSYS;
#endif
}

int espix_proc_vfork_child(espix_proc_slot_t *parent, void *posix, void *jb, espix_proc_slot_t **out)
{
    if (espix_shutdown_closed()) {
        return -EAGAIN;
    }
    espix_proc_app_t *const app = child_app(parent->app);
    espix_sigact_t *acts;
    if (app == NULL) {
        return -ENOMEM;
    }
    if (!child_acts(parent, &acts)) {
        child_app_free(app);
        return -ENOMEM;
    }
    app->posix      = posix;
    app->vfork_jb   = jb;
    app->vfork_from = parent;

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    espix_proc_slot_t *const slot = child_slot_locked(parent, app, acts);
    if (slot == NULL) {
        xSemaphoreGive(g_espix_proc_lock);
        child_app_free(app);
        free(acts);
        return -EAGAIN;
    }
    /* On the parent's task, with its streams and terminal borrowed until an exec gives it its own. */
    slot->info.task   = xTaskGetCurrentTaskHandle();
    slot->info.state  = ESPIX_PROC_RUNNING;
    slot->sig_blocked = parent->sig_blocked;
    slot->std_tty     = parent->std_tty;
    for (int fd = 0; fd < 3; fd++) {
        slot->own_std[fd] = parent->own_std[fd];
        slot->std[fd]     = parent->std[fd];
    }
    parent->vfork_lent++;
    *out = slot;
    xSemaphoreGive(g_espix_proc_lock);
    return 0;
}

int espix_proc_vfork_start(espix_proc_slot_t *slot)
{
    const task_shape_t shape = app_task_shape(slot->app->path, slot->app->cmd);

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    if (app_task_start(slot, &shape) != pdPASS) {
        xSemaphoreGive(g_espix_proc_lock);
        return -EAGAIN;
    }
    /* proc_task() waits for this lock, then makes the streams its own. */
    slot->loading         = true;
    const espix_proc_slot_t *const parent = slot->app->vfork_from;
    slot->app->vfork_jb   = NULL;
    slot->app->vfork_from = NULL;
    slot->std_tty         = NULL;
    if (slot->detached && parent->std_tty != NULL) {
        slot->std_tty     = espix_tty_get(parent->std_tty);
        slot->std_tty_ref = true;
    }
    for (int fd = 0; fd < 3; fd++) {
        slot->own_std[fd] = NULL;
    }
    xSemaphoreGive(g_espix_proc_lock);
    return 0;
}

int espix_proc_exec_commit(espix_proc_slot_t *slot, espix_prog_t *g, char *const envp[])
{
    const int envc  = vec_count(envp);
    char **const ev = (envc > 0) ? espix_proc_pack_vec(envc, envp) : NULL;
    if (envc > 0 && ev == NULL) {
        return -ENOMEM;
    }

    /* The new program's set-id bits, as at spawn; not for a user who watches its calls, as on Linux. */
    uint16_t uid = slot->info.uid, gid = slot->info.gid;
    if (slot->trace == NULL || uid == 0) {
        (void)set_ids(g->abs, &uid, &gid);
    }

    espix_proc_app_t *const app = slot->app;

    xSemaphoreTake(g_espix_proc_lock, portMAX_DELAY);
    char **const old_av = app->argv_block, **const old_ev = app->env_block;
    app->argv_block = app->argv = g->argv;
    app->argc       = g->argc;
    g->argv         = NULL;
    app->env_block  = app->envp = ev;
    strlcpy(app->path, g->abs, sizeof(app->path));
    app->cmd        = g->cmd;
    strlcpy(slot->info.name, g->name, sizeof(slot->info.name));
    if (gid != slot->info.gid && slot->info.ngroups < ESPIX_NGROUPS_MAX) {
        slot->info.groups[slot->info.ngroups++] = gid;
    }
    slot->info.uid = uid;
    slot->info.gid = gid;
    xSemaphoreGive(g_espix_proc_lock);

    free(old_av);
    free(old_ev);
    for (int i = 0; i < app->env_added_count; i++) {
        free(app->env_added[i]);
        app->env_added[i] = NULL;
    }
    app->env_added_count = 0;
    return 0;
}
