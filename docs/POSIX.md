# The Unix surface, and where espix differs

What works today, against the Unix surface people expect. **planned** means
intended but not built yet; **no** means deliberately out of scope rather than
merely missing. [Deviations](#deviations) lists where a call exists and
behaves differently; the code site carries an `ESPIX_NOT_POSIX:` marker that
`grep -rn` finds.

### Shell

| | | |
|---|---|---|
| Interactive shell over serial and SSH | **yes** | same dispatch, same output on both |
| Line editing, history, TAB completion | **yes** | history follows the user, not the connection |
| Output redirection `>` `>>` | **yes** | attached too: `>file`, `1>file`. A program has the file as its own descriptor, in the background too (`cmd > file &`) |
| Error redirection `2>` `2>>` `2>&1` | **yes** | attached or separated (`2>file`); diagnostics are their own stream, and over SSH they arrive as `CHANNEL_EXTENDED_DATA`, so the client's `2>` separates them too |
| Quoting and backslash escapes | **yes** | |
| Exit status | **yes** | `exit 3` reaches an SSH client's `$?` |
| A session's terminal, termios, `stty` | **yes** | every login has a tty (SSH, the serial console, a VNC terminal): echo, line editing and the signal keys are its line discipline's. An app's fds 0-2 are it in both builds -- `isatty`, `tcgetattr`/`tcsetattr`, `cfmakeraw`, `TIOCGWINSZ`, and `poll`/`select` that wait for a key; an exec without a pty gives a pipe. `stty` shows and sets it |
| Background jobs `&` | **yes** | `&`, `$!`, `jobs`/`fg`/`bg`/`wait`, Ctrl-Z stops the foreground app into a job; a job that reads the terminal stops on SIGTTIN (EIO if it ignores or blocks it), over SSH, on the serial console and in a VNC terminal; a job still dies at logout by design |
| Pipes <code>&#124;</code> | **yes** | builtins only; one StreamBuffer per pipe, and a writer fails once its reader is done (`cat f \| head -1`) |
| Input redirection `<` | **yes** | attached or separated (`<file`); a builtin that reads stdin uses it |
| Environment variables, `env`, `export`, `unset` | **yes** | a per-session table; `PATH` is consulted when running a program, `env` runs one with its environment changed, and an app gets `getenv`, `setenv`, `unsetenv` and `putenv`. `TERM` is the SSH client's own, as sshd passes it on, else `xterm-256color` (`dumb` without escape sequences) |
| Globbing `*` | **planned** | |
| `#!` scripts | **yes** | from the shell, `exec` and a service: Linux's rules for the interpreter's one argument, the script's path and a script behind a script. The process has the script's name, `/proc/<pid>/exe` its interpreter |
| Control flow in the shell | **planned** | BusyBox's `sh` has it today ([ROADMAP](ROADMAP.md#shell-and-services)) |

### Processes

| | | |
|---|---|---|
| Run a cross-compiled native app by name | **yes** | `/bin` search, argv, exit status |
| `ps`, `top` | **yes** | live CPU and memory, per core |
| Stop a running command — Ctrl-C, `kill` | **yes** | a command is a process like an app; Ctrl-C is SIGINT to the foreground job's group; `kill` asks, then insists, unless the program catches or ignores it. A user signals only their own processes |
| See what a program asks the kernel for, `strace` | **yes**, POSIX apps on both | each system call with its arguments, before it runs, and its result: `strace [-fT] [-o file] <program>`, `-f` for its children too and `-T` for the time each takes. A child that is one of the kernel's own commands makes none. A set-id program a user traces keeps the user's rights, as on Linux |
| Process tree — `$$`, `$!`, `getppid`, `getpgrp`, `getsid`, `kill -<pgid>`, `killpg` | **yes** | a shell is a process and its apps' parent; each job is its own group |
| Signals and handlers — `signal()`, `kill -9`, `-STOP`/`-CONT` | **yes** | Linux's numbers, with `sigaction`'s mask and flags, `sigsuspend`, `sigwait` and `pthread_sigmask`, and `sigqueue`'s and `pthread_kill`'s real-time ones in order, 128 waiting at most; an M-mode app takes them when it calls in, under one mask per process, and a U-mode app (S31) at any instruction, with per-thread masks. A caught signal ends a blocking call with `EINTR` unless it has `SA_RESTART` |
| `kill -l`, `ps` showing `T` for stopped | **yes** | |
| A crashing app not taking the system down | **yes** | a fault ends the app with 128 + its signal, or runs its handler, in both modes and on both targets; what it wrote before the fault, a lock it held in the kernel and a blown stack are not undone ([Crashes](ARCHITECTURE.md#crashes)) |
| `sed` | **planned** | |
| Apps using the filesystem | **yes** | `fopen`, `opendir`, `stat`, `chmod`, `dup`, `dup2`; `stat` reports the same mode and owner `ls -l` shows. A POSIX app has a descriptor table of its own, so `dup2` onto its stdin replaces it as on Linux |
| Per-process working directory | **yes** | an app's `chdir()` does not move the shell that ran it |
| `mmap`, `munmap`, `mprotect`, `msync`, `madvise`, `mincore` | **yes** for POSIX apps | U-mode apps: anonymous and file mappings, private or shared, top-down above the heap; a shared file's pages are the same ones in every process that maps it, and `read()` and `write()` see them; a `malloc` of 128 KiB or more is a mapping ([USER-MODE.md](USER-MODE.md#mappings)). S3 apps: a block of the app's memory, or one all share for a shared file, no `MAP_FIXED`, unmapped whole ([USER-MODE.md](USER-MODE.md#the-s3-posix-apps-without-an-mmu)) |
| `/dev/shm`, `shm_open`, `shm_unlink`, `memfd_create` | **yes** for POSIX apps | files in memory on `/run`, which `/dev/shm` leads into: gone with a reboot, and their pages are what a mapping shares. A hole takes no memory, and an eighth of the PSRAM is left to programs (`ENOSPC`). A `memfd` goes to another process over a Unix socket; it cannot be sealed |
| Threads' locks — mutexes of every type, condition variables, read-write locks, barriers, spinlocks, `sem_init`, `sem_open` | **yes** for POSIX apps | between processes too, in any memory a mapping shares (`PTHREAD_PROCESS_SHARED`), and robust: a mutex whose owner has died goes to the next with `EOWNERDEAD`. Each lock is one word, so nothing is allocated. No `PTHREAD_PRIO_INHERIT` |
| `fork()`, `vfork()`, the `exec` family, `wait`/`waitpid` | **yes**, POSIX apps on both, but `fork` ENOSYS on S3 as on a Linux without an MMU | U-mode apps: `fork` on copy-on-write, `vfork` lending the parent's memory until the child's `exec` or end, `exec` in place keeping the pid and the descriptors not marked close-on-exec, and Linux's wait statuses; `posix_spawn`, `system`, `popen` and `daemon` on top ([USER-MODE.md](USER-MODE.md#processes-fork-vfork-exec-wait)). S3 apps: `vfork`'s child runs on the parent's task, `exec` reloads on the process's own, and `posix_spawn`, `system` and `popen` work over them ([USER-MODE.md](USER-MODE.md#the-s3-posix-apps-without-an-mmu)) |
| The kernel's commands in `/bin` | **yes**, on both | `mount`, `ping`, `service`, `sshd` and the rest are programs to any other: a script, a ported shell, `execve`. Nothing is stored: an entry lists as 0 bytes, as `/proc`'s files do, reads as a line of help, and cannot be removed. A file of the same name is used instead, and removing it brings the kernel's back; `type` says which it is. Each answers `--help` |
| `pipe`, `pipe2` for apps | **yes**, POSIX apps (`espix-cc`) on both | a kernel pipe of 4 KB between two descriptors, blocking until data, room or the other end's close, with EPIPE and SIGPIPE; `PIPE_BUF` is 512 |
| `setsid`, `setpgid`, `getpgid`, `umask` | **yes**, POSIX apps on both | `setsid` leaves the shell's session, its streams becoming the terminal's own, so a daemon outlives the login that started it |
| MMU-backed process isolation | **no** on S3, **yes** on S31 | a U-mode app has its own address space, and its fault ends only it; see [ARCHITECTURE](ARCHITECTURE.md#one-address-space-unless-the-chip-has-an-mmu) |
| setuid / setgid / sticky | **yes** | all three consulted; setuid is a guardrail on S3 and a boundary on S31 |
| `reboot`, `poweroff` | **yes** | one sequence for both: the services stop in order ([SERVICES.md](SERVICES.md)), every other process is SIGTERM'd and waited for — with no forced kill, because a task deleted while holding a lock is how a clean stop becomes a corrupt volume — every volume is flushed and unmounted, and then the reset. `poweroff` is deep sleep with a 10-minute timer, because the chip cannot cut its own power; both are root only |
| `shutdown(8)`, `wall`, a scheduled shutdown | **no** | `poweroff [minutes]` is the whole surface. Nothing broadcasts, and no protocol is told: an NFS hard mount just waits for the server to come back — [NFS](NFS.md#limits) |

### Filesystem

| | | |
|---|---|---|
| LittleFS mounted as the real `/` | **yes** | survives reboot and firmware reflash |
| `ls` `cd` `pwd` `cat` `cp` `mv` `ln` `readlink` `rm` `rmdir` `mkdir` `touch` `chmod` `df` | **yes** | |
| `ls -1adhiltr` | **yes** | sorted by name, or by mtime with `-t`; `-d` describes an entry instead of listing it; `-R` is not implemented |
| Inode numbers | **partial** | ext4's own; LittleFS and FAT have none, so a file's is made from its path: it tells two files apart, and a rename changes it |
| Per-session working directory | **yes** | your `cd` is not someone else's |
| File timestamps | **yes** | `ls -l` and `sftp ls -l` show mtime; files from the flashed image have none; a FAT volume reports the time it stores — two-second resolution, no access time — and an NFS client's SETATTR sets a file's time |
| `/proc` and `/sys` | **yes** | Linux's formats where Linux has the file: `stat`, `loadavg`, `meminfo`, `cpuinfo`, `uptime`, `version`, `mounts`, `filesystems`, `net/` (`dev`, `route`, `arp`, `if_inet6`, `tcp`, `udp`, their `6`, `unix`), and per process (and `self`) `stat`, `statm`, `status`, `comm`, `cmdline`, an `exe` link, `fd/` for the process's own user and `task/<tid>/`; `/sys/devices/system/cpu/` and a thermal zone. Generated on read from one snapshot shared for 200 ms, and stored nowhere |
| `mount`, `umount`, `mount(2)`, `umount2(2)` | **yes**, for USB volumes | FAT, exFAT and ext, reached through espix's own VFS so the permission check applies. By Linux's rules and errors, except that the mount point's owner may mount too, always `nosuid`. `ro`, `rw`, `nosuid`, `noexec`, `uid=`, `gid=`, `umask=`, `fmask=`, `dmask=` and `remount`, also of `/`. No bind mounts, and nothing on a volume is ever formatted — [USB-HOST](USB-HOST.md#mounting) |
| `/etc/fstab` | **yes** | applied on attach and undone on removal: the device column takes a name, a wildcard, or an identity from `blkid` (`LABEL=`, `UUID=`, `PARTUUID=`); the owner column — or `uid=`/`gid=` in the Linux-style options column, which also takes `noauto` and `ro` — becomes the volume's owner, and an entry naming none mounts as `esp` — [USB-HOST](USB-HOST.md) |
| `lsblk`, `blkid` | **yes** | USB storage is enumerated, identified and its partition table read — including the filesystems espix has no driver for, and disks with no partition table at all (a superfloppy's own volume is named). **Four device slots**, which is what a hub needs; two FAT volumes at once — [USB-HOST](USB-HOST.md) |
| Mode bits, `chmod` | **yes** | all twelve, octal or symbolic; `ls -l` and `sftp ls -l` show the same thing; `open` and `mkdir` apply their mode through the process's umask, `022` unless it sets another, so `cp` keeps a program runnable and a private file private |
| An executable bit | **yes** | enforced — `chmod -x` stops a program running. A new binary is executable without anyone setting it |
| Read and write bits enforced | **yes** | in espix's root VFS, so builtins, loaded apps and SFTP are all checked the same way |
| File locks — `fcntl` (`F_SETLK`, `F_SETLKW`, `F_GETLK`, `F_OFD_*`), `flock`, `lockf` | **yes** for POSIX apps on both | Linux's rules, on every filesystem: ranges that split and merge, dropped when the process closes any descriptor of the file, `EDEADLK`; `flock`'s apart from them. Advisory, and among apps: SMB and NFS clients neither see nor take them |
| `chown`, `chgrp`, owner and group | **yes** | stored per file, plus a rule so an unstamped rootfs still answers |
| setuid, setgid, sticky | **yes** | each consulted; `/tmp` is `1777` and sticky is what makes that safe |
| Symbolic links, `ln -s`, `readlink` | **yes** | on `/` and on ext, by Linux's rules, 40 in a path at most; not on FAT. In a shared folder such as `/tmp` another user's link is not followed (`fs.protected_symlinks`). SFTP and NFS clients see and make them; SMB follows them, but not out of the share |
| Hard links, `ln` | **yes** on ext and `/run` | by Linux's rules, with another user's file only if it is one to read and write (`fs.protected_hardlinks`). `EPERM` on LittleFS and FAT, as on Linux's vfat: a file there is its directory entry. SFTP, NFS and SMB clients make them too |
| Named pipes, `mkfifo`, `mknod` | **yes** | on `/`, `/run` and ext, by Linux's rules; not on FAT. In espix's shell the command waits for the other end, not the shell. A server that opens one, SFTP or SMB, is refused rather than left waiting. NFS clients make them for themselves. No device can be made |

### Networking

| | | |
|---|---|---|
| WiFi station, DHCP lease, default route | **yes** | `wlan0`, reconnects on boot |
| `ip`, `ifconfig`, `route`, `ping` | **yes** | `ping` resolves names, and exits 1 when nothing answers |
| Raw sockets | **yes** | root's to open, as `CAP_NET_RAW` is |
| SSH server | **yes** | by password or key, with new session keys whenever the client asks — [read this first](ARCHITECTURE.md#the-ssh-server) |
| `scp` / `sftp` | **yes** | SFTP subsystem, permission-checked like the shell; starts in your home |
| NFSv3 server | **yes** | the stick is a mount on a Linux or macOS client: the portmapper, mountd, nfsd and statd, an export writable unless it says `ro`, and an enforced squash that governs access rather than ownership — [NFS](NFS.md) |
| Ethernet | **yes** on S31 | `eth0` over RGMII, DHCP and the Ethernet-first route; the S3 has no wired peripheral |
| USB-NCM | **yes** | device role only: `usb0`, plug into a computer and it is an Ethernet adapter, `ssh esp@192.168.7.1` with no WiFi at all — [USB-NETWORKING](USB-NETWORKING.md) |
| USB host (storage) | **yes** | the OTG port's default role: a stick attaches on its own, `lsblk`/`blkid` report it, `mount sda1 /mnt` mounts its FAT volume, `lsusb` lists everything including hubs, `usbscan`/`usbprobe` claim by hand. Four device slots, for a hub; two FAT volumes at once, bounded by `CONFIG_FATFS_VOLUME_COUNT` — [USB-HOST](USB-HOST.md) |
| Apps on sockets — `socket` to `shutdown`, `poll`, `select`, `getaddrinfo` | **yes** | lwIP's, with Linux's options, flags and addresses. `select` and `poll` take any descriptor, and a handler ends them with EINTR; a signal that does nothing leaves them waiting, and a stop parks them. A U-mode app's (S31) blocking socket calls are cut short the same way, restarted under `SA_RESTART`, and a send to a gone peer raises SIGPIPE |
| Unix sockets — `socketpair`, named and abstract ones, `SO_PEERCRED`, `SCM_RIGHTS` | **yes** | streams, datagrams and `SOCK_SEQPACKET`, by Linux's rules, but for out-of-band data. A program passes another its files, pipes, sockets, directories and terminal. A name is a file on `/` or on ext, and needs write permission to connect to; not on FAT |
| `getifaddrs`, `if_nametoindex`, the `SIOCGIF…` ioctls, `NETLINK_ROUTE` sockets | **yes** | the interfaces by the names `ip` prints, with their addresses, MTU, hardware address, flags and counts, IPv4's routes and neighbours; with `/proc/net`, enough for BusyBox's `ip`, `ifconfig`, `route`, `arp` and `netstat -p`. They show: a request to change something is EPERM for a user, and EOPNOTSUPP for root but for an interface a program is. Traffic is counted for all but `lo` and `wg0`, in 32 bits |
| A program as a network interface — `/dev/net/tun` | **yes** | `TUNSETIFF` with `IFF_TUN \| IFF_NO_PI`, root's to do: packets, no Ethernet (TAP) and no header before them. `SIOCSIFADDR`, `SIOCSIFNETMASK`, `SIOCSIFDSTADDR`, `SIOCSIFMTU` and `SIOCSIFFLAGS` set it up, for IPv4. Four tunnels at once, `wg0` among them. Not persistent: it goes with its last descriptor |
| `syslog` | **yes** | sends to `/dev/log`, where the kernel puts it in the log `dmesg` reads; a `syslogd` that takes the name over gets it instead |
| Raw lwIP / `netconn` for the SSH transport | **planned** | BSD sockets today, deliberately: apps get the same API. Cut calls before changing API — one `send()` per packet instead of three was worth 1.7× |
| WiFi access point, NAT, bridging, DHCP for clients | **yes** | `wlan1` beside the station, or a bridge `br0` of it and Ethernet; no firewall yet — [ROUTING](ROUTING.md) |
| IPv6 | **yes** | a link-local address on every interface, `ip -6`, `ping -6` and AAAA names; Thread's border router does NAT64 — [THREAD](THREAD.md) |
| SMB server | **yes** | SMB 2.0.2 to 3.1.1, one share, for Windows, macOS, Linux and Android — [USING](USING.md#sharing-files-with-smb) |
| WireGuard | **yes**, as a server | `wg0`, clients added by name and set up by a QR code — [USING](USING.md#a-vpn-server) |
| mDNS | **yes** | `<hostname>.local` and the services that run — [USING](USING.md#names-on-the-network) |
| Time of day, over NTP | **yes** | `date`, `timedatectl`; server from DHCP option 42, else `pool.ntp.org` |

### Users

| | | |
|---|---|---|
| Password authentication | **yes** | PBKDF2-SHA256, per-user salt, in `/etc/shadow`, root's alone; `/etc/passwd` and `/etc/group` are Linux's format and anyone's to read |
| `passwd`, `whoami`, `id` | **yes** | `passwd` refuses to change another account's, unless root |
| More than one account | **yes** | `useradd` allocates a free uid; 8 accounts and 12 groups |
| uid/gid and file ownership | **yes** | stored per file on the rootfs, plus a rule so an unstamped rootfs still answers; a volume that keeps none — FAT — reports the owner it was mounted as |
| Enforced read/write/execute | **yes** | in espix's VFS, for builtins and loaded apps alike |
| `chown`, `chgrp` | **yes** | changing an owner is root's, as in chown(2) |
| `sudo`, `sudo -u <user>` | **yes** | gated by `/etc/sudoers`, which takes names or `%group`; from a script or a ported shell it becomes the command, with `HOME`, `USER` and `SUDO_USER` set as sudo(8) does; does not re-prompt, see below |
| `su` | **no** | `sudo` covers the need, and `su` wants the password prompt espix cannot give |
| Groups with members | **yes** | `/etc/group`, supplementary membership, and the group triad actually checked |
| Changing a process's credentials | **yes** | `setuid`, `setgid`, `setgroups`, `initgroups` and `getgrouplist`, by Linux's rules; no saved ids, so root's drop is for good and there is no `seteuid` or `setresuid` |
| Capabilities | **partial** | `capget` says uid 0 holds every capability and anyone else none; there is no `capset` |
| `useradd`, `userdel`, `usermod` | **yes** | `-r` for a service account: locked, low uid, no home |
| `groupadd`, `groupdel`, `groups` | **yes** | |
| A root for an app, `confine <dir>` | **yes** | it cannot *name* a path outside, which is the question permissions never ask; [Landlock](ROADMAP.md#processes) is to replace the command |
| Restricting what an app may call | **partial** | the ELF loader's export table is one, but it is fixed rather than per-app |
| An editor | **yes** | `nano` (also `edit`), a builtin |

Those two rows were one row saying "per-app capabilities", which conflated a
*filesystem view* with a *subset of what an app may call*. They are different
things, and only the first is done.

**Why a root, when the app already runs as its own user?** Because users answer
"may uid X open path P" and never stop P being named. The mode rule here hands
out `0755` directories and `0644` files, so a service account can walk the whole
tree and read all of it bar what someone remembered to lock — and the two things
nobody had remembered were `/etc/wifi.conf`, holding the WiFi PSK, and the SSH
host private key, both world-readable until this landed. Discretionary
permissions start out open and are closed by exception; a root is the other
default, where nothing is reachable but what was handed over. It also survives
getting the uid wrong, and it is per *app* rather than per *user*, which two
services sharing an account cannot otherwise be.

It restricts rather than chroots: paths stay globally absolute, so the app sees
`/srv/www/db` and not `/db`. A real chroot needs bind mounts to be worth
anything — a jail with no `/bin`, no `/etc` and no `/tmp` is not somewhere a
program runs — and mounts are still on the roadmap. The binary is read before
the confinement starts, exactly as `execve` does it, so it may live outside.

Worth being clear about what any of this can buy on a chip with no MMU: an app
shares the address space with the kernel, so filesystem permissions and a root
alike are a guardrail against mistakes rather than a sandbox around hostile
code. The real boundary is the ELF loader's export table — an app can only call
what espix publishes to it. Permissions make that boundary usable; they do not
replace it. The same caveat applies to setuid, which is implemented because the
S31 makes it a real boundary rather than because it is one on the S3.

Root follows the model Debian uses: the account exists but is locked, so nothing
can log in as it, and `sudo` is how you reach it. `sudo passwd root` gives
it a password if you want one, and `passwd -l root` takes it away again.
`/etc/sudoers` is seeded with `%sudo`, so membership of that group is what
grants it — the arrangement Debian ships, where RHEL would say `%wheel`.

Services get their own identity rather than running as whoever started them:
`useradd -r www` makes a locked account with a low uid and no home, and
`sudo -u www /bin/httpd &` runs the app as it. Add `confine` and it gets its own
view of the filesystem as well — `sudo -u www confine /srv/www /bin/httpd &` is
an account that owns nothing else and a process that can see nothing else. No
service manager is involved — that is the whole mechanism.

**`sudo` does not ask for your password.** espix cannot read input without
echoing it — the same limitation that makes `passwd` take the password as an
argument — so a prompt would print the thing it was protecting. The session is
already authenticated, and sudo(8)'s timestamp caching means a real one often
does not re-ask either, but an unattended terminal is a way in that Linux would
have closed. It is the first thing to fix when the reentrant line editor lands.

### Deviations

Where a POSIX call exists and answers differently, through espix's VFS, with
the layer a fix would belong to.

| surface | espix today | what would change it |
|---|---|---|
| `stat().st_blksize`, `.st_blocks` | at least 4 KB; blocks from the size, where the filesystem reports none | a real value from the filesystem |
| `select()` on a file descriptor in IDF's VFS | `ENOSYS` | a select in the VFS, or owning the syscalls (below) |
| `/dev/<disk>` opened as a file | `EOPNOTSUPP`: a name, not a stream | raw block I/O as a feature of its own |
| `chmod`/`chown` on FAT | refused: nowhere to store it | nothing: the volume's `uid=`, `gid=` and `umask=` options decide |
| a file descriptor's number | espix's own key (128 up), not the lower filesystem's | deliberate: a descriptor is opaque |
| `.` and `..` in a listing | absent, though `..` resolves in a path | the VFS could synthesise them |

**Owning the syscalls** is the fix several rows share: libc's entry points
answered by espix with a descriptor table of its own, permissions at one entry,
and no prefix matching. Sockets are the obstacle, since lwIP's live in IDF's
table, so it starts with a mapping between espix's descriptors and IDF's
socket ones. It is worth doing once device files need real reads and writes,
sockets must share a `select()` with files, or mounts become per process.
Shadowing IDF's `vfs` component with a patched copy is the alternative, at the
price of re-merging ~58 KB of core code at every IDF upgrade.

### Syscalls

<!-- syscalls.py: begin -->
125 calls take Linux's rv32 numbers, with Linux's arguments, values and structures; 17 are espix's own, from 2048. Generated by `tools/syscalls.py --write` from `components/espix_proc/include/espix_syscall.h`.

| call | number | Linux's | arguments |
|---|---|---|---|
| `getcwd` | 17 | the same | (buf, size): the length with its NUL |
| `dup` | 23 | the same | (fd) |
| `dup3` | 24 | the same | (fd, newfd, O_CLOEXEC or 0) |
| `fcntl` | 25 | `fcntl64` | (fd, cmd, arg, or struct espix_flock * for a lock) |
| `ioctl` | 29 | the same | (fd, request, arg): a socket's FIONBIO and FIONREAD, an interface's SIOCGIF ones on any socket, and a terminal's |
| `flock` | 32 | the same | (fd, LOCK_*) |
| `mknodat` | 33 | the same | (dirfd or AT_FDCWD, path, mode, dev): a file, a named pipe or a socket's name |
| `mkdirat` | 34 | the same | (dirfd or AT_FDCWD, path, mode) |
| `unlinkat` | 35 | the same | (dirfd or AT_FDCWD, path, AT_REMOVEDIR or 0) |
| `symlinkat` | 36 | the same | (target, dirfd or AT_FDCWD, path) |
| `linkat` | 37 | the same | (dirfd, path, dirfd, new path, AT_SYMLINK_FOLLOW or 0) |
| `umount2` | 39 | the same | (path, MNT_FORCE \| MNT_DETACH \| UMOUNT_NOFOLLOW): EBUSY whatever they say while a file is open |
| `mount` | 40 | the same | (device, path, filesystem, MS_*, options): a USB volume; root's, or the directory's owner's |
| `statfs` | 43 | `statfs64` | (path, sizeof(struct espix_statfs), struct espix_statfs *) |
| `fstatfs` | 44 | `fstatfs64` | (fd, sizeof(struct espix_statfs), struct espix_statfs *) |
| `truncate` | 45 | `truncate64` | (path, len_lo, len_hi) |
| `ftruncate` | 46 | `ftruncate64` | (fd, len_lo, len_hi) |
| `faccessat` | 48 | the same | (dirfd or AT_FDCWD, path, R_OK \| W_OK \| X_OK or 0) |
| `chdir` | 49 | the same | (path) |
| `fchdir` | 50 | the same | (fd of a directory) |
| `fchmod` | 52 | the same | (fd, mode) |
| `fchmodat` | 53 | the same | (dirfd or AT_FDCWD, path, mode) |
| `fchownat` | 54 | the same | (dirfd or AT_FDCWD, path, uid or -1, gid or -1, flags): root's, or a group the owner holds |
| `fchown` | 55 | the same | (fd, uid or -1, gid or -1) |
| `openat` | 56 | the same | (dirfd or AT_FDCWD, path, flags, mode) |
| `close` | 57 | the same | (fd) |
| `pipe2` | 59 | the same | (int fds[2], O_NONBLOCK \| O_CLOEXEC) |
| `getdents64` | 61 | the same | (fd, buf, len): struct espix_dirent records |
| `llseek` | 62 | the same | (fd, off_hi, off_lo, uint64_t *pos, whence) |
| `read` | 63 | the same | (fd, buf, len) |
| `write` | 64 | the same | (fd, buf, len) |
| `readv` | 65 | the same | (fd, const struct espix_iovec *, count) |
| `writev` | 66 | the same | (fd, const struct espix_iovec *, count) |
| `pread` | 67 | `pread64` | (fd, buf, len, off_lo, off_hi) |
| `pwrite` | 68 | `pwrite64` | (fd, buf, len, off_lo, off_hi) |
| `readlinkat` | 78 | the same | (dirfd or AT_FDCWD, path, buf, len): the target's length, no NUL |
| `sync` | 81 | the same | (): every open file's filesystem, and every ext volume's cache, flushed |
| `fsync` | 82 | the same | (fd) |
| `capget` | 90 | the same | (cap_user_header_t, cap_user_data_t): uid 0 holds every capability |
| `exit` | 93 | the same | (status): the calling thread; its tid word is zeroed and woken |
| `exit_group` | 94 | the same | (status): the process |
| `waitid` | 95 | the same | (P_ALL, P_PID or P_PGID, id, siginfo_t * or 0, WEXITED \| WNOHANG \| WSTOPPED \| WNOWAIT, 0) |
| `set_tid_address` | 96 | the same | (word): the caller's tid; the word is zeroed and woken when it ends |
| `set_robust_list` | 99 | the same | (struct espix_robust_list *, 12): the caller's locks to give up when it ends |
| `get_robust_list` | 100 | the same | (0 or the caller's tid, uint32_t *head, uint32_t *len) |
| `getitimer` | 102 | the same | (which, struct espix_itimerval *) |
| `setitimer` | 103 | the same | (which, const struct espix_itimerval *, old) |
| `sched_setparam` | 118 | the same | (tid, const int *priority) |
| `sched_setscheduler` | 119 | the same | (tid, policy, const int *priority): 1..10 under SCHED_FIFO or SCHED_RR, above the process's own for root; SCHED_OTHER with 0 puts it back |
| `sched_getscheduler` | 120 | the same | (tid): SCHED_RR, which every thread is under |
| `sched_getparam` | 121 | the same | (tid, int *priority) |
| `sched_getaffinity` | 123 | the same | (tid, len, uint32_t *mask): both cores |
| `sched_yield` | 124 | the same | () |
| `sched_get_priority_max` | 125 | the same | (policy) |
| `sched_get_priority_min` | 126 | the same | (policy) |
| `kill` | 129 | the same | (pid, sig) |
| `tkill` | 130 | the same | (tid, sig): the calling thread, or a process by its pid |
| `tgkill` | 131 | the same | (pid, tid, sig): as tkill |
| `sigaltstack` | 132 | the same | (const struct espix_sigstack *set, *old): the calling thread's |
| `rt_sigsuspend` | 133 | the same | (const uint64_t *mask, 8): -EINTR once a handler is due |
| `rt_sigaction` | 134 | the same | (sig, const struct espix_sigaction *, old, 8) |
| `rt_sigprocmask` | 135 | the same | (how, const uint64_t *set, uint64_t *old, 8): the thread's |
| `rt_sigpending` | 136 | the same | (uint64_t *, 8): pending and blocked |
| `rt_sigqueueinfo` | 138 | the same | (pid, sig, const siginfo_t *): si_code, below 0, and si_value; who sends it the kernel says |
| `rt_sigreturn` | 139 | the same | (): what a handler's return does; its frame is at sp |
| `setgid` | 144 | the same | (gid): root's to change; anyone may name their own |
| `setuid` | 146 | the same | (uid): root's to change, for good; anyone may name their own |
| `times` | 153 | the same | (uint32_t tms[4] or 0): ticks of 1/100 s since boot |
| `setpgid` | 154 | the same | (pid, pgid) |
| `getpgid` | 155 | the same | (pid) |
| `getsid` | 156 | the same | (pid) |
| `setsid` | 157 | the same | (): the new session's id |
| `getgroups` | 158 | the same | (size, uint32_t *list): the count; size 0 only counts |
| `setgroups` | 159 | the same | (size, const uint32_t *list): root only |
| `uname` | 160 | the same | (struct espix_utsname *): Linux's struct new_utsname |
| `umask` | 166 | the same | (mask): the old one |
| `prctl` | 167 | the same | (PR_SET_NAME or PR_GET_NAME, char[16]): the process's name, whichever thread asks |
| `getcpu` | 168 | the same | (uint32_t *cpu or 0, uint32_t *node or 0) |
| `getpid` | 172 | the same | () |
| `getppid` | 173 | the same | () |
| `getuid` | 174 | the same | () |
| `geteuid` | 175 | the same | () |
| `getgid` | 176 | the same | () |
| `getegid` | 177 | the same | () |
| `gettid` | 178 | the same | () |
| `sysinfo` | 179 | the same | (struct espix_sysinfo *): the memory apps are given, in mem_unit bytes |
| `socket` | 198 | the same | (domain, type \| SOCK_NONBLOCK \| SOCK_CLOEXEC, protocol) |
| `socketpair` | 199 | the same | (AF_UNIX, type \| SOCK_NONBLOCK \| SOCK_CLOEXEC, 0, int fds[2]) |
| `bind` | 200 | the same | (fd, addr, len) |
| `listen` | 201 | the same | (fd, backlog) |
| `accept` | 202 | the same | (fd, addr or 0, socklen_t *len) |
| `connect` | 203 | the same | (fd, addr, len) |
| `getsockname` | 204 | the same | (fd, addr, socklen_t *len) |
| `getpeername` | 205 | the same | (fd, addr, socklen_t *len) |
| `sendto` | 206 | the same | (fd, buf, len, flags, to or 0, tolen) |
| `recvfrom` | 207 | the same | (fd, buf, len, flags, from or 0, socklen_t *fromlen) |
| `setsockopt` | 208 | the same | (fd, level, name, val, len) |
| `getsockopt` | 209 | the same | (fd, level, name, val, socklen_t *len) |
| `shutdown` | 210 | the same | (fd, how) |
| `sendmsg` | 211 | the same | (fd, const struct espix_msghdr *, flags) |
| `recvmsg` | 212 | the same | (fd, struct espix_msghdr *, flags) |
| `brk` | 214 | the same | (addr): the break, moved there if it could be |
| `munmap` | 215 | the same | (addr, len) |
| `clone` | 220 | the same | (flags, stack or 0, uint32_t *ptid, tls, uint32_t *ctid): fork, vfork or a thread; the child returns 0 |
| `execve` | 221 | the same | (path, argv, envp): returns only with an error |
| `mmap` | 222 | `mmap2` | (addr, len, prot, flags, fd, offset in pages) |
| `mprotect` | 226 | the same | (addr, len, prot) |
| `msync` | 227 | the same | (addr, len, flags) |
| `mincore` | 232 | the same | (addr, len, uint8_t *vec): 1 a page resident |
| `madvise` | 233 | the same | (addr, len, advice) |
| `accept4` | 242 | the same | (fd, addr or 0, socklen_t *len, SOCK_* flags) |
| `riscv_flush_icache` | 259 | the same | (start, end, flags): machine code written there can be run; a RISC-V app with an MMU only |
| `prlimit64` | 261 | the same | (0 or the caller's pid, resource, const uint64_t[2] or 0, uint64_t[2] or 0): read; none can be raised or lowered yet |
| `renameat2` | 276 | the same | (dirfd or AT_FDCWD, from, dirfd or AT_FDCWD, to, RENAME_NOREPLACE or 0) |
| `getrandom` | 278 | the same | (buf, len, flags) |
| `memfd_create` | 279 | the same | (name, MFD_*): a file in memory without a name; it cannot be sealed |
| `statx` | 291 | the same | (dirfd or AT_FDCWD, path, flags, mask, struct espix_statx *): AT_EMPTY_PATH with an empty path for dirfd's file |
| `clock_gettime` | 403 | `clock_gettime64` | (clock, struct espix_timespec *) |
| `clock_settime` | 404 | `clock_settime64` | (CLOCK_REALTIME, const struct espix_timespec *): root's |
| `clock_nanosleep` | 407 | `clock_nanosleep_time64` | (clock, TIMER_ABSTIME or 0, const struct espix_timespec *, rem or 0) |
| `utimensat` | 412 | `utimensat_time64` | (dirfd or AT_FDCWD, path or 0 for dirfd's file, const struct espix_timespec[2] or 0, flags) |
| `pselect6` | 413 | `pselect6_time64` | (n, uint32_t *read, *write, *except, const struct espix_timespec * or 0, const uint32_t {mask, 8} * or 0) |
| `ppoll` | 414 | `ppoll_time64` | (struct pollfd *, nfds, const struct espix_timespec * or 0, const uint64_t *mask or 0, 8) |
| `rt_sigtimedwait` | 421 | `rt_sigtimedwait_time64` | (const uint64_t *set, siginfo_t * or 0, const struct espix_timespec * or 0, 8): the signal |
| `futex` | 422 | `futex_time64` | (uaddr, op, val, const struct espix_timespec *, uaddr2): wait, wake or requeue |
| `getaddrinfo` | 2048 | espix's own | (node, service, hints, out, max): a count, -errno, or -ESPIX_EAI_* |
| `vfork` | 2054 | espix's own | (0 or a resume point): an app's without an MMU, around libespix's setjmp; with one, vfork is clone |
| `gfx_open` | 2055 | espix's own | (full_w, full_h): the screen's handle; 0,0 keeps its size |
| `gfx_window` | 2056 | espix's own | (title or 0, w, h, flags): a handle, \| ESPIX_SYS_GFX_WINDOWED for a window rather than the screen |
| `gfx_close` | 2057 | espix's own | (gfx) |
| `gfx_surface` | 2058 | espix's own | (w, h, struct espix_gfx_fb *, gfx): a handle; 0,0 is gfx's size |
| `gfx_surface_fmt` | 2059 | espix's own | (w, h, fb, gfx, espix_fmt_t): gfx_surface in a format, or -EINVAL |
| `gfx_free` | 2060 | espix's own | (handle): its pixels are unmapped |
| `gfx_present` | 2061 | espix's own | (gfx, surface, x, y, w, h): w 0 scales it to fill the screen |
| `gfx_attach` | 2062 | espix's own | (gfx, surface, x, y, w, h): the window shows the surface; w 0 for all of it |
| `gfx_hints` | 2064 | espix's own | (gfx, min_w, min_h, max_w, max_h): the window's size limits, 0 for none |
| `audio_open` | 2065 | espix's own | (const struct espix_audio_fmt *): a handle |
| `audio_write` | 2066 | espix's own | (handle, buf, len): bytes taken, blocking while the ring is full |
| `audio_ctl` | 2067 | espix's own | (handle, ESPIX_AUDIO_*, arg) |
| `audio_close` | 2068 | espix's own | (handle): what is queued plays out |
| `gfx_events` | 2069 | espix's own | (gfx): a descriptor to poll and read struct espix_input from; it closes with gfx |
| `gfx_draw` | 2070 | espix's own | (surface, const struct espix_gfx_op *, n): how many of them the drawing hardware did, from the first on |
<!-- syscalls.py: end -->
