# Using espix

Networks, logins, files and shares, from a board that has just been flashed.
`help` lists every command, and `<command> --help` explains one.
[PACKAGES.md](PACKAGES.md) has `pkg`, which installs programs by name,
[SERVICES.md](SERVICES.md) `systemctl`, [OTA.md](OTA.md) `upgrade`,
[USB-HOST.md](USB-HOST.md) disks, [DISPLAY.md](DISPLAY.md) the desktop and
[AUDIO.md](AUDIO.md) sound.

- [WiFi](#wifi)
- [Names on the network](#names-on-the-network)
- [Logging in](#logging-in)
- [Copying files](#copying-files)
- [Forwarding a port](#forwarding-a-port)
- [Sharing files with SMB](#sharing-files-with-smb)
- [A VPN server](#a-vpn-server)
- [Tailscale](#tailscale)
- [When `/` does not mount](#when--does-not-mount)

## WiFi

```
wifi connect <ssid> <passphrase>
```

It joins at once. Run by root it also writes `/etc/wifi.conf`, and every later
boot joins by itself. `wifi scan`, `wifi status`, `ip addr` and `route` show the
rest.

```
wifi ap start <ssid> [passphrase] [channel]
```

starts an access point, `wlan1`, beside the station. Its clients reach the
internet through the board, by NAT. The one radio serves both, on one channel.
Run by root, it is kept for later boots too. [ROUTING.md](ROUTING.md) has NAT and
bridges.

## Names on the network

The hostname comes from the board's MAC address, such as `esp32s3-cb5d74`;
`hostname <name>` changes it. mDNS announces it as `<hostname>.local`, with SSH,
SFTP and SMB while they run. `enabled=no` in `/etc/mdns.conf` turns that off.

## Logging in

The serial console is root's, without a password. The account for everything else is
`esp`. A new board has no password for it, and lets nobody in over the network until
the console has set one:

```
passwd esp
```

Then, from a computer:

```bash
ssh esp@esp32s3-cb5d74.local
```

`sudo` gives root.

To log in with a key, add its public half to `authorized_keys`:

```bash
ssh esp@esp32s3-cb5d74.local 'mkdir -p .ssh; cat >> .ssh/authorized_keys' < ~/.ssh/id_ed25519.pub
```

Ed25519, ECDSA (nistp256) and RSA keys work. The file, and the directories it is
in, must be writable by nobody else. `ssh-copy-id` needs more of a shell than
espix has.

`/etc/ssh/sshd_config` takes two of OpenSSH's settings:

| Setting | |
|---|---|
| `PasswordAuthentication no` | only keys |
| `PermitRootLogin` | how root may log in; `prohibit-password` unless set |

The board makes its host keys at the first boot, and prints their fingerprints on
the serial console to compare with what a client shows:

```
sshkey: ssh-ed25519 host key SHA256:...
```

`exit` ends an SSH session, with a status if given one. On the serial console it
starts a new session.

Keep the board's SSH port off the internet:
[the SSH server](ARCHITECTURE.md#the-ssh-server) has not been audited. From
outside, come in through [the VPN](#a-vpn-server).

## Copying files

```bash
scp hello esp@esp32s3-cb5d74.local:              # into the home directory
scp esp@esp32s3-cb5d74.local:/etc/hostname .
sftp esp@esp32s3-cb5d74.local
```

A program copied like that runs as `./hello`. `sudo mv hello /bin/` makes it a
command for everybody.

Graphical SFTP clients work too. A client starts in its home directory, and may
do what its account may do in a shell. A new file or folder has the mode of the
original, without write access for others, and without setuid, setgid and sticky.

On the board, `fetch <url> <path>` downloads over HTTP or HTTPS. It checks first
that there is room. A program can name the data it needs in
`/etc/apps/<name>.conf`, and it is fetched before the first start: Doom's levels
come that way.

## Forwarding a port

```bash
ssh -N -L 5900:127.0.0.1:5900 esp@esp32s3-cb5d74.local
```

carries the desktop's VNC over SSH. The destination can only be the board itself,
unless the firmware is built with `CONFIG_ESPIX_SSH_TCPIP_FORWARD_ANY`. `ssh -R`
and `ssh -D` are not there.

## Sharing files with SMB

```bash
sudo smbpasswd -a esp
sudo systemctl enable --now smbd
```

The share is `\\<hostname>\home`, for Windows, macOS, Linux and Android, and the
board appears by itself in Finder, in Linux file managers and in Windows'
Network folder. Phones want the share's name in the address. The SMB password is
apart from the login's, and an account's files stay its own. espix speaks SMB 2.0.2
to 3.1.1, by [libsmb2](https://github.com/sahlberg/libsmb2), without encryption.

`/etc/smb.conf` has a `key=value` to a line, read when `smbd` starts:

| Key | |
|---|---|
| `share`, `path` | the share's name (`home`) and its folder (`/home`) |
| `guest ok` | `yes` lets anybody in without a password |
| `guest account` | whose files a guest's are (`nobody`) |

To share a USB disk, set `path` to where it is mounted. For NFS, see
[NFS.md](NFS.md).

## A VPN server

espix is a WireGuard server for phones and laptops that are away from home.
Forward its UDP port, 51820, on the router, then:

```bash
sudo vpn setup          # asks for the public name or address, and the rest
sudo systemctl enable --now vpn
sudo vpn add phone      # a new client
sudo vpn qr phone       # its settings, to scan with the WireGuard app
```

`vpn add <name> <access>` decides what the client sends through the tunnel: `all`,
`home` (the LAN), `clients` (one another) or `espix` (only the board). It is the
client's own setting, not a firewall. `vpn dns router` gives clients the home's
own names. `vpn status`, `list` and `remove <name>` do the rest.

## Tailscale

The board can join your [Tailscale](https://tailscale.com) network, and then needs no
port open on the router:

```bash
sudo systemctl enable --now tailscaled
sudo tailscale up       # prints a link: open it in a browser and log in
```

SSH, the desktop and shared files are then at the board's Tailscale address, which
`tailscale ip` shows. It can also be your way to everything else at home, or to the
internet: [apps/tailscale](../apps/tailscale/README.md) has the rest.

## When `/` does not mount

espix never formats a filesystem that will not mount. `/` is then empty and
read-only, no service starts, and the serial console is root's. `mkfs storage`
makes a new, empty filesystem, **deleting what was there**.

When the flash fails a write, `/` becomes read-only, as ext4's
`errors=remount-ro` does it. `mount -o remount,rw /` mounts it again.
