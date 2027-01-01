/* SPDX-License-Identifier: MIT */
#ifndef ESPIXBASIC_BASIC_H
#define ESPIXBASIC_BASIC_H
#include <stdio.h>

/* Lex the number-shaped token at the start of text. Labels keep their original
 * spelling. A non-digit returns zero; the caller checks length and context. */
size_t basic_label_length(const char *text);
/* Compare two already length-checked label spans, with BASIC's case folding. */
int basic_label_equal(const char *a, const char *b, size_t len);

typedef struct Basic Basic;
/* Streams are borrowed. A VM has no global or shared language state. */
Basic *basic_new(FILE *in, FILE *out, FILE *err);
void basic_free(Basic *basic);
/* Callback returns 1 for a terminated input line without newline, 0 for EOF,
 * negative on read failure or overflow. NULL restores the stream reader. */
void basic_set_reader(Basic *basic, int (*reader)(void *, char *, size_t), void *context);
/* Clear variables, e.g. before running a newly edited program. */
void basic_reset(Basic *basic);
/* Execute a whole NUL-terminated source, retaining scalar variables across calls.
 * Return 0 on success; report errors with physical line numbers on err. */
int basic_run(Basic *basic, const char *source);
#endif
