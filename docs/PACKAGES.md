# Packages

Programs by their name, from [espix-packages](https://github.com/RoanBrand/espix-packages) or any other source:

```
$ sudo pkg update                       # fetch the list of what there is
$ pkg search python
micropython          1.29.0-1         Python 3 scripts and a prompt, as python3
$ sudo pkg install micropython
```

| | |
|---|---|
| `sudo pkg update` | fetch every source's index, and check its signature |
| `pkg search [text]`, `pkg info <name>` | what there is, and what one needs |
| `sudo pkg install <name>...` | with what it needs; also a file: `sudo pkg install ./hello.deb` |
| `sudo pkg upgrade [name...]` | newer versions of these, or of all that is installed |
| `sudo pkg remove <name>...` | unless another package needs it |
| `pkg list`, `pkg files <name>` | what is installed, and what it brought |

`install --replace` takes over files that are there and no package's, such as a program copied there by hand. `-y` answers
every question with yes.

[`upgrade`](OTA.md) is something else: it brings a new espix, with the programs that are part of it.

[The recipes' README](https://github.com/RoanBrand/espix-packages#adding-a-program) says how to add a program.

## What it does with your files

- **Settings**, which is everything a package has in `/etc`, stay as you changed them. The new version's is put beside yours, as
  `<name>.new`. One you deleted stays deleted, and one you changed stays when the package goes.
- **A file that no package brought** is never overwritten: `pkg` stops, and `--replace` takes it over.
- **A service** is installed but not started; `pkg` says how to. An upgrade restarts it if it runs, and removing the package stops it.
- **A power cut** leaves the old version or the new one. New files wait beside the old as `.pkgnew`, and take their places together.
  What a cut left is finished, or undone, when the board starts or by the next `pkg` command.
- **Scripts** of a package run as root, as on Debian. One from a signed source runs without a question; a file's are shown first.

## Sources

`/etc/pkg/sources` has one on each line: a name, an address, and the key its index is signed with. Without the file there is
one source, espix-packages, whose key espix has.

```
# an address of your own, and a folder on a USB stick
mine   https://example.org/espix   RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3
stick  /media/usb/packages         RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3
# a name that is switched off
espix  -
```

A source is a folder on any web server:

```
esp32s31/Packages.gz            Debian's index of this chip's packages, with the SHA-256 of each
esp32s31/Packages.gz.minisig    its signature
esp32s3/...
pool/hello_1.0-1_esp32s31.deb   the packages, where the index says they are
```

`dpkg-scanpackages` makes the index, and [minisign](https://jedisct1.github.io/minisign/) the key and the signature. The comment of the
signature has to say `timestamp:<seconds>`, as minisign's own does: an index older than the last one is refused.
[`tools/site.sh`](https://github.com/RoanBrand/espix-packages/blob/main/tools/site.sh) does all of it.

## The format

A package is a Debian `.deb`, made with `dpkg-deb -Zgzip`. Versions are ordered as Debian orders them. `Depends`, `Conflicts`, `Provides`
and `Essential` mean what they mean there. `Recommends`, triggers and `dpkg-divert` do not exist, and gzip is the only compression.

`Architecture` is the chip, `esp32s3` or `esp32s31`, or `all`. What a board has is the package `espix`, which a package can need as any other:

| | |
|---|---|
| `espix (>= 0.7.0)` | a version of espix |
| `espix-abi-5` | the interface programs are built for; the recipes' build adds it |
| `psram-mb (>= 2)` | megabytes of PSRAM |
| `mmu` | `fork`, and memory of its own (S31) |

Files go below `/bin`, `/etc`, `/lib`, `/opt`, `/usr` or `/var`. A path may have 127 characters, and an index 512 KB unpacked.

## Inside

`components/espix_pkg`. `/var/lib/pkg/installed/<name>` has each package's control file, its scripts and the list of its files;
`/var/lib/pkg/new` is the one on its way in, and `/var/lib/pkg/lists` the indexes. `index.c`, `deb.c`, `source.c` and `install.c` know
nothing of the chip, so they can be tried on a computer; `make unit` tests the first. It takes 29 KB of the kernel, the signature check
included, and next to no memory while it is not used.
