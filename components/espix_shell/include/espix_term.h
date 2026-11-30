/*
 * A terminal session: a tty, the line editor and a shell, with the emulator and
 * the drawing left to the caller.
 *
 * Both of espix's terminals -- the on-screen console and the desktop's window --
 * emulate with libvterm (espix_vt.h) and draw in their own places, so what is
 * shared here is everything that is not pixels: the tty and its line discipline,
 * the editor, the session, and the answer to the editor's own probe.
 *
 * Ownership stays with the caller. A terminal is created, run in the caller's
 * own task, and freed when that task ends; it does not start tasks or claim the
 * screen, because those are the caller's business (one is a screen owner, the
 * other is a window).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "espix_shell.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A row longer than this is a size somebody got wrong, not a screen. */
#define ESPIX_TERM_MAX_COLS 160
#define ESPIX_TERM_MAX_ROWS 100

/* Where the session's output goes: raw, after the tty's output processing, to the caller's emulator. */
typedef struct {
    void *ctx;
    void (*write)(void *ctx, const char *data, size_t len);
} espix_term_view_t;

typedef struct espix_term espix_term_t;

/*
 * A terminal of `cols` x `rows` cells, writing through `view` (copied). `user`
 * names the command history's owner, which is per-account rather than per-screen.
 */
espix_term_t *espix_term_new(const espix_term_view_t *view, int cols, int rows,
                             const char *user);

/* Frees the tty and the editor. Not reentrant with run(). */
void espix_term_free(espix_term_t *t);

/*
 * The session the shell runs on, with the callbacks that reach this terminal
 * already filled in. The caller sets the identity it wants -- name, uid, gid,
 * user, home, cwd -- before espix_term_run(), because that is a policy about who
 * is at the keyboard and not a property of a terminal.
 */
espix_session_t *espix_term_session(espix_term_t *t);

/*
 * Run the shell on this terminal until it is stopped: the motd, then a session,
 * then another, because `exit` ends the session rather than the terminal. Runs
 * in the caller's task and does not return until espix_term_stop().
 */
void espix_term_run(espix_term_t *t);

/* Ask run() to return. Idempotent, and safe from any task. */
void espix_term_stop(espix_term_t *t);
bool espix_term_stopping(const espix_term_t *t);

/* One session: espix_term_run() returns at `exit`, as a terminal window's does, rather than starting another. */
void espix_term_once(espix_term_t *t);

/* Bytes as if typed: what the caller's emulator encodes a key or a reply as. */
void espix_term_input(espix_term_t *t, const char *data, size_t len);

/*
 * Run `line` at the terminal's first prompt, as if it had been typed there.
 *
 * Deliberately not a push into the key queue, which is what this looks like it
 * should be. esp_linenoise answers its own cursor-position query through that
 * queue as soon as it starts, so bytes put there before the shell reads are
 * parsed as the reply to a question nobody asked yet -- and the command is
 * eaten. This is a line waiting for the first read_line() instead, which is the
 * moment a person would have typed it.
 *
 * One line, once: the first session claims it, and the next session after an
 * `exit` starts at an empty prompt.
 */
void espix_term_feed(espix_term_t *t, const char *line);

/* A new size, for the tty's window size and so the session's SIGWINCH; the emulator resizes itself. */
bool espix_term_resize(espix_term_t *t, int cols, int rows);

#ifdef __cplusplus
}
#endif
