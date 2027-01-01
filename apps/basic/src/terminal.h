#ifndef ESPIXBASIC_TERMINAL_H
#define ESPIXBASIC_TERMINAL_H

#include <stdio.h>

enum { BASIC_TERMINAL_BATCH, BASIC_TERMINAL_INTERACTIVE, BASIC_TERMINAL_UART };

int basic_terminal(FILE *input, FILE *output, FILE *errors, int interactive);
int basic_file(FILE *source, FILE *input, FILE *output, FILE *errors);

#endif
