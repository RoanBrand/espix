# Changelog

## 0.5.1

- **Updates** can give a board a larger kernel slot over the network. Boards first flashed with 0.4 or older reach every later release by way of this one.
- **Files**: symbolic and hard links, named pipes, files in memory (`/run`, `/dev/shm`), and locks between processes. SFTP, NFS and SMB know links too.
- **Programs** get Unix sockets, shared memory, `mount()`, `syslog()`, queued signals and `sigwait()`, and `malloc()` is three times as fast on the S31.
- **Tools**: `strace`, `printf` and `sync`; with `/proc/net` and netlink, BusyBox's `ip`, `ifconfig` and `netstat` work, and so do its shells.
- **Stability (S31)**: a program started again just as its last copy ends no longer runs on memory that was given away, which could stop it or the board.
- **Copying**: a program copied with `scp` can be run at once, and `cp` and `mv` take a folder as the target.
- **Passwords**: a new board lets nobody in over the network until its console has set one (`passwd esp`). VNC always asks for a password now, each board's own: `sudo vnc password` shows it, or changes it.
- **Safety**: a user signals only their own programs, and what a user mounts runs nothing as root.
- **SSH** renews its keys when the client asks, so long sessions and large copies go on.
- **Fixes**: pictures fill their window on the S31, programs killed on the S3 give their memory back, a parent learns how every child ended, an update that was cut short leaves nothing behind in `/boot`, and a spinlock of `atomic_flag` holds in S3 programs: build those again.

## 0.5.0

- **Apps** use Linux's own system calls and share one libc. Programs built for 0.4 must be rebuilt.
- **S31 apps** each have their own memory, with `fork`, `mmap`, threads and signals as on Linux.
- **Desktop** rebuilt on LVGL: app windows, a terminal, a file browser, music and video players.
- **New ports**: SDL2, htop, mosquitto, SQLite, BusyBox and LVGL apps.
- **File sharing** over SMB, for Windows, macOS, Linux and Android.
- **Services** use systemd's unit files and `systemctl`.
- **Accounts**: SSH keys, and passwords in `/etc/shadow`.
- **Network**: IPv6 on every interface, and a Thread border router for the S31 as a build of its own.
- **Storage**: ext4 disks survive crashes and pulled sticks, and files can be locked.
- **Memory**: the S31's kernel runs from flash, which leaves more PSRAM for apps.
- **Updates**: `upgrade` brings the programs, libraries and loader too, not only the kernel.
- ESP-IDF 6.1.1, with picolibc.
