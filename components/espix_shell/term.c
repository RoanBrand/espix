/*
 * A terminal: grid, parser, editor, session. Where the pixels go is the caller's
 * problem, and that is the whole point of the file.
 *
 * Moved here from canvas_console.c, which now supplies a view and owns the
 * screen. The code below is that code with the canvas taken out of it: the same
 * CSI handling, the same UTF-8 decoding one cell per code point, the same
 * answers to the Device Status and Device Attributes queries -- which are not
 * optional, because esp_linenoise probes for a terminal and turns line editing
 * off if nobody answers.
 *
 * Its input is a tty (components/espix_tty): the viewer's keys go into it, and
 * the editor, the shell and apps read it, as they do over SSH and on the serial
 * console. Output can then come from the viewer's task too -- the echo -- so a
 * write takes the terminal's lock.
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

#include "espix_display.h"
#include "espix_kernel.h"
#include "espix_shell.h"
#include "espix_display.h"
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
    char  *grid;                /* rows * cols, PSRAM */
    int    row, col;
    espix_tty_t      *tty;      /* the keys, and the line discipline between them and readers */
    SemaphoreHandle_t lock;     /* recursive: a write, which the viewer's echo can race */
    volatile bool quit;
    bool          once;         /* `exit` ends the terminal, not just the session */

    /* Our answer to the editor's last query, read ahead of the keys typed before it; an app's goes into the tty. */
    bool    editor_out;
    char    reply[24];
    uint8_t reply_len, reply_pos;
    char    app_reply[24];
    uint8_t app_reply_len;
    int    esc;                 /* 0 outside an escape, 1 after ESC, 2 inside CSI */
    bool   priv;                /* this CSI began with '?', a DEC private mode */
    bool   app_cursor;          /* DECCKM: the arrows as ESC O, as an app in keypad mode asks */

    uint16_t params[8];
    int      nparam;
    int      param;

    uint32_t utf;               /* partial UTF-8 code point */
    int      utf_need;

    bool ctrl;                  /* RFB KeyEvent has no modifier field */
    int  edit_fd;               /* the editor's key for this terminal */

    esp_linenoise_handle_t editor;
    espix_history_t       *history;
    espix_session_t        session;

    /* A line waiting for the first prompt; see espix_term_feed(). */
    char                   startup[ESPIX_LINE_MAX];

    /*
     * Output is drawn per row at the end of a write, not per character.
     *
     * A character at a time is what this did, and in a desktop window each one
     * cost a compositing pass -- fill the cell, blit every window over it, move
     * the cursor -- because the view's cell callback damages an 8x8 rectangle.
     * One line of output was 76 of those, and showing one ps took six seconds.
     * The grid is still updated immediately; only the drawing waits.
     */
    bool    defer;
    bool    repaint_all;
    uint8_t dirty[(ESPIX_TERM_MAX_ROWS + 7) / 8];

    /*
     * One byte a cell, the same shape as the grid: the foreground colour in the
     * low nibble, the background in the high, both 0-15. A parallel array
     * rather than a wider cell, so the grid stays a byte a cell and a renderer
     * walks two buffers it can rely on being the same length.
     */
    uint8_t *attr;

    /* What SGR has asked for, and the attribute built from it when it changes. */
    uint8_t sgr_fg, sgr_bg;
    bool    sgr_bold, sgr_rev;
    uint8_t cur_attr;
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
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

/* Mark a row for the flush that ends a write; see term_flush(). */
static void term_mark_dirty(espix_term_t *t, int row)
{
    if (row >= 0 && row < t->rows) {
        t->dirty[row >> 3] |= (uint8_t)(1u << (row & 7));
    }
}

static void term_mark_all(espix_term_t *t)
{
    memset(t->dirty, 0xFF, sizeof(t->dirty));
    t->repaint_all = true;
}

static void term_cell(espix_term_t *t, int row, int col, char ch)
{
    if (t->defer) {
        term_mark_dirty(t, row);
        return;
    }
    if (t->view.cell != NULL) {
        t->view.cell(t->view.ctx, row, col, ch,
                     t->attr[(size_t)row * (size_t)t->cols + col]);
    }
}

/*
 * The cursor moved: the cell it was on has to be drawn again, or the renderer's
 * block stays there. Both cells are redrawn -- the old one from the grid, which
 * is what takes the block off it, and the new one, which is what puts it on --
 * and the renderer decides which is which from espix_term_cursor().
 */
static void term_cursor_left(espix_term_t *t, int row, int col)
{
    if (row == t->row && col == t->col) {
        return;
    }
    if (row >= 0 && row < t->rows && col >= 0 && col < t->cols) {
        term_cell(t, row, col, t->grid[(size_t)row * (size_t)t->cols + col]);
    }
    if (t->row >= 0 && t->row < t->rows && t->col >= 0 && t->col < t->cols) {
        term_cell(t, t->row, t->col,
                  t->grid[(size_t)t->row * (size_t)t->cols + t->col]);
    }
}

static void term_repaint(espix_term_t *t);

static void term_scroll(espix_term_t *t)
{
    memmove(t->grid, t->grid + t->cols, (size_t)(t->rows - 1) * (size_t)t->cols);
    memset(t->grid + (size_t)(t->rows - 1) * (size_t)t->cols, ' ',
           (size_t)t->cols);
    memmove(t->attr, t->attr + t->cols, (size_t)(t->rows - 1) * (size_t)t->cols);
    memset(t->attr + (size_t)(t->rows - 1) * (size_t)t->cols, t->cur_attr,
           (size_t)t->cols);
    t->row = t->rows - 1;

    /*
     * The model moved, so the screen has to follow. Without this the screen
     * never scrolls: everything above the newest line stays frozen and only the
     * bottom row changes, which is exactly what it looked like.
     *
     * A full repaint per scrolled line is not cheap. It is correct, and the
     * accelerator path -- PPA on this chip -- is where it becomes cheap.
     */
    term_repaint(t);
}

static void term_newline(espix_term_t *t)
{
    if (++t->row >= t->rows) {
        term_scroll(t);
    }
}

static void term_putc(espix_term_t *t, char c);

/* One row, from the model. */
static void term_draw_row(espix_term_t *t, int row)
{
    if (row < 0 || row >= t->rows) {
        return;
    }
    if (t->defer) {
        term_mark_dirty(t, row);
        return;
    }
    if (t->view.row != NULL) {
        t->view.row(t->view.ctx, row, t->grid + (size_t)row * (size_t)t->cols,
                    t->attr + (size_t)row * (size_t)t->cols, t->cols);
    }
}

/* 0 = cursor to end, 1 = start to cursor, 2 = the whole line. */
static void term_erase_line(espix_term_t *t, int mode)
{
    int from = 0;
    int to   = t->cols;
    if (mode == 0) {
        from = t->col;
    } else if (mode == 1) {
        to = t->col + 1;
    }

    memset(t->grid + (size_t)t->row * (size_t)t->cols + from, ' ',
           (size_t)(to - from));
    memset(t->attr + (size_t)t->row * (size_t)t->cols + from, t->cur_attr,
           (size_t)(to - from));
    term_draw_row(t, t->row);
}

static void term_erase_screen(espix_term_t *t, int mode)
{
    if (mode == 2 || mode == 3) {
        memset(t->grid, ' ', (size_t)t->rows * (size_t)t->cols);
        memset(t->attr, t->cur_attr, (size_t)t->rows * (size_t)t->cols);
        term_repaint(t);
        return;
    }
    if (mode == 0) {
        term_erase_line(t, 0);
        for (int r = t->row + 1; r < t->rows; r++) {
            memset(t->grid + (size_t)r * (size_t)t->cols, ' ', (size_t)t->cols);
            memset(t->attr + (size_t)r * (size_t)t->cols, t->cur_attr,
                   (size_t)t->cols);
        }
        term_repaint(t);
    }
}

/*
 * One code point, one cell -- which is the whole reason this exists. The motd's
 * antenna is drawn with box-drawing characters, and each is three bytes in
 * UTF-8; drawing them byte by byte made every glyph three columns wide and
 * wrapped the line, shifting everything under it. The 8x8 font has no such
 * glyphs, so they are approximated in ASCII: the drawing still does not look
 * right, but the columns hold, which is what alignment means.
 */
static void term_glyph(espix_term_t *t, uint32_t cp)
{
    char ch;

    switch (cp) {
    case 0x2500: case 0x2501: case 0x2504: case 0x2505:
        ch = '-';
        break;
    case 0x2502: case 0x2503: case 0x2506: case 0x2507:
        ch = '|';
        break;
    case 0x250C: case 0x2510: case 0x2514: case 0x2518:
    case 0x251C: case 0x2524: case 0x252C: case 0x2534:
    case 0x253C:
    case 0x250F: case 0x2513: case 0x2517: case 0x251B:
    case 0x2523: case 0x252B: case 0x2533: case 0x253B:
    case 0x254B:
        ch = '+';
        break;
    default:
        ch = (cp < 0x80) ? (char)cp : ' ';
        break;
    }

    term_putc(t, ch);
}

/* ------------------------------------------------------------------ */
/* Colour                                                              */
/* ------------------------------------------------------------------ */

/* Light grey on black, which is what a terminal starts as. */
#define TERM_ATTR_DEFAULT 0x07u

static uint8_t term_attr_build(const espix_term_t *t)
{
    uint8_t fg = t->sgr_fg;
    uint8_t bg = t->sgr_bg;

    if (t->sgr_bold && fg < 8) {
        fg = (uint8_t)(fg + 8);
    }
    if (t->sgr_rev) {
        const uint8_t x = fg;
        fg = bg;
        bg = x;
    }
    return (uint8_t)(((bg & 0x0F) << 4) | (fg & 0x0F));
}

static void term_sgr_reset(espix_term_t *t)
{
    t->sgr_fg   = 7;
    t->sgr_bg   = 0;
    t->sgr_bold = false;
    t->sgr_rev  = false;
    t->cur_attr = TERM_ATTR_DEFAULT;
}

/* The sixteen this terminal can draw, from a palette entry described in RGB. */
static uint8_t term_nearest16(int r, int g, int b)
{
    uint8_t best  = 0;
    long    bestd = -1;

    for (uint8_t i = 0; i < 16; i++) {
        const espix_px_t p = espix_ansi_colour(i);
        const int pr = (int)(((p >> 11) & 0x1Fu) * 255u / 31u);
        const int pg = (int)(((p >> 5) & 0x3Fu) * 255u / 63u);
        const int pb = (int)((p & 0x1Fu) * 255u / 31u);
        const long d = (long)(r - pr) * (r - pr) + (long)(g - pg) * (g - pg)
                     + (long)(b - pb) * (b - pb);

        if (bestd < 0 || d < bestd) {
            bestd = d;
            best  = i;
        }
    }
    return best;
}

/*
 * A 256-colour index, reduced to the sixteen. A program that asks for 38;5;222
 * gets the nearest colour this can draw rather than nothing, which is what a
 * terminal without 256 colours is expected to do.
 */
static uint8_t term_256_to_16(int idx)
{
    static const int ramp[6] = { 0, 95, 135, 175, 215, 255 };

    if (idx < 0)   { idx = 0; }
    if (idx > 255) { idx = 255; }

    if (idx < 16) {
        return (uint8_t)idx;            /* the first sixteen are the palette */
    }
    if (idx < 232) {
        const int n = idx - 16;
        return term_nearest16(ramp[(n / 36) % 6], ramp[(n / 6) % 6],
                              ramp[n % 6]);
    }

    const int v = 8 + (idx - 232) * 10; /* 232-255 are greys */
    return term_nearest16(v, v, v);
}

static void term_sgr(espix_term_t *t, int n)
{
    if (n == 0) {
        term_sgr_reset(t);
        return;
    }

    for (int i = 0; i < n; i++) {
        const int p = t->params[i];

        switch (p) {
        case 0:  term_sgr_reset(t);  break;
        case 1:  t->sgr_bold = true;  break;
        case 7:  t->sgr_rev  = true;  break;
        case 22: t->sgr_bold = false; break;
        case 27: t->sgr_rev  = false; break;
        case 39: t->sgr_fg   = 7;     break;
        case 49: t->sgr_bg   = 0;     break;
        default:
            if (p >= 30 && p <= 37) {
                t->sgr_fg = (uint8_t)(p - 30);
            } else if (p >= 40 && p <= 47) {
                t->sgr_bg = (uint8_t)(p - 40);
            } else if (p >= 90 && p <= 97) {
                t->sgr_fg = (uint8_t)(p - 90 + 8);
            } else if (p >= 100 && p <= 107) {
                t->sgr_bg = (uint8_t)(p - 100 + 8);
            } else if ((p == 38 || p == 48) && i + 1 < n) {
                uint8_t c = 7;

                if (t->params[i + 1] == 5 && i + 2 < n) {
                    c = term_256_to_16(t->params[i + 2]);
                    i += 2;
                } else if (t->params[i + 1] == 2 && i + 4 < n) {
                    c = term_nearest16(t->params[i + 2], t->params[i + 3],
                                       t->params[i + 4]);
                    i += 4;
                } else {
                    break;
                }
                if (p == 38) {
                    t->sgr_fg = c;
                } else {
                    t->sgr_bg = c;
                }
            }
            break;
        }
    }
    t->cur_attr = term_attr_build(t);
}

/*
 * The bit that makes this a terminal rather than a printer: a program that
 * wants the cursor somewhere says so with an escape sequence, and this moves
 * it. Only the handful that line editors and full-screen programs actually use
 * are implemented; everything else is parsed and dropped, which is the
 * property that keeps this robust rather than exhaustive.
 */
/* An answer to a query: the editor's own, read ahead of typed keys; an app's, into the tty once this write ends. */
static void term_reply(espix_term_t *t, const char *s, size_t n)
{
    if (t->editor_out) {
        n = (n < sizeof(t->reply)) ? n : sizeof(t->reply);
        memcpy(t->reply, s, n);
        t->reply_len = (uint8_t)n;
        t->reply_pos = 0;
    } else if (t->app_reply_len + n <= sizeof(t->app_reply)) {
        memcpy(t->app_reply + t->app_reply_len, s, n);
        t->app_reply_len = (uint8_t)(t->app_reply_len + n);
    }
}

static void term_csi(espix_term_t *t, char final)
{
    if (t->nparam < 8) {
        t->params[t->nparam++] = (uint16_t)t->param;
    }

    const int a = t->nparam > 0 ? t->params[0] : 0;
    const int b = t->nparam > 1 ? t->params[1] : 0;

    /* Where it was, so the renderer can take the cursor off that cell. */
    const int orow = t->row;
    const int ocol = t->col;

    switch (final) {
    case 'A': t->row -= (a ? a : 1); break;
    case 'B': t->row += (a ? a : 1); break;
    case 'C': t->col += (a ? a : 1); break;
    case 'D': t->col -= (a ? a : 1); break;
    case 'G': t->col = (a ? a : 1) - 1; break;
    case 'H':
    case 'f':
        t->row = (a ? a : 1) - 1;
        t->col = (b ? b : 1) - 1;
        break;
    case 'K': term_erase_line(t, a); break;
    case 'J': term_erase_screen(t, a); break;

    case 'n':
        /*
         * Device Status Report -- "where is your cursor?". This is ours to
         * answer, because we *are* the terminal on this side: there is nothing
         * else between the shell and the screen.
         *
         * It is not optional. esp_linenoise finds the terminal width by sending
         * this query and reading the reply, so with nobody answering it waits
         * for ever inside create_instance -- before the session task exists and
         * before a frame is ever sent, which is why the viewer was simply
         * black. Over SSH the client's terminal emulator answers; a VNC viewer
         * is a framebuffer and never will.
         */
        if (a == 5) {
            /*
             * Status report, which is what esp_linenoise_probe() actually
             * sends -- not the cursor-position request it looks like. It
             * requires exactly "ESC[0n" (four bytes) within 500 ms, and if it
             * does not get it it concludes the terminal is dumb and turns line
             * editing and history OFF. So this reply is what makes arrows,
             * history and completion work at all.
             */
            term_reply(t, "\x1b[0n", 4);
        } else if (a == 6) {
            /* Cursor position, the other thing a program may ask for. */
            char reply[16];
            const int n = snprintf(reply, sizeof(reply), "\x1b[%d;%dR",
                                   t->row + 1, t->col + 1);
            if (n > 0 && (size_t)n < sizeof(reply)) {
                term_reply(t, reply, (size_t)n);
            }
        }
        break;

    case 'c':
        /*
         * Device Attributes. Not used for anything here, but a terminal that
         * does not answer is a terminal something will wait on -- and every
         * query answered is one fewer way to hang.
         */
        term_reply(t, "\x1b[?1;2c", 7);
        break;

    case 'm': term_sgr(t, (int)t->nparam); break;

    case 'h':
    case 'l':
        if (t->priv && a == 1) {
            t->app_cursor = (final == 'h');    /* DECCKM, which ncurses' keypad() sets */
        }
        break;

    default:  break;    /* the rest: recognised, and nothing to render */
    }

    if (t->row < 0)          { t->row = 0; }
    if (t->row >= t->rows)   { t->row = t->rows - 1; }
    if (t->col < 0)          { t->col = 0; }
    if (t->col >= t->cols)   { t->col = t->cols - 1; }

    term_cursor_left(t, orow, ocol);
}

static void term_putc_inner(espix_term_t *t, char c);

/*
 * Every path that can move the cursor goes through here, so the old cursor cell
 * is always repainted -- whether the move was a character, a newline or an
 * escape sequence. Splitting the body out rather than auditing every return in
 * it is what keeps that true when the next one is added.
 */
static void term_putc(espix_term_t *t, char c)
{
    const int orow = t->row;
    const int ocol = t->col;

    term_putc_inner(t, c);
    term_cursor_left(t, orow, ocol);
}

static void term_putc_inner(espix_term_t *t, char c)
{
    /*
     * Escape sequences: parsed, and the ones that move the cursor acted on.
     * Dropping the ESC alone is not harmless -- its arguments are printable, so
     * a colour sequence draws as "[36m" -- and dropping the whole thing is not
     * enough either, because then a cursor-home does not go home and a
     * full-screen program appends for ever.
     *
     * Unknown sequences are consumed and ignored, which is what keeps this
     * robust rather than exhaustive.
     */
    if (c == 0x1B) {
        t->esc    = 1;
        t->nparam = 0;
        t->param  = 0;
        t->priv   = false;
        return;
    }
    if (t->esc == 1) {
        t->esc = (c == '[') ? 2 : 0;        /* only CSI is understood */
        return;
    }
    if (t->esc == 2) {
        if (c == '?' && t->nparam == 0 && t->param == 0) {
            t->priv = true;
        } else if (c >= '0' && c <= '9') {
            t->param = t->param * 10 + (c - '0');
            if (t->param > 9999) {
                t->param = 9999;
            }
        } else if (c == ';') {
            if (t->nparam < 8) {
                t->params[t->nparam++] = (uint16_t)t->param;
            }
            t->param = 0;
        } else if (c >= 0x40 && c <= 0x7E) {
            t->esc = 0;
            term_csi(t, c);
        }
        return;
    }

    /*
     * UTF-8, one cell per code point. Without this the motd's antenna -- box
     * drawing, three bytes each -- drew three columns per glyph and wrapped,
     * shifting every line underneath it.
     */
    if (t->utf_need > 0) {
        if (((unsigned char)c & 0xC0) == 0x80) {
            t->utf = (t->utf << 6) | ((unsigned char)c & 0x3F);
            if (--t->utf_need == 0) {
                term_glyph(t, t->utf);
            }
        } else {
            t->utf_need = 0;                /* malformed: drop it */
        }
        return;
    }
    if ((unsigned char)c >= 0xC0) {
        const unsigned char u = (unsigned char)c;
        t->utf      = u & (u >= 0xF0 ? 0x07u : (u >= 0xE0 ? 0x0Fu : 0x1Fu));
        t->utf_need = u >= 0xF0 ? 3 : (u >= 0xE0 ? 2 : 1);
        return;
    }

    if (c == '\n') { t->col = 0; term_newline(t); return; }
    if (c == '\r') { t->col = 0; return; }

    if (c == '\b') {
        if (t->col > 0) {
            const size_t at = (size_t)t->row * (size_t)t->cols + t->col - 1;

            t->col--;
            t->grid[at] = ' ';
            t->attr[at] = t->cur_attr;
            term_cell(t, t->row, t->col, ' ');
        }
        return;
    }

    if (c == '\t') {
        /* The motd aligns its columns with tabs, and a tab is not one character
         * of output -- dropping it pulls everything after it leftwards, which
         * is exactly how it looked. Next multiple of eight, as every terminal
         * does it. */
        do {
            term_putc(t, ' ');
        } while (t->col % 8 != 0);
        return;
    }

    if (c < 0x20 || c > 0x7E) {
        return;
    }

    const size_t at = (size_t)t->row * (size_t)t->cols + t->col;

    t->grid[at] = c;
    t->attr[at] = t->cur_attr;
    term_cell(t, t->row, t->col, c);

    if (++t->col >= t->cols) {
        t->col = 0;
        term_newline(t);
    }
}

/*
 * Redraw from the model. This is what makes ownership a repaint rather than a
 * handover of state: a terminal keeps its screen whether or not it is the one
 * on display -- and, for the console, whether or not it is behind the desktop.
 */
static void term_view_flush(espix_term_t *t)
{
    if (t->view.flush != NULL) {
        t->view.flush(t->view.ctx);
    }
}

static void term_repaint(espix_term_t *t)
{
    if (t->defer) {
        term_mark_all(t);
        return;
    }
    if (t->view.clear != NULL) {
        t->view.clear(t->view.ctx);
    }
    for (int r = 0; r < t->rows; r++) {
        term_draw_row(t, r);
    }
    term_view_flush(t);
}

/* The end of a write: every row it touched, drawn once each. */
static void term_flush(espix_term_t *t)
{
    if (t->repaint_all) {
        t->repaint_all = false;
        memset(t->dirty, 0, sizeof(t->dirty));

        if (t->view.clear != NULL) {
            t->view.clear(t->view.ctx);
        }
        for (int r = 0; r < t->rows; r++) {
            term_draw_row(t, r);
        }
        term_view_flush(t);
        return;
    }

    for (int r = 0; r < t->rows; r++) {
        if (t->dirty[r >> 3] & (uint8_t)(1u << (r & 7))) {
            term_draw_row(t, r);
        }
    }
    memset(t->dirty, 0, sizeof(t->dirty));
    term_view_flush(t);
}

void espix_term_repaint(espix_term_t *t)
{
    if (t != NULL) {
        term_repaint(t);
    }
}

bool espix_term_resize(espix_term_t *t, int cols, int rows)
{
    if (t == NULL || cols <= 0 || cols > ESPIX_TERM_MAX_COLS ||
        rows <= 0 || rows > ESPIX_TERM_MAX_ROWS) {
        return false;
    }
    if (cols == t->cols && rows == t->rows) {
        return true;
    }
    if (t->view.write != NULL) {
        t->cols = cols;
        t->rows = rows;
        espix_tty_set_winsize(t->tty, cols, rows);
        return true;
    }

    const size_t cells = (size_t)cols * (size_t)rows;

    char *grid = heap_caps_malloc(cells, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (grid == NULL) {
        grid = heap_caps_malloc(cells, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (grid == NULL) {
        return false;                   /* the old size stays, and still works */
    }
    memset(grid, ' ', cells);

    uint8_t *attr = heap_caps_malloc(cells, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (attr == NULL) {
        attr = heap_caps_malloc(cells, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (attr == NULL) {
        heap_caps_free(grid);
        return false;
    }
    memset(attr, TERM_ATTR_DEFAULT, cells);

    (void)xSemaphoreTakeRecursive(t->lock, portMAX_DELAY);

    /* Same row, same column, for as much of both grids as exists. */
    const int keep_rows = rows < t->rows ? rows : t->rows;
    const int keep_cols = cols < t->cols ? cols : t->cols;

    for (int r = 0; r < keep_rows; r++) {
        memcpy(grid + (size_t)r * (size_t)cols,
               t->grid + (size_t)r * (size_t)t->cols, (size_t)keep_cols);
        memcpy(attr + (size_t)r * (size_t)cols,
               t->attr + (size_t)r * (size_t)t->cols, (size_t)keep_cols);
    }

    heap_caps_free(t->grid);
    heap_caps_free(t->attr);
    t->grid = grid;
    t->attr = attr;
    t->cols = cols;
    t->rows = rows;

    if (t->row >= rows) { t->row = rows - 1; }
    if (t->col >= cols) { t->col = cols - 1; }
    if (t->row < 0)     { t->row = 0; }
    if (t->col < 0)     { t->col = 0; }

    term_repaint(t);
    (void)xSemaphoreGiveRecursive(t->lock);
    espix_tty_set_winsize(t->tty, cols, rows);
    return true;
}

int espix_term_cols(const espix_term_t *t)
{
    return t != NULL ? t->cols : 0;
}

int espix_term_rows(const espix_term_t *t)
{
    return t != NULL ? t->rows : 0;
}

const char *espix_term_row_text(const espix_term_t *t, int row)
{
    if (t == NULL || row < 0 || row >= t->rows) {
        return NULL;
    }
    return t->grid + (size_t)row * (size_t)t->cols;
}

const uint8_t *espix_term_row_attr(const espix_term_t *t, int row)
{
    if (t == NULL || row < 0 || row >= t->rows) {
        return NULL;
    }
    return t->attr + (size_t)row * (size_t)t->cols;
}

/* ------------------------------------------------------------------ */
/* Input and output                                                    */
/* ------------------------------------------------------------------ */

void espix_term_key(espix_term_t *t, uint32_t keysym, bool down)
{
    if (t == NULL) {
        return;
    }

    /*
     * Modifiers are key events of their own -- an RFB KeyEvent carries a keysym
     * and nothing else -- so Ctrl-C arrives as Control down, then 'c' down.
     * Without tracking that, a terminal saw the letter 'c' and no interrupt at
     * all, which is why Ctrl-C did nothing however well everything else worked.
     */
    if (keysym == 0xFFE3 || keysym == 0xFFE4) {         /* Control_L, _R */
        t->ctrl = down;
        return;
    }
    if (!down) {
        return;
    }

    char ch = espix_keysym_char(keysym);
    if (ch == '\0') {
        /*
         * Everything that is not text. A viewer arrives with a keysym and
         * espix_keysym_char() answers 0 for every key that has no character --
         * which is every key a full-screen program navigates with. A terminal
         * sends those as escape sequences, so that is what is queued here; over
         * SSH they arrive that way already, which is why this only showed up in
         * a window.
         */
        static const struct {
            uint32_t    keysym;
            const char *seq;
            const char *app;            /* under DECCKM, where it differs */
        } s_key_seq[] = {
            { 0xFF52, "\x1b[A",   "\x1bOA" },   /* Up */
            { 0xFF54, "\x1b[B",   "\x1bOB" },   /* Down */
            { 0xFF53, "\x1b[C",   "\x1bOC" },   /* Right */
            { 0xFF51, "\x1b[D",   "\x1bOD" },   /* Left */
            { 0xFF50, "\x1b[1~",  "\x1bOH" },   /* Home */
            { 0xFF57, "\x1b[4~",  "\x1bOF" },   /* End */
            { 0xFF55, "\x1b[5~",  NULL },       /* Page Up */
            { 0xFF56, "\x1b[6~",  NULL },       /* Page Down */
            { 0xFF63, "\x1b[2~",  NULL },       /* Insert */
            { 0xFF9F, "\x1b[3~",  NULL },       /* KP_Delete */
            { 0xFFFF, "\x1b[3~",  NULL },       /* Delete */
            { 0xFF09, "\t",       NULL },       /* Tab */
            { 0xFE20, "\x1b[Z",   NULL },       /* Shift+Tab */
            { 0xFF1B, "\x1b",     NULL },       /* Escape */
            { 0xFFBE, "\x1bOP",   NULL },       /* F1-F12, as xterm sends them */
            { 0xFFBF, "\x1bOQ",   NULL },
            { 0xFFC0, "\x1bOR",   NULL },
            { 0xFFC1, "\x1bOS",   NULL },
            { 0xFFC2, "\x1b[15~", NULL },
            { 0xFFC3, "\x1b[17~", NULL },
            { 0xFFC4, "\x1b[18~", NULL },
            { 0xFFC5, "\x1b[19~", NULL },
            { 0xFFC6, "\x1b[20~", NULL },
            { 0xFFC7, "\x1b[21~", NULL },
            { 0xFFC8, "\x1b[23~", NULL },
            { 0xFFC9, "\x1b[24~", NULL },
        };

        for (size_t i = 0; i < sizeof(s_key_seq) / sizeof(s_key_seq[0]); i++) {
            if (s_key_seq[i].keysym == keysym) {
                const char *const seq = (t->app_cursor && s_key_seq[i].app != NULL) ? s_key_seq[i].app
                                                                                     : s_key_seq[i].seq;
                (void)espix_tty_input(t->tty, seq, strlen(seq));
                return;
            }
        }
        return;
    }

    /* Ctrl-<key> is the key's low five bits, which is where ^C = 0x03 comes
     * from. Shift needs nothing: the client sends the shifted keysym. */
    if (t->ctrl) {
        if (ch >= 'a' && ch <= 'z') {
            ch = (char)(ch - 'a' + 1);
        } else if (ch >= 'A' && ch <= 'Z') {
            ch = (char)(ch - 'A' + 1);
        } else if (ch == ' ') {
            ch = 0x00;
        } else if (ch >= '@' && ch <= '_') {
            ch = (char)(ch - '@');
        }
    }

    (void)espix_tty_input(t->tty, &ch, 1);
}

void espix_term_input(espix_term_t *t, const char *data, size_t len)
{
    if (t != NULL && len > 0) {
        (void)espix_tty_input(t->tty, data, len);
    }
}

void espix_term_write(espix_term_t *t, const char *data, size_t len)
{
    if (t == NULL) {
        return;
    }
    if (t->view.write != NULL) {
        /* The editor's probe, answered here: it blocks reading the answer, before the view can give one. */
        if (t->editor_out && len >= 4 && memcmp(data, "\x1b[5n", 4) == 0) {
            memcpy(t->reply, "\x1b[0n", 4);
            t->reply_len = 4;
            t->reply_pos = 0;
            return;
        }
        t->view.write(t->view.ctx, data, len);
        return;
    }
    (void)xSemaphoreTakeRecursive(t->lock, portMAX_DELAY);

    /* A nested write keeps the outer batch open; only the outermost flushes. */
    const bool batched = t->defer;

    if (!batched) {
        t->defer       = true;
        t->repaint_all = false;
        memset(t->dirty, 0, sizeof(t->dirty));
    }

    for (size_t i = 0; i < len; i++) {
        term_putc(t, data[i]);
    }

    if (batched) {
        (void)xSemaphoreGiveRecursive(t->lock);
        return;
    }

    t->defer = false;
    term_flush(t);

    /* An app's query answered as typed input, outside the parse its echo would re-enter. */
    char          reply[sizeof(t->app_reply)];
    const uint8_t n = t->app_reply_len;
    memcpy(reply, t->app_reply, n);
    t->app_reply_len = 0;
    (void)xSemaphoreGiveRecursive(t->lock);
    if (n > 0) {
        (void)espix_tty_input(t->tty, reply, n);
    }
}

void espix_term_feed(espix_term_t *t, const char *line)
{
    if (t == NULL || line == NULL) {
        return;
    }
    strlcpy(t->startup, line, sizeof(t->startup));
}

bool espix_term_cursor(const espix_term_t *t, int *row, int *col)
{
    if (t == NULL || t->rows <= 0 || t->cols <= 0) {
        return false;
    }
    if (row != NULL) {
        *row = t->row;
    }
    if (col != NULL) {
        *col = t->col;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* The session                                                         */
/* ------------------------------------------------------------------ */

static espix_term_t *term_of(espix_session_t *s)
{
    return (espix_term_t *)s->transport;
}

/* The canvas grid's size, for espix_term_size(). */
static void term_term_size(espix_session_t *s, int *cols, int *rows)
{
    const espix_term_t *t = term_of(s);

    *cols = t->cols;
    *rows = t->rows;
}

static int term_write(espix_session_t *s, const char *data, size_t len)
{
    espix_term_t *t = term_of(s);

    /* An emulator of the view's own gets output as a pty's reader does: through the tty's processing. */
    if (t->view.write != NULL) {
        (void)espix_tty_write(t->tty, data, len);
        return (int)len;
    }
    espix_term_write(t, data, len);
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
    if (t->view.write != NULL) {
        (void)espix_tty_write(t->tty, buf, count);
    } else {
        espix_term_write(t, buf, count);
    }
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
    if (t->startup[0] != '\0') {
        strlcpy(buf, t->startup, len);
        t->startup[0] = '\0';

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
    t->app_cursor = false;      /* an app that died in keypad mode leaves the editor its own arrows */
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

/* The tty's output, and its echo from the viewer's task: both a write under the terminal's lock. */
static ssize_t term_tty_out(void *ctx, const void *buf, size_t len)
{
    espix_term_write((espix_term_t *)ctx, buf, len);
    return (ssize_t)len;
}

espix_session_t *espix_term_session(espix_term_t *t)
{
    espix_session_t *s = &t->session;

    *s = (espix_session_t){
        .cwd            = "/",
        .read_line      = term_read_line,
        .write          = term_write,
        .open_stream    = term_open_stream,
        .tty            = t->tty,
        .transport      = t,
        .term_size      = term_term_size,
        .fg_pgid         = ESPIX_PID_NONE,
        .login          = false,
        /*
         * True now that there is a parser behind this. It is not cosmetic:
         * commands read it to decide whether they may use cursor addressing,
         * and `top` printed a fresh screenful per update while it was false --
         * which is the "scrolling for ever" that a terminal without escapes
         * genuinely should do.
         */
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
    if (view == NULL || cols <= 0 || cols > ESPIX_TERM_MAX_COLS ||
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

    const size_t cells = (size_t)cols * (size_t)rows;

    t->grid = heap_caps_malloc(cells, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (t->grid == NULL) {
        t->grid = heap_caps_malloc(cells, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (t->grid == NULL) {
        free(t);
        return NULL;
    }
    memset(t->grid, ' ', cells);

    t->attr = heap_caps_malloc(cells, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (t->attr == NULL) {
        t->attr = heap_caps_malloc(cells, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (t->attr == NULL) {
        heap_caps_free(t->grid);
        heap_caps_free(t->attr);
        free(t);
        return NULL;
    }
    memset(t->attr, TERM_ATTR_DEFAULT, cells);
    term_sgr_reset(t);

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
        heap_caps_free(t->grid);
        heap_caps_free(t->attr);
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
        heap_caps_free(t->grid);
        heap_caps_free(t->attr);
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
        heap_caps_free(t->grid);
        heap_caps_free(t->attr);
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
    if (t->grid != NULL) {
        heap_caps_free(t->grid);
        t->grid = NULL;
    }
    if (t->attr != NULL) {
        heap_caps_free(t->attr);
        t->attr = NULL;
    }
    free(t);
}
