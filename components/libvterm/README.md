# libvterm

Paul Evans' VT220/xterm terminal emulator library, MIT licence (`LICENSE`), the one neovim uses.
The desktop's terminal window drives it at the screen layer.

| | |
|---|---|
| Version | 0.3.3 |
| Source | https://launchpad.net/libvterm/trunk/v0.3/+download/libvterm-0.3.3.tar.gz |
| sha256 | `09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0` |

The tree is not committed. `tools/fetch-libvterm.py` downloads the tarball at configure time, checks
the sha256, and unpacks it unmodified into the gitignored `external/libvterm`; this component compiles
its `src/*.c`. The tarball ships the generated `src/encoding/*.inc`, so there is no perl step.

## Warnings

Silenced for this component only, since none are ours to fix:

- `missing-field-initializers`: `keyboard.c`'s key tables leave `csinum` to zero-fill.
- `implicit-fallthrough`: `parser.c`'s CSI_ARGS to CSI_INTERMED is deliberate, but its comment is too far from the label.
- `maybe-uninitialized`: `parser.c`'s `string_start` switch covers every parser state, and `state.c`'s DECRQSS cursor-shape switch covers every shape libvterm stores. Setting `VTERM_PROP_CURSORSHAPE` outside 1..3 ourselves would leave that reply's number uninitialized.
- `empty-body`: `DEBUG_LOG` is empty without `-DDEBUG`, leaving `if(!done) ;` in `pen.c`.

## Memory

All allocation goes through the `VTermAllocatorFunctions` passed to `vterm_build()` or
`vterm_new_with_allocator()`. The allocator must return zeroed memory and must not fail: libvterm never
checks for NULL. It keeps the pointer, so the struct must outlive the `VTerm`.

A screen buffer costs 36 bytes per cell. `vterm_screen_enable_altscreen()` allocates a second one at
once, and without it libvterm refuses an app's switch to the alternate screen. A resize allocates each
new buffer before freeing the old one.

## Updating

1. Set `VERSION`, `URL` and `SHA256` in `tools/fetch-libvterm.py`.
2. Re-list `src/*.c` in `CMakeLists.txt` against the new tree.
3. Drop the `-Wno-` options, rebuild, and re-justify each warning that comes back.
4. Update the table above.
