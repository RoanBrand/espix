/* SPDX-License-Identifier: MIT */
#include "basic.h"
#include "terminal.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define PROGRAM_LIMIT (32u * 1024u)
#define COMMAND_LIMIT 1024u

static const char help[] =
    "Enter a statement to execute it now.\n"
    "EDIT  enter a new program in source order; finish with .END or discard with .CANCEL\n"
    "RUN   run the stored program from the start\n"
    "LIST  display the stored program\n"
    "NEW   clear the stored program and variables\n"
    "HELP  show commands\n"
    "QUIT  leave BASIC\n"
    "At READY, a labelled line replaces its match or appends; a bare label deletes it.\n"
    "In EDIT, labels are optional and every line is kept, including a bare label.\n";

static int command_is(const char *text, const char *word) {
    while (*word && toupper((unsigned char)*text) == *word) { ++text; ++word; }
    while (isspace((unsigned char)*text)) ++text;
    return !*text && !*word;
}

struct program {
    char *text;
    size_t length;
    size_t capacity;
};

static void clear_program(struct program *program) {
    free(program->text);
    *program = (struct program){0};
}

/* Replace a span with the supplied physical line and a newline; NULL deletes it. */
static int replace_line(struct program *program, size_t offset, size_t removed,
                        const char *line, FILE *errors) {
    size_t added = line ? strlen(line) + 1 : 0;
    size_t total = program->length - removed + added;
    if (total > PROGRAM_LIMIT) {
        fputs("Program exceeds 32 KiB\n", errors);
        return 1;
    }
    if (!added && !removed) return 0;
    if (total + 1 > program->capacity) {
        size_t capacity = program->capacity ? program->capacity * 2 : 128;
        if (capacity < total + 1) capacity = total + 1;
        if (capacity > PROGRAM_LIMIT + 1) capacity = PROGRAM_LIMIT + 1;
        char *larger = realloc(program->text, capacity);
        if (!larger) {
            fputs("Out of memory\n", errors);
            return 1;
        }
        program->text = larger;
        program->capacity = capacity;
    }
    char *at = program->text + offset;
    memmove(at + added, at + removed, program->length - offset - removed);
    if (line) {
        memcpy(at, line, added - 1);
        at[added - 1] = '\n';
    }
    program->length = total;
    program->text[total] = '\0';
    return 0;
}

/* Match labels by their original token spelling, under the interpreter's case
 * rules. A new label belongs at the end; updating one keeps its position. */
static int edit_label(struct program *program, const char *line,
                      const char *label, size_t label_size, FILE *errors) {
    const char *body = label + label_size;
    while (*body == ' ' || *body == '\t') ++body;
    const char *replacement = *body ? line : NULL;
    size_t pos = 0;
    while (pos < program->length) {
        const char *start = program->text + pos;
        const char *stored = start;
        if (pos == 0 && strncmp(stored, "\xef\xbb\xbf", 3) == 0) stored += 3;
        while (*stored == ' ' || *stored == '\t') ++stored;
        size_t span = (size_t)(strchr(start, '\n') - start) + 1;
        if (basic_label_length(stored) == label_size && basic_label_equal(stored, label, label_size))
            return replace_line(program, pos, span, replacement, errors);
        pos += span;
    }
    return replace_line(program, pos, 0, replacement, errors);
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
    char *line = malloc(COMMAND_LIMIT + 1);
    if (!vm || !line) {
        fputs("Out of memory\n", errors);
        if (vm) basic_free(vm);
        free(line);
        return 1;
    }
    if (interactive) fputs("espixBasic 0.1.1\nType HELP for commands.\n", output);
    struct program program = {0}, draft = {0};
    bool entering = false, draft_failed = false;
    int status = 0;
    struct line_input reader = {input, interactive == BASIC_TERMINAL_UART ? output : NULL, 0};
    basic_set_reader(vm, read_line, &reader);
    for (;;) {
        if (interactive) {
            fputs(entering ? "EDIT> " : "READY> ", output);
            fflush(output);
        }
        int result = read_line(&reader, line, COMMAND_LIMIT + 1);
        if (result == 0) {
            if (entering) {
                fputs("End of input before .END; edit discarded\n", errors);
                status = 1;
            }
            break;
        }
        if (result == -2) {
            fputs("Terminal read failed\n", errors);
            status = 1;
            break;
        }
        if (result == -1) {
            fputs("Invalid input or line exceeds 1024 bytes\n", errors);
            if (entering) draft_failed = true;
            status = 1;
            continue;
        }
        char *cmd = line;
        while (isspace((unsigned char)*cmd)) ++cmd;
        if (entering) {
            if (command_is(cmd, ".END") || command_is(cmd, ".CANCEL")) {
                if (command_is(cmd, ".END") && !draft_failed) {
                    clear_program(&program);
                    program = draft;
                    draft = (struct program){0};
                } else {
                    clear_program(&draft);
                    if (draft_failed) fputs("Edit discarded; previous program kept\n", errors);
                }
                entering = false;
            } else if (!draft_failed && replace_line(&draft, draft.length, 0, line, errors)) {
                draft_failed = true;
                status = 1;
            }
            continue;
        }
        if (!*cmd) continue;
        size_t label_size = basic_label_length(cmd);
        result = 0;
        if (label_size) result = edit_label(&program, line, cmd, label_size, errors);
        else if (command_is(cmd, "EDIT")) {
            entering = true;
            draft_failed = false;
        } else if (command_is(cmd, "RUN")) {
            basic_reset(vm);
            result = basic_run(vm, program.text ? program.text : "");
        } else if (command_is(cmd, "NEW")) {
            basic_reset(vm);
            clear_program(&program);
        } else if (command_is(cmd, "LIST")) {
            if (program.text) fputs(program.text, output);
        } else if (command_is(cmd, "HELP")) fputs(help, output);
        else if (command_is(cmd, "QUIT") || command_is(cmd, "BYE")) break;
        else result = basic_run(vm, cmd);
        fflush(output);
        if (result && !interactive) status = 1;
    }
    clear_program(&draft);
    clear_program(&program);
    free(line);
    basic_free(vm);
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
