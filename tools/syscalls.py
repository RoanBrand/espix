#!/usr/bin/env python3
"""espix's syscalls, against Linux's rv32 numbers.

    tools/syscalls.py --check    fail if a call in the Linux list is not Linux's number, one of
                                 espix's own is below ESPIX_SYS_OWN, two share a number, or
                                 docs/POSIX.md's table is not this list (the build runs it)
    tools/syscalls.py --write    rewrite docs/POSIX.md's table and user/include/sys/syscall.h from the list

The list is components/espix_proc/include/espix_syscall.h: a call Linux has with the
same arguments and meaning takes Linux's number, named in its comment where Linux's
name differs ("Linux's mmap2"); the rest are espix's own, from 2048.
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HEADER = REPO / "components/espix_proc/include/espix_syscall.h"
DOC = REPO / "docs/POSIX.md"
SYSCALL_H = REPO / "user/include/sys/syscall.h"
BEGIN, END = "<!-- syscalls.py: begin -->", "<!-- syscalls.py: end -->"

# Linux's asm-generic numbers for rv32 (scripts/syscall.tbl), for the calls espix has:
# rv32 has only the time64 calls, and passes a 64-bit offset as a register pair.
RV32 = {
    "statfs64": 43, "fstatfs64": 44, "faccessat": 48, "readv": 65, "writev": 66, "sched_getaffinity": 123,
    "sendmsg": 211, "recvmsg": 212, "riscv_flush_icache": 259, "prlimit64": 261,
    "getcwd": 17, "dup": 23, "dup3": 24, "fcntl64": 25, "ioctl": 29, "flock": 32, "mknodat": 33, "mkdirat": 34, "unlinkat": 35, "symlinkat": 36, "linkat": 37, "umount2": 39, "mount": 40,
    "truncate64": 45, "ftruncate64": 46, "chdir": 49, "fchdir": 50, "fchmod": 52, "fchmodat": 53, "fchownat": 54,
    "fchown": 55, "openat": 56, "close": 57, "pipe2": 59, "getdents64": 61, "llseek": 62, "read": 63,
    "write": 64, "pread64": 67, "pwrite64": 68, "readlinkat": 78, "sync": 81, "fsync": 82, "capget": 90,
    "exit": 93, "exit_group": 94, "waitid": 95, "set_tid_address": 96, "set_robust_list": 99, "get_robust_list": 100, "getitimer": 102, "setitimer": 103,
    "sched_setparam": 118, "sched_setscheduler": 119, "sched_getscheduler": 120, "sched_getparam": 121,
    "sched_yield": 124, "sched_get_priority_max": 125, "sched_get_priority_min": 126, "kill": 129,
    "tkill": 130, "tgkill": 131, "rt_sigsuspend": 133, "rt_sigaction": 134, "rt_sigprocmask": 135,
    "rt_sigpending": 136, "rt_sigqueueinfo": 138, "rt_sigtimedwait_time64": 421, "rt_sigreturn": 139, "sigaltstack": 132, "times": 153, "setgid": 144, "setuid": 146, "setpgid": 154, "getpgid": 155,
    "getsid": 156, "setsid": 157, "getgroups": 158, "setgroups": 159, "uname": 160, "umask": 166, "prctl": 167,
    "getcpu": 168, "getpid": 172, "getppid": 173, "getuid": 174, "geteuid": 175, "getgid": 176,
    "getegid": 177, "gettid": 178, "sysinfo": 179, "socket": 198, "socketpair": 199, "bind": 200, "listen": 201, "accept": 202, "pselect6_time64": 413, "connect": 203,
    "getsockname": 204, "getpeername": 205, "sendto": 206, "recvfrom": 207, "setsockopt": 208,
    "getsockopt": 209, "shutdown": 210, "brk": 214, "munmap": 215, "clone": 220, "execve": 221, "mmap2": 222,
    "mprotect": 226, "msync": 227, "mincore": 232, "madvise": 233, "accept4": 242, "renameat2": 276,
    "getrandom": 278, "memfd_create": 279, "statx": 291, "clock_gettime64": 403, "clock_settime64": 404,
    "clock_nanosleep_time64": 407, "utimensat_time64": 412, "ppoll_time64": 414, "futex_time64": 422,
}

# Linux calls espix does not have, named in sys/syscall.h so code that asks for one compiles; the kernel says ENOSYS.
RV32_ABSENT = {"ioprio_set": 30, "ioprio_get": 31, "capset": 91}

ENTRY = re.compile(r"X\((\w+),\s*(\w+),\s*(\d+)\)\s*/\*\s*(.*?)\s*\*/")


def lists():
    """(linux, own, own_base): each list [(name, number, linux name or None, args)]."""
    text = HEADER.read_text(encoding="utf-8")
    base = int(re.search(r"#define ESPIX_SYS_OWN (\d+)", text).group(1))

    def body(macro):
        m = re.search(r"#define %s\(X\)(.*?)(?:\n\n|\n#)" % macro, text, re.S)
        if not m:
            sys.exit(f"syscalls: no {macro} in {HEADER}")
        out = []
        for name, lname, nr, comment in ENTRY.findall(m.group(1)):
            alias = re.search(r"; Linux's (\w+)$", comment)
            args = re.sub(r"; Linux's \w+$", "", comment)
            out.append((lname, int(nr), alias.group(1) if alias else None, args))
        return out

    return body("ESPIX_SYSCALLS_LINUX"), body("ESPIX_SYSCALLS_OWN"), base


def problems(linux, own, base):
    found = []
    seen = {}
    for name, nr, alias, _ in linux + own:
        if nr in seen:
            found.append(f"{name} and {seen[nr]} are both {nr}")
        seen[nr] = name
    for name, nr, alias, _ in linux:
        want = RV32.get(alias or name)
        if want is None:
            found.append(f"{name} is in the Linux list, but rv32 has no {alias or name}")
        elif want != nr:
            found.append(f"{name} is {nr}; Linux's {alias or name} is {want}")
    for name, nr, _, _ in own:
        if nr < base:
            found.append(f"{name} is espix's own, but {nr} is below {base}")
    return found


def table(linux, own, base):
    cell = lambda t: t.replace("|", "\\|")
    rows = ["| call | number | Linux's | arguments |", "|---|---|---|---|"]
    for name, nr, alias, args in sorted(linux, key=lambda e: e[1]):
        rows.append(f"| `{name}` | {nr} | {'`' + alias + '`' if alias else 'the same'} | {cell(args)} |")
    for name, nr, _, args in sorted(own, key=lambda e: e[1]):
        rows.append(f"| `{name}` | {nr} | espix's own | {cell(args)} |")
    return "\n".join(rows)


def section(linux, own, base):
    return (f"{BEGIN}\n{len(linux)} calls take Linux's rv32 numbers, with Linux's arguments, "
            f"values and structures; {len(own)} are espix's own, from {base}. Generated by `tools/syscalls.py --write` from "
            f"`components/espix_proc/include/espix_syscall.h`.\n\n{table(linux, own, base)}\n{END}")


def header(linux):
    lines = ["/* Linux's syscall numbers, for syscall(). Generated by tools/syscalls.py from espix_syscall.h:",
             " * the calls espix answers at Linux's numbers, and a few it does not, which the kernel says ENOSYS to. */",
             "#pragma once", ""]
    for name, nr, alias, _ in sorted(linux, key=lambda e: e[1]):
        lines.append(f"#define SYS_{alias or name} {nr}")
    lines.append("")
    for name, nr in sorted(RV32_ABSENT.items(), key=lambda e: e[1]):
        lines.append(f"#define SYS_{name} {nr}")
    lines += ["", "long syscall(long number, ...);", ""]
    return "\n".join(lines)


def main():
    if len(sys.argv) != 2 or sys.argv[1] not in ("--check", "--write"):
        sys.exit(__doc__)
    linux, own, base = lists()
    found = problems(linux, own, base)
    doc = DOC.read_text(encoding="utf-8")
    want = section(linux, own, base)
    if BEGIN in doc and END in doc:
        a, b = doc.index(BEGIN), doc.index(END) + len(END)
        have, new = doc[a:b], doc[:a] + want + doc[b:]
    else:
        have, new = None, doc.rstrip("\n") + "\n\n### Syscalls\n\n" + want + "\n"
    if sys.argv[1] == "--write":
        if found:
            sys.exit("syscalls: " + "\n  ".join(found))
        DOC.write_text(new, encoding="utf-8")
        SYSCALL_H.write_text(header(linux), encoding="utf-8")
        return 0
    if have != want:
        found.append("docs/POSIX.md's table is not the list: run tools/syscalls.py --write")
    if not SYSCALL_H.is_file() or SYSCALL_H.read_text(encoding="utf-8") != header(linux):
        found.append("user/include/sys/syscall.h is not the list: run tools/syscalls.py --write")
    if found:
        sys.exit("syscalls: " + "\n  ".join(found))
    print(f"syscalls: {len(linux)} at Linux's rv32 numbers, {len(own)} espix's own from {base}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
