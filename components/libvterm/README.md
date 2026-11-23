# libvterm

Paul Evans' VT220/xterm terminal emulator library, MIT licence (`LICENSE`), the one neovim uses.
The desktop's terminal window drives it at the screen layer.

| | |
|---|---|
| Version | 0.3.3 |
| Source | https://launchpad.net/libvterm/trunk/v0.3/+download/libvterm-0.3.3.tar.gz |
| sha256 | `09156f43dd2128bd347cbeebe50d9a571d32c64e0cf18d211197946aff7226e0` |

The tree is not committed. `tools/fetch-libvterm.py` downloads the tarball at configure time, checks
the sha256, unpacks it into the gitignored `external/libvterm` and applies espix's three patches; this
component compiles its `src/*.c`. The tarball ships the generated `src/encoding/*.inc`, so there is no
perl step.

## Patches

Plain diffs in `tools/`, each written to go upstream as it is:

- `libvterm-screen-ring.patch`: each screen buffer's rows are a ring, so a scroll of the whole screen
  turns an offset instead of moving every cell, a row at a time, for every line printed. A 500-line
  `cat` in the desktop's terminal went from 4.4 s to 1.1 s on the S3 and from 1.0 s to 0.8 s on the
  S31. Partial scrolls still move rows; `resize()` puts the rows back in order first, reflow
  included. It adds `t/71screen_ring.test`.
- `libvterm-cell-chars.patch`: `VTERM_MAX_CHARS_PER_CELL` may be set by the build. This component sets
  it to 2 -- a character and one combining mark -- for every user of `vterm.h`.
- `libvterm-sb-pop-width.patch`: a resize asks for the lines it pulls back from scrollback at its new
  width, not its old one, so widening no longer cuts a line pushed while the screen was wider to the
  narrower width. It adds `t/72screen_sb_pop_width.test`.

Both terminals turn on libvterm's reflow (`vterm_screen_enable_reflow()`), so a width change
rewraps lines rather than cutting them.

The test suite runs on the host without libtool, from `external/libvterm`:

    cc -std=c99 -Iinclude -DVTERM_MAX_CHARS_PER_CELL=2 -o /tmp/harness src/*.c t/harness.c
    for t in t/*.test; do perl t/run-test.pl -e /tmp/harness $t || echo "FAIL $t"; done

43 pass. `10state_putglyph` and `61screen_unicode` fail, and should: they write more combining marks
to a cell than the two it keeps.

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

A screen buffer costs 20 bytes per cell here (36 with libvterm's six code points a cell).
`vterm_screen_enable_altscreen()` allocates a second one at once, and without it libvterm refuses an app's switch to the alternate screen. A resize allocates each
new buffer before freeing the old one.

## Updating

1. Set `VERSION`, `URL` and `SHA256` in `tools/fetch-libvterm.py`.
2. Re-make the patches against the new tree (or drop the ones upstream took), and run the test suite.
3. Re-list `src/*.c` in `CMakeLists.txt` against the new tree.
4. Drop the `-Wno-` options, rebuild, and re-justify each warning that comes back.
5. Update the table above.
