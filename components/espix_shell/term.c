/*
 * A terminal session: tty, editor, shell. The emulator and the pixels are the
 * caller's -- libvterm in both of espix's terminals (espix_vt.h) -- and the
 * session's output reaches it raw, after the tty's output processing.
 *
 * Its input is a tty (components/espix_tty): the viewer's keys go into it, and
 * the editor, the shell and apps read it, as they do over SSH and on the serial
 * console. One query is answered here rather than by the emulator: the editor's
 * ESC[5n, which it asks at creation and blocks on, before any emulator could
 * answer.
 */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "esp_linenoise.h"

#include "espix_kernel.h"
#include "espix_shell.h"
#include "espix_task.h"
#include "espix_term.h"
#include "espix_tty.h"

/* The terminal's input: keys the viewer sent, waiting for the editor or an app. */
#define TERM_TTY_INPUT 512

#define TAG "term"

/*
 * The editor's callbacks are handed an int fd and nothing else, so the fd is
 * used as a *key* rather than a descriptor -- both read and write callbacks are
 * supplied, so nothing ever opens, closes or fcntl()s it. It used to be minus
 * one, which worked while there was exactly one terminal on the board; there are
 * two now, and the number is how the editor says which one it means.
 */
#define TERM_EDIT_SLOTS 4

static espix_term_t *s_edit_slot[TERM_EDIT_SLOTS];

static int term_slot_take(espix_term_t *t)
{
    for (int i = 1; i < TERM_EDIT_SLOTS; i++) {
        if (s_edit_slot[i] == NULL) {
            s_edit_slot[i] = t;
            return i;
        }
    }
    return -1;
}

static espix_term_t *term_slot_get(int fd)
{
    return (fd > 0 && fd < TERM_EDIT_SLOTS) ? s_edit_slot[fd] : NULL;
}

struct espix_term {
    espix_term_view_t view;

    int    cols, rows;
    espix_tty_t      *tty;      /* the keys, and the line discipline between them and readers */
    SemaphoreHandle_t lock;     /* recursive: the editor's writes */
    volatile bool quit;
    bool          once;         /* `exit` ends the terminal, not just the session */

    /* Our answer to the editor's last query, read ahead of the keys typed before it. */
    bool    editor_out;
    char    reply[24];
    uint8_t reply_len, reply_pos;

    int  edit_fd;               /* the editor's key for this terminal */

    esp_linenoise_handle_t editor;
    espix_history_t       *history;
    espix_session_t        session;

    /* A line waiting for the first prompt; see espix_term_feed(). */
    char                  *startup;     /* a line to run before any is read, or NULL */
};

/* Wake the shell's foreground wait, which sleeps on its task's notification. */
static void term_wake(espix_term_t *t)
{
    TaskHandle_t const shell = (TaskHandle_t)t->session.shell_task;

    if (shell != NULL) {
        (void)xTaskNotifyGiveIndexed(shell, ESPIX_NOTIFY_SIG_IDX);
    }
}

/* ------------------------------------------------------------------ */
/* Input and output                                                    */
/* ------------------------------------------------------------------ */

void espix_term_input(espix_term_t *t, const char *data, size_t len)
{
    if (t != NULL && len > 0) {
        (void)espix_tty_input(t->tty, data, len);
    }
}

/* The tty's output, and its echo from the viewer's task, to the caller's emulator. */
static void term_out(espix_term_t *t, const char *data, size_t len)
{
    /* The editor's probe, answered here: it blocks reading the answer, before the emulator can give one. */
    if (t->editor_out && len >= 4 && memcmp(data, "\x1b[5n", 4) == 0) {
        memcpy(t->reply, "\x1b[0n", 4);
        t->reply_len = 4;
        t->reply_pos = 0;
        return;
    }
    t->view.write(t->view.ctx, data, len);
}

void espix_term_feed(espix_term_t *t, const char *line)
{
    if (t == NULL || line == NULL) {
        return;
    }
    free(t->startup);
    t->startup = strdup(line);
}

bool espix_term_resize(espix_term_t *t, int cols, int rows)
{
    if (t == NULL || cols <= 0 || cols > ESPIX_TERM_MAX_COLS ||
        rows <= 0 || rows > ESPIX_TERM_MAX_ROWS) {
        return false;
    }
    t->cols = cols;
    t->rows = rows;
    espix_tty_set_winsize(t->tty, cols, rows);
    return true;
}

/* ------------------------------------------------------------------ */
/* The session                                                         */
/* ------------------------------------------------------------------ */

static espix_term_t *term_of(espix_session_t *s)
{
    return (espix_term_t *)s->transport;
}

/* The emulator's size, for espix_term_size(). */
static void term_term_size(espix_session_t *s, int *cols, int *rows)
{
    const espix_term_t *t = term_of(s);

    *cols = t->cols;
    *rows = t->rows;
}

static int term_write(espix_session_t *s, const char *data, size_t len)
{
    espix_term_t *t = term_of(s);

    /* As a pty's reader gets output: through the tty's processing. */
    (void)espix_tty_write(t->tty, data, len);
    return (int)len;
}

/*
 * A spawned process's stdio.
 *
 * Without this an app's printf goes nowhere: the session's write() is the
 * shell's output path, and a program that calls libc does not go through it.
 * espix_proc points the task's streams at whatever this returns, which is how
 * an app's output reaches the screen at all.
 *
 * funopen over the same paths the shell uses, exactly as the SSH transport
 * does, so there is one rendering path for both.
 */
static int term_stream_write(void *cookie, const char *buf, int len)
{
    return term_write((espix_session_t *)cookie, buf, (size_t)len);
}

static int term_stream_read(void *cookie, char *buf, int len)
{
    espix_term_t *t = term_of((espix_session_t *)cookie);
    if (len <= 0) {
        return 0;
    }
    /* The tty's, so a signal ends a blocked read and the viewer leaving reads as the end of input. */
    const ssize_t n = espix_tty_read(t->tty, buf, (size_t)len, false);
    if (n < 0) {
        errno = (int)-n;
        return -1;
    }
    return (int)n;
}

static FILE *term_open_stream(espix_session_t *s, espix_stream_t which)
{
    if (which == ESPIX_STREAM_IN) {
        FILE *f = funopen(s, term_stream_read, NULL, NULL, NULL);
        if (f != NULL) {
            setvbuf(f, NULL, _IOFBF, 512);
        }
        return f;
    }

    /* Buffered, not unbuffered: a repaint is expensive and a byte at a time
     * would be absurd. */
    FILE *f = funopen(s, NULL, term_stream_write, NULL, NULL);
    if (f != NULL) {
        setvbuf(f, NULL, _IOLBF, 128);
    }
    return f;
}

/*
 * The editor's two ends. esp_linenoise hands its callbacks an int fd and no
 * context pointer, so the fd is only a key -- the same arrangement the SSH
 * transport uses, and the reason neither ever calls esp_linenoise_probe(),
 * which would fcntl() a descriptor that is not a terminal.
 */
static ssize_t term_edit_read(int fd, void *buf, size_t count)
{
    espix_term_t *t = term_slot_get(fd);
    if (t == NULL || count == 0) {
        return 0;
    }
    if (t->reply_pos < t->reply_len) {
        const size_t n = (count < (size_t)(t->reply_len - t->reply_pos)) ? count
                                                                         : (size_t)(t->reply_len - t->reply_pos);
        memcpy(buf, t->reply + t->reply_pos, n);
        t->reply_pos = (uint8_t)(t->reply_pos + n);
        return (ssize_t)n;
    }
    /* Anything but a key (the viewer gone, the shell being stopped) ends the line, and with it the session. */
    const ssize_t n = espix_tty_read(t->tty, buf, count, false);
    return (n < 0) ? 0 : n;
}

static ssize_t term_edit_write(int fd, const void *buf, size_t count)
{
    espix_term_t *t = term_slot_get(fd);
    if (t == NULL) {
        return 0;
    }
    (void)xSemaphoreTakeRecursive(t->lock, portMAX_DELAY);
    t->editor_out = true;
    (void)espix_tty_write(t->tty, buf, count);
    t->editor_out = false;
    (void)xSemaphoreGiveRecursive(t->lock);
    return (ssize_t)count;
}

/*
 * Read one line off the key queue.
 *
 * The session's own read_line is what the shell blocks in, so this is where the
 * terminal's task spends its life -- and where the owner's input callback is
 * the only other party. Neither touches the other's state: the callback pushes
 * a char, this pulls one.
 */
static int term_read_line(espix_session_t *s, const char *prompt,
                          char *buf, size_t len)
{
    espix_term_t *t = term_of(s);

    if (t->quit || t->editor == NULL) {
        return -1;
    }

    /*
     * A line waiting from espix_term_feed(): run it instead of reading one, and
     * echo it by hand -- the editor is what normally echoes, and it is being
     * stepped over here, so the screen has to show the command that ran.
     */
    if (t->startup != NULL) {
        strlcpy(buf, t->startup, len);
        free(t->startup);
        t->startup = NULL;

        term_write(s, buf, strlen(buf));
        term_write(s, "\r\n", 2);

        espix_history_push(t->history, buf);
        espix_history_apply(t->history, t->editor);
        return (int)strlen(buf);
    }

    esp_linenoise_set_prompt(t->editor, prompt);

    /* get_line() returns ESP_OK for an empty line without writing the buffer,
     * so anything left from last time would be run as a command. */
    buf[0] = '\0';

    /* The editor's mode for the prompt, the terminal's own for what runs after. */
    struct termios cooked, edit;
    espix_tty_getattr(t->tty, &cooked);
    edit = cooked;
    espix_tty_make_editing(&edit);
    espix_tty_setattr(t->tty, TCSANOW, &edit);
    const esp_err_t err = esp_linenoise_get_line(t->editor, buf, len);
    const int saved = errno;
    espix_tty_setattr(t->tty, TCSANOW, &cooked);
    if (t->quit) {
        return -1;
    }

    if (err != ESP_OK) {
        errno = saved;
        /*
         * Two different keys land here, exactly as they do over SSH: the editor
         * sets EAGAIN for Ctrl-C, which abandons the line and should leave a
         * fresh prompt, and leaves errno alone for Ctrl-D on an empty line,
         * which is end of input. Treating both as the end would drop the
         * session on Ctrl-C, which no other shell does.
         */
        if (errno == EAGAIN) {
            return 0;
        }
        return -1;
    }

    if (buf[0] != '\0') {
        espix_history_push(t->history, buf);
        espix_history_apply(t->history, t->editor);
    }

    return (int)strlen(buf);
}

static ssize_t term_tty_out(void *ctx, const void *buf, size_t len)
{
    term_out((espix_term_t *)ctx, buf, len);
    return (ssize_t)len;
}

static bool term_gone(const espix_session_t *s)
{
    return ((const espix_term_t *)s->transport)->quit;
}

espix_session_t *espix_term_session(espix_term_t *t)
{
    espix_session_t *s = &t->session;

    *s = (espix_session_t){
        .cwd            = "/",
        .read_line      = term_read_line,
        .write          = term_write,
        .open_stream    = term_open_stream,
        .gone           = term_gone,
        .tty            = t->tty,
        .transport      = t,
        .term_size      = term_term_size,
        .fg_pgid         = ESPIX_PID_NONE,
        .login          = false,
        /* Commands read it to decide whether they may address the cursor. */
        .ansi           = true,
    };
    return s;
}

void espix_term_run(espix_term_t *t)
{
    espix_session_t *s = &t->session;

    /*
     * The account's home, or root if it is not there. A rootfs can be replaced
     * wholesale, and refusing to open a terminal because a directory went
     * missing would be a poor trade -- the same bargain apply_account() makes.
     */
    struct stat st;
    if (s->home[0] == '\0' || stat(s->home, &st) != 0 || !S_ISDIR(st.st_mode)) {
        strlcpy(s->cwd, "/", sizeof(s->cwd));
    } else {
        strlcpy(s->cwd, s->home, sizeof(s->cwd));
    }

    /*
     * `exit` ends the session, not the terminal -- unless the terminal is a window.
     *
     * A VT that dropped to a blank screen on logout would be a poor getty: what
     * follows an exit is a *fresh* session, which is what init respawning getty
     * gives you on Linux. A terminal window closes instead (espix_term_once()).
     */
    do {
        /* Cleared before reuse, or the next session_run() would return
         * immediately and spin. */
        s->want_exit = false;
        espix_env_set_login_defaults(s);

        /* The same greeting the serial console and an SSH login print, by
         * construction: both go through the same command. */
        espix_shell_exec(s, "motd");

        espix_shell_session_run(s);

        /* Per-session and heap-allocated; the shell hung the processes up as
         * it returned. */
        espix_env_free(s);
        strlcpy(s->cwd, s->home[0] != '\0' ? s->home : "/", sizeof(s->cwd));
    } while (!t->quit && !t->once);
}

void espix_term_once(espix_term_t *t)
{
    if (t != NULL) {
        t->once = true;
    }
}

void espix_term_stop(espix_term_t *t)
{
    if (t != NULL) {
        t->quit = true;
        espix_tty_carrier_lost(t->tty);  /* readers see the end, a job hears SIGHUP */
        term_wake(t);
    }
}

bool espix_term_stopping(const espix_term_t *t)
{
    return t != NULL && t->quit;
}

/* ------------------------------------------------------------------ */
/* Lifetime                                                            */
/* ------------------------------------------------------------------ */

espix_term_t *espix_term_new(const espix_term_view_t *view, int cols, int rows,
                             const char *user)
{
    if (view == NULL || view->write == NULL || cols <= 0 || cols > ESPIX_TERM_MAX_COLS ||
        rows <= 0 || rows > ESPIX_TERM_MAX_ROWS) {
        return NULL;
    }

    espix_term_t *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        return NULL;
    }
    t->view = *view;
    t->cols = cols;
    t->rows = rows;


    /* Before the editor, not after it: its probe writes through the lock and reads through the tty. */
    const espix_tty_ops_t tty_ops = {
        .write  = term_tty_out,
        .ctx    = t,
    };
    t->lock = xSemaphoreCreateRecursiveMutex();
    t->tty  = (t->lock != NULL) ? espix_tty_create(&tty_ops, TERM_TTY_INPUT, false) : NULL;
    if (t->tty == NULL) {
        if (t->lock != NULL) {
            vSemaphoreDelete(t->lock);
        }
        free(t);
        return NULL;
    }
    espix_tty_set_winsize(t->tty, cols, rows);

    /*
     * The same editor the UART and SSH consoles run, so history, arrows and
     * completion behave identically everywhere. The fd is a key, not a
     * descriptor -- both callbacks are supplied, so nothing reads or writes it.
     */
    t->history = espix_history_for(user != NULL ? user : "esp");

    const int slot = term_slot_take(t);
    if (slot < 0) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no editor slot for another terminal");
        espix_tty_hangup(t->tty);
        vSemaphoreDelete(t->lock);
        free(t);
        return NULL;
    }
    t->edit_fd = slot;

    esp_linenoise_config_t ed;
    esp_linenoise_get_instance_config_default(&ed);
    ed.in_fd               = slot;
    ed.out_fd              = slot;
    ed.max_cmd_line_length = ESPIX_LINE_MAX;
    ed.history_max_length  = 32;
    ed.allow_multi_line    = true;
    ed.allow_empty_line    = true;
    ed.completion_cb       = espix_shell_completion;
    ed.hints_cb            = espix_shell_hint;
    ed.read_bytes_cb       = term_edit_read;
    ed.write_bytes_cb      = term_edit_write;

    if (esp_linenoise_create_instance(&ed, &t->editor) != ESP_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot create the line editor");
        s_edit_slot[slot] = NULL;
        espix_tty_hangup(t->tty);
        vSemaphoreDelete(t->lock);
        free(t);
        return NULL;
    }
    espix_history_apply(t->history, t->editor);

    return t;
}

void espix_term_free(espix_term_t *t)
{
    if (t == NULL) {
        return;
    }
    if (t->edit_fd > 0 && t->edit_fd < TERM_EDIT_SLOTS) {
        s_edit_slot[t->edit_fd] = NULL;
        t->edit_fd = 0;
    }
    if (t->editor != NULL) {
        esp_linenoise_delete_instance(t->editor);
        t->editor = NULL;
    }
    if (t->tty != NULL) {
        espix_tty_hangup(t->tty);       /* an app still holding a stream keeps it until it lets go */
        t->tty = NULL;
    }
    if (t->lock != NULL) {
        vSemaphoreDelete(t->lock);
        t->lock = NULL;
    }
    free(t->startup);
    free(t);
}
