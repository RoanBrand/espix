# Go programs for espix

[TinyGo](https://tinygo.org) compiles Go for small machines. It runs on your computer, not on the board: a Go program
is built there and copied over, an app like any other. For the S31.

    apps/tinygo/tinygo.sh build -o hello ./hello      # Go 1.24 or later has to be installed
    tools/espix-cc --strip hello hello.staged
    scp hello.staged esp@<host>:hello
    ssh esp@<host> ./hello

`tinygo.sh` takes tinygo's own commands and flags. The first run fetches TinyGo's release (170 MB) into `third_party/`.
`tools/build-apps.sh tinygo` builds `hello/`.

## Next to standard Go

The language is all there, with goroutines on both cores, channels, `defer`, `recover` and generics, and so is most of
the standard library: `fmt`, `os`, `os/exec`, `os/signal`, `net`, `net/http`, `encoding/json`, `time`, `sync`.

- **Smaller**: hello with `fmt` is 100 KB and a web server 500 KB, where standard Go starts at 1.4 MB, and has no
  32-bit RISC-V at all.
- **A goroutine is a thread**, so there can be about a hundred, not a hundred thousand. `GOMAXPROCS` changes nothing.
- **No `syscall.Syscall`** in a program of yours, nor packages that use it, such as `golang.org/x/sys/unix`.
- **No cgo** with espix's own headers yet, and `net` listens on a port you name, not on `:0`.

## How fast

The same work in three languages on the S31:

| | C | Go | MicroPython |
|---|---|---|---|
| `fib(32)`, recursive | 426 ms | 429 ms | |
| `fib(24)`, recursive | 9 ms | 9 ms | 1,040 ms |
| primes to 200,000, a sieve | 70 ms | 76 ms | 1,948 ms |
| 20,000 changes to a map with text keys, then JSON | | 208 ms | 2,059 ms |

A program starts in about 80 ms.

## How far it gets

- **TinyGo's own test programs**: 77 of 87 print what they should. The others need WebAssembly, a third core, link flags
  that `tinygo.sh` does not pass, or many thousands of goroutines.
- **Go's own tests of its standard library**: 141 of 205 packages pass whole. Most of the others stop at a limit of the
  board: the memory, about a hundred threads, or the 90 seconds each was given.
- A program's heap grows to half of the memory at most, so that others still start.

## What is ours

Go's library has the kernel's call numbers, flags and structures in it, a set for each processor, and none for 32-bit
RISC-V. TinyGo compiles for such a chip as if for 32-bit ARM, and its compiler refuses the calls. So `tinygo.sh` makes
copies of the two source trees in which

- package `syscall` calls C instead of the kernel (`syscall_espix.go`), and `syscall.c` turns ARM's numbers, flags and
  32-bit times into libc's calls;
- the runtime finds the registers in a RISC-V signal frame (`tinygo.patch`), so a nil pointer is a panic;

and writes a target description for `tinygo -target`. TinyGo's own release does the rest.
