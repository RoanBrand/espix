#!/usr/bin/env python3
"""
Check the app ABI at build time: every name an app may resolve, and every entry
that can never be reached.

An app resolves its undefined symbols against tables compiled into the firmware,
so a name is usable only if it is *in the loaded image* and *published before
anything else answers for it*. Two things are checked, and they fail in opposite
directions:

  * a name elf_loader promises but the image does not define -- the app fails to
    load with "undefined symbol", on a device. Caused by
    CONFIG_ELF_LOADER_LIBC_SYMBOLS / _ESPIDF_SYMBOLS being off, or by an
    elf_loader version that dropped a name.

  * an entry espix publishes that something searched earlier already answers --
    it resolves, so nothing looks wrong, and espix's entry is dead weight that
    reads as a promise.

**The resolution order is the whole check**, and it is one list:

  1. espix's symbol resolver  (abi_resolver.c, before everything)
  2. elf_loader's own libc table, then its IDF table  (esp_elf_symbol.c)
  3. espix's registered tables, earliest-registered first
  4. dlmod  (off)

So an espix *table* entry for a name the loader answers is dead, while an espix
*resolver* entry for the same name is exactly the point of the resolver. Three
entries were dead in the tree before this compared the lists; two more were
found by the version that also reads ABI_SYM and the written-out tables.

Reading the linked ELF costs the image nothing, and it proves the thing that
actually matters, which a _Static_assert cannot: naming a function in an
assertion proves only that the header declares it.

Run by the build, after the link; safe to run by hand.

`--app <app>` checks one S3 app instead: every name it needs is libc.so's, the
kernel's, or a library's it names (DT_NEEDED), so it loads (tools/build-apps.sh
runs it on each).
"""

import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SOURCE = REPO / "managed_components/espressif__elf_loader/src/esp_elf_symbol.c"
PROC = REPO / "components/espix_proc/proc.c"
APP_CMAKE = REPO / "cmake/espix-app.cmake"
LIBESPIX = REPO / "user/libespix"

# The two ways a name reaches an app. Separate because their places in the
# resolution order differ, which is what decides whether an entry is live.
RESOLVER = "resolver"
REGISTERED = "registered"


def die(msg):
    print(f"check-abi: {msg}", file=sys.stderr)
    sys.exit(1)


def strip_comments(text):
    """Comments removed; everything else, string literals included, kept.

    Both halves matter. A comment that *mentions* an export is not one, and
    counting it could fail the build for a name the loader answers for. The names inside
    ABI_SYM("...") and { "name", &sym } *are* string literals, so they have to
    survive -- which is also why this is a scanner rather than a regex: a "//"
    inside a string is not a comment.

    Removed characters become spaces, newlines excepted, so every offset and
    line number below still points at the line it came from.
    """
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]

        if c in ('"', "'"):
            quote = c
            out.append(c)
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    out.append(text[i])
                    out.append(text[i + 1])
                    i += 2
                    continue
                out.append(text[i])
                if text[i] == quote:
                    i += 1
                    break
                if text[i] == "\n":
                    # Unterminated literal: do not swallow the rest of the file.
                    i += 1
                    break
                i += 1
            continue

        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue

        if c == "/" and i + 1 < n and text[i + 1] == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
            continue

        out.append(c)
        i += 1

    return "".join(out)


def table_names(text, var, include_conditional=False):
    """The names one table of elf_loader's source exports.

    Read table by table rather than whole-file because espix can take over one
    table at a time: CONFIG_ELF_LOADER_LIBC_SYMBOLS and _ESPIDF_SYMBOLS decide
    which is still walked, and only a table that is still on can shadow an espix
    entry or promise a name. Both ESP_ELFSYM_EXPORT() and the written-out
    {"name", &name} entries are read.

    The libc table's conditional block chooses between newlib's own ABI names and
    picolibc wrappers. The duplicate check wants both spellings, since either can
    shadow; the absorbed-name check wants only the unconditional names, because
    which spelling is live depends on the libc the firmware was built with.
    Nested #if is tracked rather than ignored so a future one cannot hide names.
    """
    code = strip_comments(text)
    try:
        start = code.index(var + "[]")
    except ValueError:
        die(f"{var} not found in {SOURCE}; the table moved or was renamed")
    body = code[start:code.index("};", start)]

    names = []
    depth = 0
    for line in body.splitlines():
        stripped = line.strip()
        if re.match(r"#\s*(if|ifdef|ifndef)", stripped):
            depth += 1
            continue
        if re.match(r"#\s*endif", stripped):
            depth = max(0, depth - 1)
            continue
        if depth > 0 and not include_conditional:
            continue

        m = re.match(r"ESP_ELFSYM_EXPORT\((\w+)\)", stripped)
        if m is None:
            m = re.match(r'\{\s*"([A-Za-z_]\w*)"', stripped)
        if m:
            names.append(m.group(1))

    return names


def read_config(elf):
    """The CONFIG_ELF_LOADER_* options that are on, or None if there is no header.

    The build writes config/sdkconfig.h beside the ELF, and check-abi has to know
    whether elf_loader's own tables are still walked: with one off, an espix entry
    for a name it answered is live rather than dead, and that name becomes
    espix's to publish. A missing header reads as "assume on", which is the
    conservative direction -- it reports duplicates rather than letting a dropped
    name through.
    """
    hdr = elf.parent / "config" / "sdkconfig.h"
    if not hdr.is_file():
        return None

    on = set()
    for line in hdr.read_text(encoding="utf-8").splitlines():
        m = re.match(r"#define (CONFIG_ELF_LOADER_\w+) 1$", line.strip())
        if m:
            on.add(m.group(1))
    return on


def libespix_names():
    """Functions libespix defines: an app links libespix, so these bind inside it."""
    names = set()
    head = re.compile(r"^[A-Za-z_][\w \*]*?\b([A-Za-z_]\w*)\s*\(")
    for path in sorted(LIBESPIX.glob("*.c")):
        for line in strip_comments(path.read_text(encoding="utf-8")).splitlines():
            m = head.match(line)
            body = "{" in line or line.rstrip().endswith(")")
            if m and body and not line.startswith(("static", "return", "if", "for", "while", "switch")):
                names.add(m.group(1))
    return names


def unabsorbed(option, names, found):
    """Names a switched-off loader table answered for that espix does not publish.

    Turning a table off is only safe if espix now answers for every name in it;
    otherwise an app that used one fails to load with "undefined symbol", which is
    the device-side failure this build-time check exists to preempt.
    """
    answered = libespix_names()
    missing = [name for name in names if name not in found and name not in answered]
    if not missing:
        return None
    return (f"{option} is off, so espix is the only definition -- but it does not\n"
            "  publish these names, and an app that reached them through the loader\n"
            "  now fails to load. Publish each one, or leave the table on:\n"
            + "\n".join(f"    {name}" for name in missing))


def elf_symbols(nm, elf):
    """Every symbol the ELF defines. Undefined ones are left out on purpose: 'U'
    is the failure this is looking for, not evidence against it."""
    try:
        out = subprocess.run([nm, str(elf)], capture_output=True, text=True,
                             check=True)
    except FileNotFoundError:
        die(f"{nm} does not exist; pass --nm from the toolchain")
    except subprocess.CalledProcessError as exc:
        die(f"{nm} failed on {elf}: {exc.stderr.strip()}")

    syms = set()
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) < 2 or parts[0] in ("U", "u", "w", "v"):
            continue
        syms.add(parts[-1])

    return syms


def abi_sources():
    return (sorted(REPO.glob("components/*/abi*.c"))
            + sorted(REPO.glob("components/*/abi*.cpp")))


def module_of(relpath):
    """The registration token for an abi file: abi_cxx.cpp -> cxx."""
    stem = Path(relpath).stem
    return stem[len("abi_"):] if stem.startswith("abi_") else ""


def registration_order():
    """The order espix registers its ABI modules in, as tokens.

    Read from proc.c rather than written down here, because the two must not be
    able to disagree: this order is what decides which of two entries for one
    name is the live one. espix_net registers from its own init, after all of
    these, so it is not in this list and sorts last.
    """
    if not PROC.is_file():
        return []
    return re.findall(r"espix_proc_abi_(\w+)_register\s*\(\s*\)",
                      strip_comments(PROC.read_text(encoding="utf-8")))


def strip_cmake_comments(text):
    """CMake comments run from # to end of line, and a # inside a quoted path is
    not a thing in this tree."""
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def app_projects():
    """Every IDF project in the tree that builds an app; a POSIX app's off_t is espix-cc's."""
    return [p for p in sorted(REPO.glob("apps/*/CMakeLists.txt")) + sorted(REPO.glob("tests/*/CMakeLists.txt"))
            if "project.cmake" in p.read_text(encoding="utf-8")]


def apps_without_agreement():
    """App projects that do not include cmake/espix-app.cmake.

    An app that does not is compiled with a 32-bit off_t while the kernel has
    64, so stat() writes a struct stat past the end of the app's buffer -- and
    neither side can see it. The app never reads the header that asserts the
    width, and the kernel cannot know what the caller thinks struct stat is. So
    the check lives here, in the build everyone runs, rather than in the apps:
    an app author is not supposed to have to know about off_t at all.
    """
    pattern = re.compile(r'include\s*\(\s*"[^"]*espix-app\.cmake"\s*\)')
    missing = []
    for path in app_projects():
        if not path.is_file():
            continue
        if not pattern.search(strip_cmake_comments(path.read_text(encoding="utf-8"))):
            missing.append(str(path.relative_to(REPO)))
    return missing


# The three ways a name is written into a table. ESP_ELFSYM_EXPORT and the
# written-out entries are the *same* mechanism -- both are tables handed to
# esp_elf_register_symbol() -- and are grouped so a name in two of them is seen
# as the duplicate it is.
PUB_ESP = re.compile(r"ESP_ELFSYM_EXPORT\((\w+)\)")
PUB_RESOLVER = re.compile(r'ABI_SYM\(\s*"([^"]+)"')
PUB_EXPLICIT = re.compile(
    r'^\s*\{\s*"([A-Za-z_]\w*)",\s*(?:\(const void \*\)|\(void \*\)|reinterpret_cast|$)')


def publications():
    """Every name espix publishes: name -> [(kind, "file:line"), ...]."""
    found = {}
    for path in abi_sources():
        rel = path.relative_to(REPO)
        code = strip_comments(path.read_text(encoding="utf-8"))
        for lineno, line in enumerate(code.splitlines(), 1):
            for kind, pattern in ((RESOLVER, PUB_RESOLVER),
                                  (REGISTERED, PUB_ESP),
                                  (REGISTERED, PUB_EXPLICIT)):
                for m in pattern.finditer(line):
                    found.setdefault(m.group(1), []).append(
                        (kind, f"{rel}:{lineno}"))
    return found


def rank(where, order):
    """Sort key: how early this entry is searched. Lower is earlier."""
    module = module_of(where.split(":")[0])
    return order.index(module) if module in order else len(order)


def dead_entries(found, below, order):
    """Entries that can never be reached, each with the entry that beats it.

    The chain below is the resolution order written out for one name: resolver
    entries first, then elf_loader's own tables, then espix's registered tables.
    Anything after the winner is dead, and the reason says which rule did it --
    because the fix differs: a shadowed table entry is deleted, while a name
    that was *meant* to override belongs in the resolver instead.
    """
    dead = []

    for name, entries in sorted(found.items()):
        resolvers = sorted((w for k, w in entries if k == RESOLVER),
                           key=lambda w: rank(w, order))
        tables = sorted((w for k, w in entries if k == REGISTERED),
                        key=lambda w: rank(w, order))

        if resolvers:
            live = resolvers[0]
            for where in resolvers[1:]:
                dead.append((name, where, live,
                             "an earlier resolver entry"))
            for where in tables:
                dead.append((name, where, live,
                             "the resolver is searched before every table"))
        elif name in below:
            for where in tables:
                dead.append((name, where, "elf_loader's own table",
                             "it is searched before espix's tables"))
        elif tables:
            live = tables[0]
            for where in tables[1:]:
                dead.append((name, where, live, "an earlier-registered table wins"))

    return dead


LIBC_SO_C = REPO / "components/espix_proc/libc_so.c"
PUB_NAMED = re.compile(r'ESP_ELFSYM_EXPORT_NAMED\(\s*"([^"]+)"')
TOOLCHAIN = {"esp32s3": ("xtensa-esp-elf", "xtensa-esp-elf-readelf")}


def dyn_symbols(readelf, elf, defined):
    """An ELF's dynamic names: those it defines, or those it needs (weak ones need nothing)."""
    try:
        out = subprocess.run([readelf, "--dyn-syms", "-W", str(elf)], capture_output=True,
                             text=True, check=True).stdout
    except (FileNotFoundError, subprocess.CalledProcessError) as exc:
        die(f"{readelf} failed on {elf}: {exc}")
    names = set()
    for line in out.splitlines():
        p = line.split()                    # Num: Value Size Type Bind Vis Ndx Name
        if len(p) < 8 or not p[0].endswith(":"):
            continue
        if defined and p[6] != "UND":
            names.add(p[7].split("@")[0])
        elif not defined and p[6] == "UND" and p[4] != "WEAK":
            names.add(p[7].split("@")[0])
    return names


def needed(readelf, elf):
    """The libraries an ELF names (DT_NEEDED)."""
    out = subprocess.run([readelf, "-d", str(elf)], capture_output=True, text=True).stdout
    return re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", out)


def soname(readelf, elf):
    out = subprocess.run([readelf, "-d", str(elf)], capture_output=True, text=True).stdout
    m = re.search(r"\(SONAME\)\s+Library soname: \[([^\]]+)\]", out)
    return m.group(1) if m else None


def check_app(app, target):
    """An app without an MMU resolves at load: each name it needs must be libc.so's, the kernel's or its libraries'."""
    triple, readelf_name = TOOLCHAIN[target]
    found = sorted(Path.home().glob(f".espressif/tools/{triple}/*/{triple}/bin/{readelf_name}"))
    readelf = shutil.which(readelf_name) or (str(found[-1]) if found else readelf_name)
    libc_so = REPO / f"build-libc-{target}/split/libc.so"
    if not libc_so.is_file():
        die(f"{libc_so} does not exist; tools/build-libc.sh {target} makes it")

    answered = set(publications()) | dyn_symbols(readelf, libc_so, True)
    hooks = strip_comments(LIBC_SO_C.read_text(encoding="utf-8"))
    answered |= set(PUB_ESP.findall(hooks)) | set(PUB_NAMED.findall(hooks))
    on = read_config(REPO / f"build-{target}/espix.elf")
    source = SOURCE.read_text(encoding="utf-8") if SOURCE.is_file() else ""
    for var, option in (("g_esp_libc_elfsyms", "CONFIG_ELF_LOADER_LIBC_SYMBOLS"),
                        ("g_esp_espidf_elfsyms", "CONFIG_ELF_LOADER_ESPIDF_SYMBOLS")):
        if source and (on is None or option in on):
            answered |= set(table_names(source, var, True))

    libs = {soname(readelf, so): so for so in REPO.glob(f"build-*-{target}/*.so") if so != libc_so}
    for name in needed(readelf, app):
        if name != "libc.so":
            if name not in libs:
                die(f"{app} needs {name}, which no build-*-{target}/ holds")
            answered |= dyn_symbols(readelf, libs[name], True)

    missing = sorted(dyn_symbols(readelf, app, False) - answered)
    if missing:
        die(f"{app} needs names that neither libc.so nor the kernel answers, so it fails to\n"
            "  load with 'undefined symbol':\n    " + "\n    ".join(missing)
            + "\n  A libgcc helper belongs in components/espix_proc/libc_so.c's table.")
    return 0


def main():
    argv = sys.argv[1:]
    elf = nm = None

    if "--app" in argv:
        i = argv.index("--app")
        target = argv[argv.index("--target") + 1] if "--target" in argv else "esp32s3"
        if i + 1 >= len(argv) or target not in TOOLCHAIN:
            die("usage: check-abi.py --app <app> [--target esp32s3]")
        return check_app(Path(argv[i + 1]), target)

    if "--elf" in argv:
        i = argv.index("--elf")
        elf = Path(argv[i + 1]) if i + 1 < len(argv) else None
    if "--nm" in argv:
        i = argv.index("--nm")
        nm = argv[i + 1] if i + 1 < len(argv) else None

    if elf is None or nm is None:
        die("usage: check-abi.py --elf <espix.elf> --nm <nm>")
    if not elf.is_file():
        die(f"{elf} does not exist")
    if not SOURCE.is_file():
        die(f"{SOURCE} does not exist; has the component moved?")

    source = SOURCE.read_text(encoding="utf-8")
    problems = []

    order = registration_order()
    if not order:
        die(f"no ABI registrations found in {PROC}; it moved or changed shape")

    found = publications()

    on = read_config(elf)
    if on is None:
        libc_on = idf_on = True
    else:
        libc_on = "CONFIG_ELF_LOADER_LIBC_SYMBOLS" in on
        idf_on = "CONFIG_ELF_LOADER_ESPIDF_SYMBOLS" in on

    libc_names = table_names(source, "g_esp_libc_elfsyms")
    idf_names = table_names(source, "g_esp_espidf_elfsyms")

    below = set()
    if libc_on:
        below |= set(table_names(source, "g_esp_libc_elfsyms", True))
    if idf_on:
        below |= set(table_names(source, "g_esp_espidf_elfsyms", True))

    dead = dead_entries(found, below, order)
    if dead:
        problems.append(
            "published by espix but unreachable, because something earlier in the\n"
            "  resolution order already answers for the name. Each line is the dead\n"
            "  entry, then what beats it. Drop the dead one -- or, if it was meant to\n"
            "  override, move it to the resolver (abi_resolver.c):\n"
            + "\n".join(f"    {name:<24} {where}\n      {live} wins -- {why}"
                         for name, where, live, why in dead)
        )

    if not APP_CMAKE.is_file():
        die(f"{APP_CMAKE} does not exist; has the app boilerplate moved?")

    missing_apps = apps_without_agreement()
    if missing_apps:
        problems.append(
            "app projects that do not include cmake/espix-app.cmake, so they are\n"
            "  compiled with a 32-bit off_t while the kernel has 64 -- struct stat then\n"
            "  crosses the boundary wrong, and nothing else can catch it:\n    "
            + "\n    ".join(missing_apps)
            + "\n  Add the one line to each:\n"
            + '    include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/espix-app.cmake")'
        )

    if not libc_names and not idf_names:
        die(f"no exports found in {SOURCE}; the file moved or changed shape")

    # libc's names are not checked: every app carries its own libc (libc.so and
    # libc-app.a), so the kernel answers only for IDF's.
    if not idf_on:
        gap = unabsorbed("CONFIG_ELF_LOADER_ESPIDF_SYMBOLS", idf_names, found)
        if gap:
            problems.append(gap)

    promised = (libc_names if libc_on else []) + (idf_names if idf_on else [])
    if promised:
        have = elf_symbols(nm, elf)
        missing = [name for name in promised if name not in have]
        if missing:
            problems.append(
                "published to apps but not in the image, so an app calling one fails to\n"
                "  load with 'undefined symbol':\n    "
                + "\n    ".join(missing)
                + "\n  Check CONFIG_ELF_LOADER_LIBC_SYMBOLS / _ESPIDF_SYMBOLS, and the\n"
                "  elf_loader pin in main/idf_component.yml."
            )

    if problems:
        die("\n".join(problems))

    published = sum(len(entries) for entries in found.values())
    if promised:
        layer = f"{len(promised)} names promised a layer below are in the image;"
    else:
        layer = "elf_loader's own tables are off, so espix is the only definition;"
    print(f"check-abi: {layer}"
          f" {len(found)} names published by espix in {published} entries across"
          f" {len(abi_sources())} files, none of them shadowed;"
          f" and all {len(app_projects())} app projects agree about off_t")
    return 0


if __name__ == "__main__":
    sys.exit(main())
