# Services

What runs without anybody logged in is described by unit files in systemd's
format, and `init` (pid 1, `components/espix_svc`) runs it. The commands are
systemd's too.

```bash
systemctl                               # what is running; --all for everything
systemctl status mosquitto              # one unit, how it last ended, its last log lines
sudo systemctl start mosquitto          # also stop and restart
sudo systemctl enable --now nfsd        # start it at every boot, and now
systemctl cat sshd                      # its file
systemctl list-timers                   # what runs on a schedule, and when next
sudo systemctl daemon-reload            # after editing a file
service mosquitto restart               # the short form
```

Anyone may look; only root may change anything. A unit's output goes to the
kernel log under its name (`dmesg`, or `systemctl status`).

## Where the files are

- `/lib/systemd/system` holds the kernel's own units, read-only: `sshd`, `nfsd`,
  `smbd`, `vpn`, `vnc`, `desktop`, and `autoupdate` with its timer.
- `/etc/systemd/system` holds yours. A file there with the name of one of the
  kernel's is used instead of it, so copy one across to change it.
- `/etc/systemd/system/multi-user.target.wants` has an entry for each unit that
  starts at boot, a symbolic link to it, which is all that `enable` and `disable`
  change. Every unit's is here, whichever target its `WantedBy=` names. An empty file
  there enables a unit too.

A new system enables `sshd.service`, `smbd.service` and `autoupdate.timer`. `smbd`
starts only once there is an `/etc/smbpasswd` or an `/etc/smb.conf`. An
`/etc/units` from an older espix is converted at the first boot, and kept as
`/etc/units-`.

## A service

```ini
# /etc/systemd/system/mosquitto.service
[Unit]
Description=Mosquitto MQTT broker
Wants=network-online.target
After=network-online.target

[Service]
ExecStart=/bin/mosquitto -c /etc/mosquitto.conf
DynamicUser=yes
StateDirectory=mosquitto
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

The keys mean what they mean in
[systemd.unit](https://www.freedesktop.org/software/systemd/man/latest/systemd.unit.html),
[systemd.service](https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html) and
[systemd.timer](https://www.freedesktop.org/software/systemd/man/latest/systemd.timer.html):

| Section | Keys |
|---|---|
| `[Unit]` | `Description`, `After`, `Before`, `Requires`, `Wants`, `ConditionPathExists`, `StartLimitIntervalSec`, `StartLimitBurst` |
| `[Service]` | `Type` (`simple`, `exec`, `notify`, `oneshot`), `NotifyAccess` (`main`, `all`), `ExecStartPre`, `ExecStart`, `ExecStop`, `RemainAfterExit`, `Restart`, `RestartSec`, `RestartMaxDelaySec`, `SuccessExitStatus`, `TimeoutStartSec`, `TimeoutStopSec`, `User`, `Group`, `DynamicUser`, `StateDirectory`, `RuntimeDirectory`, `WorkingDirectory`, `Environment` |
| `[Timer]` | `OnBootSec`, `OnUnitActiveSec`, `OnUnitInactiveSec`, `Unit` |
| `[Install]` | any, which makes the unit one that can be enabled |

A key espix does not have is named in the log and skipped, so a file written for
Linux usually works as it is; `Type=forking` runs as `simple`.

A `Type=notify` service is up when it says so, and what is `After=` it waits for
that: it sends `READY=1` to the socket `$NOTIFY_SOCKET` names, as
[sd_notify(3)](https://www.freedesktop.org/software/systemd/man/latest/sd_notify.html)
does. A `STATUS=` line is what `systemctl status` shows. The rest of that protocol
is read past.

`DynamicUser=yes` runs the service as a user of its own that no other has, with no
account to make first; `StateDirectory=` gives it a folder in `/var/lib` that it
may write, and `RuntimeDirectory=` one in `/run`, in memory, which is gone once the
service has stopped: the place for its Unix socket. That is the way to run anything
that needs neither root nor a login.

A command is a program, or one of the kernel's by its path in `/bin`. It is not
run by a shell: no pipes, `$VARIABLES` or `;`, though quotes work, and so do two of
systemd's prefixes: `-`, its failure does not matter, and `!`, the program starts as
root though the unit has a user, for one that gives root up itself once it has what
only root may open.

## Where it differs from systemd

- **Restarts back off by themselves.** With no `RestartSec=` the delay is one
  second and doubles up to a minute, and starts over once the service has run
  that long. Given a `RestartSec=`, it stays that, unless `RestartMaxDelaySec=`
  allows it to double further.
- **`TimeoutStopSec=` is 5 seconds**, not 90. After it a program is killed. One of
  the kernel's own commands cannot be, and is given up on.
- **`network-online.target`** is the first address on Wi-Fi or Ethernet, or 30
  seconds after boot without one. Every other target counts as reached.
- **Stopping a unit stops the processes of its session.** One that made a session
  of its own (`setsid`) is not found, as there are no cgroups.
- **Safe mode.** After a boot that crashed only sshd is started, so that one bad
  unit is not a boot loop. `coredump erase`, then `systemctl default`, start the
  rest. Without a rootfs nothing is started at all.

At a shutdown every unit stops first, in the reverse of its order and with its own
`TimeoutStopSec=`; what is left is then signalled and given 5 seconds, volumes are
unmounted, and the hardware is parked.
