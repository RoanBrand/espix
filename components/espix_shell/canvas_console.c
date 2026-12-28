/*
 * The on-screen console: a terminal drawn into the display canvas.
 *
 * It is the third transport for the same shell, after the UART console and the
 * SSH channel, and it exists so that a viewer always has something useful to
 * look at -- a board with no desktop program still gives you a prompt, which is
 * the point.
 *
 * On demand. It is started when a viewer attaches and nothing else owns the
 * screen, and stopped when the viewer goes, so a headless board allocates none
 * of it. That is also why it lives in espix_shell rather than in the display
 * service: it is a shell transport that happens to draw to a canvas, and a
 * display should not need a shell to exist.
 *
 * The terminal is libvterm, as the desktop's window is (espix_vt), drawn here in
 * Terminus 8x16 with no LVGL: box drawing as shapes, so lines meet, 256 and
 * 24-bit colour, the alternate screen, and a full-screen scroll sent to a viewer
 * as a copy. espix_term still runs the session -- the tty, the editor, the shell.
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "espix_display.h"
#include "espix_kernel.h"
#include "espix_task.h"
#include "espix_shell.h"
#include "espix_shell_priv.h"
#include "espix_term.h"
#include "espix_vt.h"

#define TAG "vnc0"

#define CON_MARGIN 4
#define CELL_W     8
#define CELL_H     16

/* One console: a new one is made per start, and only its own task frees it. */
typedef struct {
    espix_term_t *term;
    espix_vt_t    v;
    int           cols, rows;
    VTermPos      cursor;
    bool          cursor_on;
    VTermPos      drawn;        /* where the cursor block is on the canvas, or row -1 */
    int           busy;         /* inside libvterm: its replies wait */
    char          out[256];
    size_t        out_len;
    /* The row being drawn: too much for the stack of whoever writes to the console. */
    const uint8_t *glyphs[ESPIX_TERM_MAX_COLS];
    espix_px_t     fg[ESPIX_TERM_MAX_COLS], bg[ESPIX_TERM_MAX_COLS];
} con_t;

typedef struct {
    con_t   *cur;               /* the console being shown, or NULL */
    bool     up;
    /* Set while the console is shutting down, so that a release -- which asks
     * the display for its fallback -- does not start this console again. */
    bool     leaving;
} canvas_console_t;

static canvas_console_t  s_con;
static espix_task_exit_t s_exit;   /* the console task's exit, announced */
static SemaphoreHandle_t s_lock;   /* recursive: every console's libvterm, and s_con.cur */

/* Bumped for each console, so a task that outlives its own can tell. */
static uint32_t s_gen;

static void con_input(void *ctx, const espix_input_event_t *ev);
static void con_repaint(void *ctx);
static void con_resized(void *ctx);

static const espix_screen_t s_console_screen = {
    .name     = "vnc-console",
    .input    = con_input,
    .repaint  = con_repaint,
    .resized  = con_resized,
    .lossless = true,
    .ctx      = NULL,
};

/*
 * Whether this console is the one being rendered.
 *
 * The owner slot means "whose model is on the screen", so being taken over does
 * not stop the console: it keeps its screen, its history and its session, and
 * stops being drawn. Every drawing entry point therefore checks this --
 * without it, output from a console that is no longer on the screen is painted
 * over whatever replaced it.
 */
static bool con_on_screen(con_t *c)
{
    return c == s_con.cur && espix_display_owns(&s_console_screen);
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    espix_canvas_t *cv;
    uint16_t        bg;
} shape_ctx_t;

static uint16_t blend565(uint16_t a, uint16_t b, uint8_t opa)
{
    const int r = (((a >> 11) & 0x1F) * opa + ((b >> 11) & 0x1F) * (255 - opa)) / 255;
    const int g = (((a >> 5) & 0x3F) * opa + ((b >> 5) & 0x3F) * (255 - opa)) / 255;
    const int l = ((a & 0x1F) * opa + (b & 0x1F) * (255 - opa)) / 255;

    return (uint16_t)((r << 11) | (g << 5) | l);
}

static void shape_fill(void *ctx, int x1, int y1, int x2, int y2, uint16_t c, uint8_t opa)
{
    const shape_ctx_t *s = ctx;

    espix_canvas_fill(s->cv, (espix_rect_t){ x1, y1, x2 - x1 + 1, y2 - y1 + 1 },
                      opa == 255 ? c : blend565(c, s->bg, opa));
}

/* Cells c0..c1-1 of a row from libvterm's screen, under the canvas lock. */
static void draw_cells(con_t *c, espix_canvas_t *cv, int row, int c0, int c1)
{
    const uint8_t **const glyphs = c->glyphs;
    espix_px_t *const     fg = c->fg, *const bg = c->bg;
    const int             y = CON_MARGIN + row * CELL_H;

    if (c1 > c->cols) {
        c1 = c->cols;
    }
    for (int col = c0; col < c1; col++) {
        espix_vt_cell_t cell;
        const int       i = col - c0;

        espix_vt_cell(&c->v, row, col, &cell);
        const bool cursor = c->cursor_on && row == c->cursor.row && col == c->cursor.col;
        fg[i]     = cursor ? cell.bg : cell.fg;
        bg[i]     = cursor ? cell.fg : cell.bg;
        glyphs[i] = NULL;
        if (cell.ch == (uint32_t)-1 || espix_vt_shape(cell.ch)) {
            continue;                   /* a wide glyph's second half, or a shape drawn next */
        }
        glyphs[i] = espix_font16(cell.ch, (cell.attr & ESPIX_VT_BOLD) != 0);
        if (glyphs[i] == NULL && cell.ch != ' ') {
            glyphs[i] = espix_font16('?', false);
        }
    }
    espix_canvas_cells16(cv, CON_MARGIN + c0 * CELL_W, y, c1 - c0, glyphs, fg, bg);

    /* Shapes and underlines over the cells just drawn. */
    for (int col = c0; col < c1; col++) {
        espix_vt_cell_t cell;
        const int       x = CON_MARGIN + col * CELL_W;
        const int       i = col - c0;

        espix_vt_cell(&c->v, row, col, &cell);
        if (espix_vt_shape(cell.ch)) {
            shape_ctx_t s = { cv, bg[i] };
            espix_vt_draw_shape(cell.ch, x, y, CELL_W, CELL_H, fg[i], shape_fill, &s);
        }
        if (cell.attr & ESPIX_VT_UNDERLINE) {
            espix_canvas_fill(cv, (espix_rect_t){ x, y + CELL_H - 2, CELL_W, 1 }, fg[i]);
        }
    }
    if (c->cursor_on && row == c->cursor.row && c->cursor.col >= c0 && c->cursor.col < c1) {
        c->drawn = c->cursor;
    }
}

static void draw_rect(con_t *c, VTermRect r)
{
    espix_canvas_t *cv = espix_display_canvas();

    if (cv == NULL || !con_on_screen(c)) {
        return;
    }
    espix_canvas_lock(cv);
    for (int row = r.start_row; row < r.end_row && row < c->rows; row++) {
        draw_cells(c, cv, row, r.start_col, r.end_col);
    }
    espix_canvas_unlock(cv);
}

/* The cursor follows the screen, never leads it: drawn once a write has been drawn. */
static void draw_cursor(con_t *c)
{
    const VTermPos was = c->drawn;

    if (was.row >= 0 && (was.row != c->cursor.row || was.col != c->cursor.col || !c->cursor_on)) {
        c->drawn.row = -1;
        draw_rect(c, (VTermRect){ was.row, was.row + 1, was.col, was.col + 1 });
    }
    if (c->cursor_on && c->cursor.row >= 0 && c->cursor.row < c->rows) {
        draw_rect(c, (VTermRect){ c->cursor.row, c->cursor.row + 1, c->cursor.col, c->cursor.col + 1 });
    }
}

/* Everything, with the margin around the grid. */
static void draw_all(con_t *c)
{
    espix_canvas_t *cv = espix_display_canvas();

    if (cv == NULL || !con_on_screen(c)) {
        return;
    }
    const int w = espix_canvas_width(cv), h = espix_canvas_height(cv);

    espix_canvas_lock(cv);
    espix_canvas_fill(cv, (espix_rect_t){ 0, 0, w, h }, c->v.bg);
    espix_canvas_unlock(cv);
    c->drawn.row = -1;
    draw_rect(c, (VTermRect){ 0, c->rows, 0, c->cols });
}

/* ------------------------------------------------------------------ */
/* libvterm's screen                                                   */
/* ------------------------------------------------------------------ */

static int on_damage(VTermRect r, void *user)
{
    draw_rect(user, r);
    return 1;
}

/* Whole rows move in the canvas (a CopyRect for a viewer); the drawn cursor moves with them. */
static int on_moverect(VTermRect dest, VTermRect src, void *user)
{
    con_t          *c  = user;
    espix_canvas_t *cv = espix_display_canvas();

    if (cv == NULL || !con_on_screen(c) || src.start_col != 0 || src.end_col < c->cols
        || dest.start_col != 0 || dest.end_col < c->cols
        || dest.end_row - dest.start_row != src.end_row - src.start_row) {
        return 0;
    }
    const espix_rect_t to = { CON_MARGIN, CON_MARGIN + dest.start_row * CELL_H, c->cols * CELL_W,
                              (dest.end_row - dest.start_row) * CELL_H };
    const int          sy = CON_MARGIN + src.start_row * CELL_H;

    if (to.y + to.h > espix_canvas_height(cv) || sy + to.h > espix_canvas_height(cv)
        || to.x + to.w > espix_canvas_width(cv)) {
        return 0;
    }
    espix_canvas_lock(cv);
    espix_canvas_move(cv, to, to.x, sy);
    espix_canvas_unlock(cv);

    if (c->drawn.row >= 0) {
        const int moved = c->drawn.row + dest.start_row - src.start_row;
        c->drawn.row    = (moved >= dest.start_row && moved < dest.end_row) ? moved : -1;
    }
    return 1;
}

static int on_movecursor(VTermPos pos, VTermPos old, int visible, void *user)
{
    con_t *c = user;

    (void)old;
    c->cursor    = pos;
    c->cursor_on = visible;
    return 1;
}

static int on_settermprop(VTermProp prop, VTermValue *v, void *user)
{
    con_t *c = user;

    if (prop == VTERM_PROP_CURSORVISIBLE) {
        c->cursor_on = v->boolean;
    }
    return 1;
}

static const VTermScreenCallbacks s_screen_cbs = {
    .damage      = on_damage,
    .moverect    = on_moverect,
    .movecursor  = on_movecursor,
    .settermprop = on_settermprop,
};

/* ------------------------------------------------------------------ */
/* Output and input                                                    */
/* ------------------------------------------------------------------ */

/* libvterm's answers and encoded keys, typed into the tty once libvterm has returned. */
static void flush_out(con_t *c)
{
    while (c->busy == 0 && c->out_len > 0) {
        char         buf[sizeof(c->out)];
        const size_t n = c->out_len;

        memcpy(buf, c->out, n);
        c->out_len = 0;
        espix_term_input(c->term, buf, n);
    }
}

static void on_output(const char *s, size_t len, void *user)
{
    con_t *c = user;

    if (c->out_len + len <= sizeof(c->out)) {
        memcpy(c->out + c->out_len, s, len);
        c->out_len += len;
    }
}

/* The session's output, raw, from whichever task wrote it: the shell's, an app's, or the viewer's echo. */
static void con_write(void *ctx, const char *data, size_t len)
{
    con_t *c = ctx;

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (c->v.vt != NULL && len > 0) {
        c->busy++;
        vterm_input_write(c->v.vt, data, len);
        vterm_screen_flush_damage(c->v.vs);
        draw_cursor(c);
        c->busy--;
        flush_out(c);
    }
    xSemaphoreGiveRecursive(s_lock);
}

static void con_input(void *ctx, const espix_input_event_t *ev)
{
    (void)ctx;

    if (ev->kind != ESPIX_INPUT_KEY) {
        return;                         /* a text console has no pointer */
    }
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    con_t *c = s_con.cur;
    if (c != NULL && c->v.vt != NULL && !espix_vt_modifier(&c->v, ev->keysym, ev->down) && ev->down) {
        c->busy++;
        espix_vt_key(&c->v, ev->keysym);
        c->busy--;
        flush_out(c);
    }
    xSemaphoreGiveRecursive(s_lock);
}

/* Redraw from libvterm's screen: ownership is a repaint, not a handover of state. */
static void con_repaint(void *ctx)
{
    (void)ctx;
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (s_con.cur != NULL) {
        draw_all(s_con.cur);
    }
    xSemaphoreGiveRecursive(s_lock);
}

static void grid_for(espix_canvas_t *cv, int *cols, int *rows)
{
    const int w = (cv != NULL) ? espix_canvas_width(cv) : ESPIX_DISPLAY_W;
    const int h = (cv != NULL) ? espix_canvas_height(cv) : ESPIX_DISPLAY_H;

    *cols = (w - 2 * CON_MARGIN) / CELL_W;
    *rows = (h - 2 * CON_MARGIN) / CELL_H;
    *cols = (*cols < 1) ? 1 : (*cols > ESPIX_TERM_MAX_COLS) ? ESPIX_TERM_MAX_COLS : *cols;
    *rows = (*rows < 1) ? 1 : (*rows > ESPIX_TERM_MAX_ROWS) ? ESPIX_TERM_MAX_ROWS : *rows;
}

/* The canvas changed size: the grid follows it, and the shell hears SIGWINCH. */
static void con_resized(void *ctx)
{
    (void)ctx;
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    con_t *c = s_con.cur;
    if (c != NULL && c->v.vt != NULL) {
        int cols, rows;
        grid_for(espix_display_canvas(), &cols, &rows);
        if (cols != c->cols || rows != c->rows) {
            c->cols = cols;
            c->rows = rows;
            c->busy++;
            vterm_set_size(c->v.vt, rows, cols);
            vterm_screen_flush_damage(c->v.vs);
            c->busy--;
            espix_term_resize(c->term, cols, rows);
        }
        draw_all(c);
    }
    xSemaphoreGiveRecursive(s_lock);
}

/* ------------------------------------------------------------------ */
/* The session                                                         */
/* ------------------------------------------------------------------ */

static void con_free(con_t *c)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (s_con.cur == c) {
        s_con.cur = NULL;
    }
    espix_vt_free(&c->v);
    xSemaphoreGiveRecursive(s_lock);
    heap_caps_free(c);
}

static void con_task(void *arg)
{
    /* Which console this task belongs to. A task that would not stop keeps
     * running while a newer console exists, and its teardown must then free
     * nothing of the new one's -- which is why each console is its own. */
    con_t         *c   = arg;
    const uint32_t gen = s_gen;
    espix_session_t *s = espix_term_session(c->term);

    s->name = "vnc0";
    /*
     * The esp account, not root -- the deliberate difference from the serial
     * console. That one is root because whoever is holding the board has
     * already won; a viewer over the network has not, so this console starts
     * unprivileged and escalates with sudo when it means to.
     *
     * 1000 and "esp" are written out rather than named because espix_auth owns
     * the names and this component cannot reach it: espix_auth is above
     * espix_fs, which is above this one. Same reason, and the same shape, as
     * the uid in tty_console.c.
     */
    s->uid   = 1000;            /* esp */
    s->gid   = 1000;
    strlcpy(s->user, "esp", sizeof(s->user));
    strlcpy(s->home, "/home/esp", sizeof(s->home));

    espix_term_run(c->term);

    const bool mine = (s_con.cur == c);
    if (mine) {
        s_con.leaving = true;
    }

    /*
     * The terminal owns its tty, its editor and its session, and this task is
     * the only thing that knows it has stopped touching them -- which is why the
     * freeing is here. Doing it from stop() left a window in which a task still
     * inside read_line touched a queue that no longer existed.
     */
    espix_term_free(c->term);
    c->term = NULL;
    con_free(c);

    if (!mine || gen != s_gen) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "stale console task exiting");
        return;
    }
    s_con.up = false;
    espix_task_exited(&s_exit);
    espix_display_release(&s_console_screen);
}

esp_err_t espix_console_canvas_start(void)
{
    /*
     * Idempotent, and it re-claims when it is already running: a desktop that
     * took the screen and then gave it back must find the console where it
     * left it, not a dead screen.
     */
    if (s_con.leaving) {
        return ESP_ERR_INVALID_STATE;   /* on its way out; do not restart it */
    }
    if (s_con.up) {
        return espix_display_claim(&s_console_screen);
    }
    if (s_lock == NULL && (s_lock = xSemaphoreCreateRecursiveMutex()) == NULL) {
        return ESP_ERR_NO_MEM;
    }

    con_t *c = heap_caps_calloc(1, sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c == NULL) {
        return ESP_ERR_NO_MEM;
    }
    grid_for(espix_display_canvas(), &c->cols, &c->rows);
    c->drawn.row = -1;
    c->cursor_on = true;
    if (!espix_vt_init(&c->v, c->rows, c->cols, true, &s_screen_cbs, c, on_output)) {
        heap_caps_free(c);
        return ESP_ERR_NO_MEM;
    }

    const espix_term_view_t view = { .ctx = c, .write = con_write };
    c->term = espix_term_new(&view, c->cols, c->rows, "esp");
    if (c->term == NULL) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot create the terminal");
        espix_vt_free(&c->v);
        heap_caps_free(c);
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    s_con = (canvas_console_t){ .cur = c, .up = true };
    xSemaphoreGiveRecursive(s_lock);

    /* Claimed before the task runs, so the first frame is the console's and
     * nothing can slip in between. */
    if (espix_display_claim(&s_console_screen) != ESP_OK || !espix_task_exit_init(&s_exit)) {
        s_con.up = false;
        espix_display_release(&s_console_screen);
        espix_term_free(c->term);
        con_free(c);
        return ESP_ERR_INVALID_STATE;
    }
    ++s_gen;

    /*
     * This task runs commands *inline*, as the SSH connection task does, and draws what they
     * write: 7.6 KB at its deepest. A command that needs more declares its own stack in the
     * command table, where it costs one command, not every console.
     */
    (void)espix_kthread_start(&(const espix_kthread_t){
        .name = "espix:vnc0", .fn = con_task, .arg = c, .stack = 10240,
        .priority = 4, .core = tskNO_AFFINITY }, &s_exit.task);
    if (s_exit.task == NULL) {
        s_con.up = false;
        espix_display_release(&s_console_screen);
        espix_term_free(c->term);
        con_free(c);
        return ESP_ERR_NO_MEM;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "console up (%dx%d)", c->cols, c->rows);
    return ESP_OK;
}

void espix_console_canvas_stop(void)
{
    if (!s_con.up) {
        return;
    }

    /*
     * Asked, not forced -- and nothing is freed here. The task releases the
     * screen and frees the console as its last act, because only it knows when
     * it has stopped using them.
     */
    s_con.leaving = true;
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
    if (s_con.cur != NULL) {
        espix_term_stop(s_con.cur->term);
    }
    xSemaphoreGiveRecursive(s_lock);

    (void)espix_task_exit_wait(&s_exit, 3000);

    if (s_exit.task != NULL) {
        /*
         * Better a leaked console than a freed one under a live task, so the
         * task keeps its own -- but the screen is released here regardless. A
         * console that is gone must not hold it: that is what left the next
         * connection staring at a frozen image with no console of its own.
         */
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "console task did not stop; releasing the screen anyway");
        xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
        s_con.cur = NULL;
        xSemaphoreGiveRecursive(s_lock);
        espix_display_release(&s_console_screen);
    }

    s_con.up      = false;
    s_con.leaving = false;
    espix_klog(ESPIX_KLOG_INFO, TAG, "console down");
}
