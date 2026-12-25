# The console a VNC viewer gets when no desktop is running: libvterm, drawn in Terminus 8x16.
# Read back through its own font, it prints what ran; box drawing joins, so the motd's antenna
# is whole; scrolling output reaches a viewer exactly; keys reach an app in its own mode; and an
# app on the alternate screen draws, and gives the screen back when it quits.
#
# RESOURCES: exclusive -- the one screen, and the console is the viewer's.
#
# With the app suites, because it starts VNC (see 63-desktop-term.sh). Each viewer gets a fresh
# console, so one viewer does all of it.

if [ "${ESPIX_APPS:-0}" != 1 ]; then
    espix_skip "the VNC console suite needs --apps (or 'make test-apps')"
    return 0
fi
if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi

con_vnc_was=$(dev_run vnc)
case $con_vnc_was in *stopped*) dev_run "vnc start" >/dev/null ;; esac
con_desk_was=$(dev_run "desktop status" 2>&1)
dev_run "desktop stop" >/dev/null 2>&1

VK="$ESPIX_ROOT/tests/lib/vnc_keys.py"
PY="${ESPIX_PYTHON:-python3}"
APP="/home/$ESPIX_USER/testapp"
KB="/tmp/vc-kb-$ESPIX_WORKER"
MARK="vc-$ESPIX_WORKER-ok"

out=$("$PY" "$VK" "$ESPIX_HOST" "pump:1.5" "type:ls -l /bin" "pump:3" check \
    "type:echo $MARK" "type:motd" "say:== shell" screen \
    "type:$APP keyburst app $KB" "key:0xFF52" "pump:1" \
    "type:$APP altscreen" "pump:1" "say:== alt" screen \
    "key:0x71" "pump:2" "say:== after" screen 2>&1)
block() {   # <name>: the screen dump that follows "== name"
    printf '%s\n' "$out" | awk -v n="== $1" '$0 == n { on = 1; next } /^== / { on = 0 } on && /^screen\|/'
}

assert_contains "the console prints what ran, read back through its font" "screen| $MARK" "$(block shell)"
assert_contains "scrolling output reaches a viewer exactly" "check stale=0" "$out"
assert_contains "box drawing joins: the motd's antenna is whole" "┗━━┛" "$(block shell)"
assert_contains "the console sends Up as ESC O A to an app in keypad mode" \
    "first 1 1b, then poll 1, rest 4f 41" "$(dev_run "cat $KB")"
assert_contains "an app draws on the alternate screen" "screen| altscreen: drawn" "$(block alt)"
assert_not_contains "and quitting it gives the screen back" "altscreen: drawn" "$(block after)"
assert_contains "with what was there before it" "esp:~\$ $APP altscreen" "$(block after)"

dev_run "rm $KB" >/dev/null 2>&1
case $con_desk_was in *"owner is desktop"*) dev_run "desktop start" >/dev/null ;; esac
case $con_vnc_was in *stopped*) dev_run "vnc stop" >/dev/null ;; esac
