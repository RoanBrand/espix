# MicroPython on espix

[MicroPython](https://micropython.org) 1.29.0, its Unix port: Python 3 scripts and a prompt, in one program of
250 KB (300 KB on the S3). MIT. `sudo pkg install micropython` on a board installs it. It is an optional app (`manual`),
built only when named:

    tools/build-apps.sh micropython        # apps/micropython/build-<target>/micropython.staged

Then copy it to the board and give it Python's names:

    sudo mv micropython.staged /bin/micropython
    sudo ln -s micropython /bin/python3
    sudo ln -s python3 /bin/python

A script that begins with `#!/usr/bin/env python3` then runs as it does on Linux, from the shell, from another program or
from a service's `ExecStart=`. Modules of your own are found beside the script and in `~/.micropython/lib`.

## Next to CPython

The language is Python 3.4 with most of what came later: `async`, f-strings, `:=`, big integers, generators, exceptions,
classes. A script that keeps to that and to the modules below needs no change. One difference to know: `range()`
takes numbers up to 2³¹.

| | |
|---|---|
| built in | `asyncio`, `json`, `re`, `os`, `sys`, `time`, `socket`, `select`, `struct`, `hashlib`, `binascii`, `random`, `math`, `collections`, `io`, `errno`, `deflate`, `heapq`, `platform`, `termios`, `_thread` (S31) |
| not built in, but in [micropython-lib](https://github.com/micropython/micropython-lib) | `argparse`, `datetime`, `logging`, `pathlib`, `unittest`, `tarfile`, `urllib` and more, one or a few `.py` files each, copied to `~/.micropython/lib` |
| not there | `pip` and what it installs, `subprocess` (`os.system()` is), `threading`, `ssl`, C extensions such as NumPy |

`@micropython.native` and `@micropython.viper` compile a function to the S31's machine code.

It is quick to start and small, which is where it differs most from CPython on the same chip, as
[Espressif measured that on Linux](https://developer.espressif.com/blog/2026/12/linux-on-esp32-s31/):

| on the S31 | MicroPython on espix | CPython 3.12 on Linux |
|---|---|---|
| `import json, re`, print, and end | 0.15 s | 3.3 s |
| `sum(i*i for i in range(200000))` | 3.9 s | 3.9 s |
| memory, to begin with | 1 MB | 5 to 6 MB with a large import set |

## What is ours

`build.sh` fetches the pinned release (`fetch-micropython.sh`) and builds it with `tools/espix-cc`, unpatched. `variant/`
holds what differs from upstream's standard build:

- no `btree`, `ffi`, FAT or littlefs modules, since the files are the system's;
- one thread runs Python at a time, as in CPython;
- on the S3 no threads, because a signal there cannot be sent to one thread, which the garbage collector does.

## How far it gets

Upstream's own tests, run on the boards and judged by its `run-tests.py`, but for those of the prompt:

- **S31**: 993 of 995 pass, and 980 of 982 with each script compiled to machine code (`--emit native`).
- **S3**: 906 of 908.

The two left, `string_format_modulo` and `select_poll_fd`, are compared with what CPython prints on the computer, and the
one used for this (3.15 on macOS) stops half-way through both.
