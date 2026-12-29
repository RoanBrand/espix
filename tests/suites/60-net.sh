# Interfaces and routing.
#
# RESOURCES: none -- read-only, but for a TCP port per worker, 18830 + the worker number.

link_out=$(dev_run 'ip link')

assert_contains "lo is listed"    "lo:"    "$link_out"
assert_contains "wlan0 is listed" "wlan0:" "$link_out"

# We are talking to the device over this interface, so it had better be up with
# an address -- which makes this a check on `ip` rather than on the radio.
assert_contains "wlan0 is up" "wlan0: <UP" "$link_out"
assert_contains "wlan0 has an address" "inet " "$(dev_run 'ip addr show wlan0')"

# ---------------------------------------------------------------------------
# USB-NCM
#
# Whether a cable is plugged in during a test run is not something the suite can
# know, so nothing here asserts a particular link state. What it asserts is that
# the two ways of asking agree: `usb status` and `ip link` must not disagree
# about whether a host is attached, in either direction.
#
# That is the invariant a regression would break. usb0's UP flag comes from the
# lwip netif, and "attached" from TinyUSB's own enumeration callback; they are
# updated together in on_usb_event() and nowhere else, so if they ever diverge
# the link state has stopped tracking the cable.
# ---------------------------------------------------------------------------

usb_out=$(dev_run 'usb status')

# Whether USB-NCM is in this image is the command's own status, not its text.
# The command is compiled out entirely when CONFIG_ESPIX_USB_NCM_ENABLED is off
# -- the shell then says "command not found" and exits 127 -- and a build that
# has the command with no NCM behind it prints "not built into this image" and
# exits 1. Both are the not-built case, and matching on the message alone missed
# the first, which is what a host-role S31 build is.
usb_built=no
dev_status 'usb status' >/dev/null 2>&1 && usb_built=yes

case "$usb_built" in
    no)
        # This is a host-role build: the one OTG peripheral is driving storage
        # instead of presenting usb0, so usb0 must genuinely be absent rather
        # than merely unconfigured. The skip below records what is not being
        # tested; these two assertions are what would notice the default
        # changing back under the suite (docs/USB-HOST.md).
        assert_not_contains "no usb0 in a build without USB-NCM" "usb0:" "$link_out"
        assert_not_contains "the port is not reporting a failed host either" \
                            "usb host is not running" "$(dev_run 'lsblk')"
        espix_skip "usb-ncm is not in this build (the OTG port is the USB host)"
        ;;
    yes)
        assert_contains "usb0 is listed whenever it is built in" "usb0:" "$link_out"

        attached=no
        case "$usb_out" in *"link:   attached"*) attached=yes ;; esac

        up=no
        case "$link_out" in *"usb0: <UP"*) up=yes ;; esac

        if [ "$attached" = "$up" ]; then
            espix_pass "usb status and ip link agree on the link (attached=$attached)"
        else
            espix_fail "usb status and ip link disagree about usb0" \
                       "usb status says attached=$attached, ip link says up=$up" \
                       "link state has stopped tracking enumeration"
        fi

        assert_contains "usb status names a mode" "mode:" "$usb_out"
        ;;
esac

# ---------------------------------------------------------------------------
# The default route belongs to WiFi.
#
# usb0 carries the route priority ESP-IDF gives Ethernet, below WiFi's, so
# plugging in a cable adds a way to reach the board without redirecting what the
# board itself sends. Worth a check because getting that backwards would be
# invisible until something on the device could not reach the internet with a
# cable in it.
# ---------------------------------------------------------------------------

route_out=$(dev_run 'ip route')
case "$route_out" in
    *"default via"*)
        case "$route_out" in
            *"default via"*"dev wlan0"*)
                espix_pass "the default route is wlan0's" ;;
            *)
                espix_fail "the default route is wlan0's" \
                           "actual: $route_out" \
                           "usb0 must not outrank WiFi" ;;
        esac
        ;;
    *)
        espix_skip "no default route to check"
        ;;
esac

# ---------------------------------------------------------------------------
# An app serves TCP: what a client sends comes back, and SIGTERM ends it in its
# poll, through its handler, with 0.
# ---------------------------------------------------------------------------

# Under a name of its own, for ps: an exec's output comes back only when it ends.
if dev_testapp_present; then
    NET_PORT=$((18830 + ${ESPIX_WORKER:-0}))
    NET_NAME="tserve-$ESPIX_WORKER"
    NET_APP="/home/$ESPIX_USER/$NET_NAME"
    NET_OUT=$(mktemp)
    dev_run "cp /home/$ESPIX_USER/testapp $NET_APP" >/dev/null
    dev_once "$NET_APP serve $NET_PORT; echo rc=\$?" > "$NET_OUT" 2>&1 &
    net_bg=$!
    got=""
    for _ in 1 2 3 4 5 6 7 8; do
        sleep 1
        got=$("${ESPIX_PYTHON:-python3}" -c '
import socket, sys
s = socket.create_connection((sys.argv[1], int(sys.argv[2])), timeout=5)
s.sendall(b"hello\n")
print(s.recv(64).decode().strip())' "$ESPIX_HOST" "$NET_PORT" 2>/dev/null)
        [ "$got" = hello ] && break
    done
    assert_eq "an app serves TCP: what a client sends comes back" "hello" "$got"
    pid=$(dev_run ps | sed -n '1,/^finished:/p' | awk -v n="$NET_NAME" '$2 == n { print $1; exit }')
    [ -n "$pid" ] && dev_run "kill $pid" >/dev/null
    wait "$net_bg"
    assert_contains "SIGTERM ends it in its poll, through its handler" "serve: SIGTERM after 1, poll EINTR" \
        "$(cat "$NET_OUT")"
    assert_contains "with 0" "rc=0" "$(cat "$NET_OUT")"
    dev_run "rm $NET_APP" >/dev/null
    rm -f "$NET_OUT"
else
    espix_skip "an app serves TCP: test app not built -- run 'make test-app'"
fi

# Unix sockets, by tests that say the same of Linux (tests/app/unixsock.c).
if dev_testapp_present; then
    U=/tmp/unix-$ESPIX_WORKER
    dev_run "rm -r $U; mkdir $U" >/dev/null 2>&1
    assert_contains "Unix sockets are Linux's" "unixsock: 128 of 128" "$(dev_run "$DEV_TESTAPP unixsock $U")"
    assert_eq "the interfaces' ioctls and /proc/net are Linux's" "ifs: 32 of 32 as Linux" "$(dev_run "$DEV_TESTAPP ifs")"
    assert_contains "a program is a network interface as on Linux" "tun: 38 of 38 as Linux" "$(dev_run "sudo $DEV_TESTAPP tun")"
    assert_contains "waits for sockets, and what these hold, are Linux's" "netwait: 28 of 28 as Linux" "$(dev_run "$DEV_TESTAPP netwait")"
    assert_contains "ls shows one for what it is" "srwxr-xr-x" "$(dev_run "ls -l $U/stale")"
    assert_eq "and test -S knows it" "0 1" "$(dev_run "test -S $U/stale; echo \$? > $U/a; test -S $U/file; echo \$? >> $U/a; cat $U/a" | tr '\n' ' ' | sed 's/ $//')"
    dev_run "rm -r $U" >/dev/null 2>&1
fi
