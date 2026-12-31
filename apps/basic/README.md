# BASIC

`basic` is a native terminal interpreter for a subset of [mpBASIC](https://github.com/Tangerino/mpBASIC/tree/4d816b4dc935b0b8f32deef3d24a2dcca25f5bfc), the BASIC interpreter by Carlos Tangerino. It is an optional C app for ESPiX. No MicroPython runtime is required.

From the ESPiX repository root, with the development environment loaded:

```sh
IDF_TARGET=esp32s3 tools/build-apps.sh basic
scp apps/basic/build-esp32s3/basic.staged esp@BOARD:basic
ssh -t esp@BOARD ./basic
```

Use `esp32s31` in both paths for the S31. With the full-profile S3, the app includes its C library to avoid requiring the exact shared-library build ID. The S31 uses the board's `/lib/libc.so`. The `manual` marker leaves the application out of the default firmware image. To install it as a command on the device, run `sudo mv basic /bin/basic`.

Enter and run a program in the editor:

```basic
EDIT
INPUT "Your name? ", $NAME
FOR I = 1 TO 3
    PRINT "Hello ", $NAME, " (", I, ")\n"
NEXT
.END
RUN
```

`EDIT` starts a fresh draft. Type or paste the program in execution order, then enter `.END` to replace the stored program or `.CANCEL` to discard the draft. A `.bas` file contains only the program between these editor commands.

Labels are optional numeric tokens at the start of a physical line. `GOTO 020` targets `020`, which is distinct from `20`. Hexadecimal labels ignore letter case. A label may occupy a line by itself in a file or in `EDIT`. The interpreter executes the source in the order written, including lines with labels.

At the prompt, an unlabelled statement runs immediately. A labelled statement updates the matching label in place or appends a new line. A bare label at the prompt deletes the stored line. `LIST` shows the source, `RUN` starts it with fresh variables, `NEW` clears the program and variables, and `QUIT` exits. Run a saved file with `basic file.bas`. `PRINT` concatenates items; use `"\n"` for a newline. This first profile covers scalars, numeric and string expressions, terminal I/O, conditionals, loops and subroutines. Arrays, timers, gates, host extension words and hardware access are outside the profile. See `examples/count.bas` and `tests/upstream_cases.json` for executable examples.

For host-side development, run the following from the ESPiX root:

```sh
cmake -S apps/basic -B /tmp/espix-basic-host
cmake --build /tmp/espix-basic-host
ctest --test-dir /tmp/espix-basic-host --output-on-failure
```

The language tests include 154 successful source/output pairs from the mpBASIC test suite at `4d816b4`. The app and its test vectors retain the upstream MIT license in `LICENSE`.
