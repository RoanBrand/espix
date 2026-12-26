# Changelog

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
