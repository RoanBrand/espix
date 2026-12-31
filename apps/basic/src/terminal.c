/* SPDX-License-Identifier: MIT */
#include "basic.h"
#include "terminal.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define PROGRAM_LIMIT (32u * 1024u)
#define COMMAND_LIMIT 1024u

static const char help[] =
    "Enter a statement, or a numbered line to edit the program.\n"
    "RUN   run the program from the start\n"
    "LIST  display the program\n"
    "NEW   clear the program and variables\n"
    "HELP  show commands\n"
    "QUIT  leave BASIC\n"
    "A line number alone deletes that line.\n";

static int command_is(const char *text, const char *word) {
    while (*word && toupper((unsigned char)*text) == *word) { ++text; ++word; }
    while (isspace((unsigned char)*text)) ++text;
    return !*text && !*word;
}

/* The editor keeps one sorted text buffer, passed directly to the interpreter. */
static int edit_line(char **program, size_t *length, const char *line, FILE *errors) {
    char *end;
    errno = 0;
    unsigned long label = strtoul(line, &end, 10);
    if (errno || label > 2147483647UL || (*end && !isspace((unsigned char)*end))) {
        fputs("Invalid line number\n", errors);
        return 1;
    }
    while (isspace((unsigned char)*end)) ++end;
    char prefix[16];
    int prefix_len = snprintf(prefix, sizeof prefix, "%lu ", label);
    size_t body_len = strlen(end);
    size_t added = body_len ? (size_t)prefix_len + body_len + 1 : 0;
    size_t pos = 0, removed = 0;
    while (pos < *length) {
        const char *current = *program + pos;
        unsigned long stored = strtoul(current, NULL, 10);
        size_t bytes = (size_t)(strchr(current, '\n') - current) + 1;
        if (stored >= label) {
            if (stored == label) removed = bytes;
            break;
        }
        pos += bytes;
    }
    size_t new_length = *length - removed + added;
    if (new_length > PROGRAM_LIMIT) { fputs("Program exceeds 32 KiB\n", errors); return 1; }
    if (added > removed) {
        char *larger = realloc(*program, new_length + 1);
        if (!larger) { fputs("Out of memory\n", errors); return 1; }
        *program = larger;
    }
    if (*program) {
        char *at = *program + pos;
        memmove(at + added, at + removed, *length - pos - removed + 1);
        if (added) {
            memcpy(at, prefix, (size_t)prefix_len);
            memcpy(at + prefix_len, end, body_len);
            at[added - 1] = '\n';
        }
        (*program)[new_length] = '\0';
    }
    *length = new_length;
    return 0;
}

/* Read a complete line, draining oversized or malformed input to its end. */
struct line_input {
    FILE *stream;
    FILE *echo;
    int after_cr;
};

static int read_line(void *context, char *line, size_t capacity) {
    struct line_input *input = context;
    size_t n = 0;
    int c, invalid = 0;
    for (;;) {
        c = fgetc(input->stream);
        if (input->after_cr) {
            input->after_cr = 0;
            if (c == '\n') continue;
        }
        if (c == EOF || c == '\n' || c == '\r') break;
        if (!c) invalid = 1;
        if (invalid) continue;
        if (c == '\b' || c == 127) {
            if (n) {
                do { --n; } while (n && ((unsigned char)line[n] & 0xC0) == 0x80);
                if (input->echo) fputs("\b \b", input->echo);
            }
        } else if (n < capacity - 1) {
            line[n++] = (char)c;
            if (input->echo) fputc(c, input->echo);
        }
        else invalid = 1;
    }
    input->after_cr = (c == '\r');
    if (input->echo && c != EOF) fputc('\n', input->echo);
    line[n] = '\0';
    if (ferror(input->stream)) return -2;
    if (invalid) return -1;
    return c == EOF && n == 0 ? 0 : 1;
}

int basic_terminal(FILE *input, FILE *output, FILE *errors, int interactive) {
    Basic *vm = basic_new(input, output, errors);
    char *program = calloc(1, 1);
    char *line = malloc(COMMAND_LIMIT + 1);
    if (!vm || !program || !line) {
        fputs("Out of memory\n", errors);
        if (vm) basic_free(vm);
        free(program); free(line); return 1;
    }
    if (interactive) fputs("espixBasic 0.1.0\nType HELP for commands.\n", output);
    size_t length = 0;
    int status = 0;
    struct line_input reader = {input, interactive == BASIC_TERMINAL_UART ? output : NULL, 0};
    basic_set_reader(vm, read_line, &reader);
    for (;;) {
        if (interactive) { fputs("READY> ", output); fflush(output); }
        int result = read_line(&reader, line, COMMAND_LIMIT + 1);
        if (result == 0) break;
        if (result == -2) { fputs("Terminal read failed\n", errors); status = 1; break; }
        if (result == -1) { fputs("Invalid input or line exceeds 1024 bytes\n", errors); status = 1; continue; }
        char *cmd = line;
        while (isspace((unsigned char)*cmd)) ++cmd;
        if (!*cmd) continue;
        if (isdigit((unsigned char)*cmd)) result = edit_line(&program, &length, cmd, errors);
        else if (command_is(cmd, "RUN")) { basic_reset(vm); result = basic_run(vm, program); }
        else if (command_is(cmd, "NEW")) { basic_reset(vm); length = 0; program[0] = '\0'; result = 0; }
        else if (command_is(cmd, "LIST")) { fputs(program, output); result = 0; }
        else if (command_is(cmd, "HELP")) { fputs(help, output); result = 0; }
        else if (command_is(cmd, "QUIT") || command_is(cmd, "BYE")) break;
        else result = basic_run(vm, cmd);
        fflush(output);
        if (result && !interactive) status = 1;
    }
    free(program); free(line); basic_free(vm);
    return status || ferror(output);
}

int basic_file(FILE *source, FILE *input, FILE *output, FILE *errors) {
    size_t used = 0, capacity = 512;
    char *text = malloc(capacity);
    int c, result = 1;
    if (!text) { fputs("Out of memory\n", errors); return 1; }
    while ((c = fgetc(source)) != EOF) {
        if (!c) { fputs("NUL in BASIC source\n", errors); goto done; }
        if (used == PROGRAM_LIMIT) { fputs("Program exceeds 32 KiB\n", errors); goto done; }
        if (used + 1 == capacity) {
            capacity = capacity > PROGRAM_LIMIT / 2 ? PROGRAM_LIMIT + 1 : capacity * 2;
            char *larger = realloc(text, capacity);
            if (!larger) { fputs("Out of memory\n", errors); goto done; }
            text = larger;
        }
        text[used++] = (char)c;
    }
    if (ferror(source)) { fputs("BASIC source read failed\n", errors); goto done; }
    text[used] = '\0';
    Basic *vm = basic_new(input, output, errors);
    if (!vm) { fputs("Out of memory\n", errors); goto done; }
    struct line_input reader = {input, NULL, 0};
    basic_set_reader(vm, read_line, &reader);
    result = basic_run(vm, text);
    basic_free(vm);
done:
    free(text);
    return result || ferror(output);
}
