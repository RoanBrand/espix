# Tailscale

The board as a node of your [Tailscale](https://tailscale.com) network: reach its SSH, files and
desktop from anywhere, with no port open on the router. `tailscaled` is
[tailscale-embedded](https://github.com/mlevit/tailscale-embedded), a client in C, over espix's
`/dev/net/tun`; `tailscale` is the command. Both are part of espix, on both chips; the service
is off until you start it:

    sudo systemctl enable --now tailscaled
    sudo tailscale up

A board that was set up before espix had them gets them from its next update, if you first run
`sudo touch /bin/tailscale`.

`tailscale up` prints a link. Open it in any browser and log in, and the board is connected, now
and after each start.

| Command | |
|---|---|
| `sudo tailscale up` | connect. `--hostname=NAME`; `--auth-key=KEY` instead of the link, or `file:PATH` to keep the key out of the log; `--login-server=URL` for [Headscale](https://headscale.net) |
| `sudo tailscale set --advertise-routes=192.168.1.0/24` | let your other machines reach your home network through the board |
| `sudo tailscale set --advertise-exit-node` | let them use the internet through it; `=false` ends that |
| `sudo tailscale down` | disconnect, also after a restart |
| `tailscale status` | this machine, its peers, and how each is reached |
| `tailscale ip [PEER]` | its tailnet address |
| `tailscale ping PEER` | the way to a peer: through a relay at first, then direct |

- **What works**: every service of the board on its tailnet address, connections to peers by
  address, direct paths through NAT, Tailscale's relays when there is none, and the access rules of
  your tailnet.
- **A way into your home network** (a subnet router): several networks go with commas between them,
  and an empty `--advertise-routes=` ends it. **Tailscale asks you to approve it**: in the admin
  console, the machine's menu, "Edit route settings". `tailscale status` says while it waits. The
  other machines reach a printer or a router by its usual address then; Linux ones only with
  `tailscale set --accept-routes`. To those devices it all comes from the board.
- **An exit node** lets nobody into your home network, unless you offer that as well. About 7 Mbit/s
  on the S31 and 5 on the S3.
- **Not yet**: using another machine's routes or exit node, names of peers (MagicDNS), IPv6,
  Tailscale SSH. The board does not answer DNS for those who use it as their exit node: if names
  stop working there, set a DNS server in the admin console under "DNS".
- **It runs as a user of its own.** It opens the interface as root and gives root up before it
  connects to anything. Its keys are in `/var/lib/tailscale`, which only that user reads.
- **It starts itself again** when it is given another setting or address, since only root may set
  those. `systemctl status tailscaled` shows it.
- **It costs** about 1 MB of PSRAM and 11 KB of internal RAM while it runs, and nothing while it
  does not.
- **Its speed** through the tunnel is about 9 Mbit/s on the S31 and 7 on the S3. Most of the time
  goes to the four system calls around each packet, a sixth to the ciphers. The [VPN server](../../docs/USING.md#a-vpn-server), inside the kernel, does 20 on the S31.

What is ours is in `src/`: the tunnel, the settings and the command's socket. The client is
fetched at a fixed commit and changed by `patches/`: Monocypher for the ciphers, the kernel's
Mbed TLS 4, a wait for the login link, the routes on offer, the log and Let's Encrypt's roots, and fewer system calls
for each packet.

To build it alone: `./tools/build-apps.sh tailscale`. [NOTICE](https://github.com/mlevit/tailscale-embedded/blob/main/NOTICE)
has the licences of what the client follows. This is not a product of Tailscale Inc.
