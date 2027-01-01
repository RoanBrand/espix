/* SPDX-License-Identifier: MIT */
#include "terminal.h"
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc == 1) return basic_terminal(stdin, stdout, stderr, isatty(STDIN_FILENO));
    if (argc == 2 && strcmp(argv[1], "-i") == 0) return basic_terminal(stdin, stdout, stderr, 1);
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        puts("Usage: basic [-i | file.bas]\nInteractive terminal or BASIC source file. Use -i to force prompts.");
        return 0;
    }
    if (argc != 2) { fputs("Usage: basic [-i | file.bas]\n", stderr); return 2; }
    FILE *source = fopen(argv[1], "rb");
    if (!source) { perror(argv[1]); return 1; }
    int status = basic_file(source, stdin, stdout, stderr);
    fclose(source);
    return status;
}
