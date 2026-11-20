# An app with LVGL linked in (apps/lvgl-demo, user/lvgl): it takes the screen, draws LVGL's
# widgets demo, takes a viewer's clicks, gives the screen back on SIGTERM, and runs LVGL's
# benchmark, whose summary is the number the ROADMAP's hardware-help entry waits on. Then,
# under the desktop, the same binary in a window.
#
# RESOURCES: exclusive -- the one screen, and a benchmark is a measurement.
#
# With the app suites, because it starts VNC. At 800x600 whatever the board's mode, so the
# layout, and the tab bar's place in it, is known.

if [ "${ESPIX_APPS:-0}" != 1 ]; then
    espix_skip "the LVGL app suite needs --apps (or 'make test-apps')"
    return 0
fi
LV_BIN="$ESPIX_ROOT/fsroot/bin/lvgl-demo"
if [ ! -f "$LV_BIN" ]; then
    espix_skip "lvgl-demo not built -- run 'make apps'"
    return 0
fi

lv_vnc_was=$(dev_run vnc)
case $lv_vnc_was in *stopped*) dev_run "vnc start" >/dev/null ;; esac
lv_desk_was=$(dev_run "desktop status" 2>&1)
dev_run "desktop stop" >/dev/null 2>&1

LV_DIR=$(mktemp -d)
LV_PY="${ESPIX_PYTHON:-python3}"
LV_VK="$ESPIX_ROOT/tests/lib/vnc_keys.py"
# The runner installs every staged app in /bin; a second copy would not fit an S3's rootfs.
LV_NAME="lvgl-demo"
LV_APP="/bin/$LV_NAME"

# The pid of the running app, waited for.
lv_pid() {
    local pid="" i=0
    while [ -z "$pid" ] && [ "$i" -lt 20 ]; do
        sleep 0.5
        pid=$(dev_run ps | sed -n '1,/^finished:/p' | awk -v n="$LV_NAME" '$2 == n { print $1; exit }')
        i=$((i + 1))
    done
    printf '%s' "$pid"
}

# The colour at x,y of the tab bar, read by a viewer of its own.
lv_px() {
    "$LV_PY" "$LV_VK" "$ESPIX_HOST" "pixel:$1,$2" 2>&1 | sed -n 's/^pixel [0-9,]* //p'
}

dev_once "$LV_APP -s 800x600 -t 60 widgets; echo rc=\$?" > "$LV_DIR/widgets" 2>&1 &
lv_bg=$!
lv_app=$(lv_pid)
sleep 3
assert_contains "an LVGL app takes the screen" "owner is app" "$(dev_run "desktop status" 2>&1)"

# Above the labels, so only the tab's own background is read: Profile at x 466, Analytics at 600.
profile=$(lv_px 466 10)
analytics=$(lv_px 600 10)
if [ -n "$profile" ] && [ "$profile" != "$analytics" ]; then
    espix_pass "it draws the widgets demo, Profile the active tab"
else
    espix_fail "it draws the widgets demo, Profile the active tab" "profile=$profile analytics=$analytics"
fi
"$LV_PY" "$LV_VK" "$ESPIX_HOST" "click:600,37" "pump:1.5" >/dev/null 2>&1
analytics=$(lv_px 600 10)
if [ -n "$profile" ] && [ "$analytics" = "$profile" ]; then
    espix_pass "a viewer's click switches the tab"
else
    espix_fail "a viewer's click switches the tab" "Analytics is $analytics, the active colour $profile"
fi

[ -n "$lv_app" ] && dev_run "kill -TERM $lv_app" >/dev/null
wait "$lv_bg"
assert_contains "SIGTERM ends it cleanly" "rc=0" "$(cat "$LV_DIR/widgets")"
assert_not_contains "and gives the screen back" "owner is app" "$(dev_run "desktop status" 2>&1)"

out=$(ESPIX_SSH_TIMEOUT=200 dev_once "$LV_APP -s 800x600 benchmark > /tmp/$LV_NAME.log; echo rc=\$?; cat /tmp/$LV_NAME.log; rm /tmp/$LV_NAME.log" 2>&1)
assert_contains "LVGL's benchmark runs to its summary" "benchmark: all," "$out"
printf '  %s %s: %s\n' "$(_espix_dim note:)" "$ESPIX_TARGET" \
    "$(printf '%s\n' "$out" | sed -n 's/^benchmark: all, /cpu %, fps, render ms, flush ms: /p')"

# Under a desktop the same binary gets a window: its content the size it asked for, the frame
# the desktop's, clicks in content coordinates, and the close button ends it.
dev_run "desktop start" >/dev/null
lv_window() {
    dev_run "desktop ls" | grep "^window \"$LV_NAME\""
}
dev_once "$LV_APP -s 480x320 -t 60 widgets; echo rc=\$?" > "$LV_DIR/window" 2>&1 &
lv_bg=$!
lv_app=$(lv_pid)
sleep 3
lv_win=$(lv_window)
assert_contains "under the desktop it gets a window" "window \"$LV_NAME\"" "$lv_win"
assert_contains "and the desktop keeps the screen" "owner is desktop" "$(dev_run "desktop status" 2>&1)"
read -r wx wy ww <<EOF
$(printf '%s\n' "$lv_win" | sed -E 's/.* ([0-9]+),([0-9]+) ([0-9]+)x[0-9]+.*/\1 \2 \3/')
EOF
# The content is inside a 1-pixel border, under a 26-pixel title bar; three tabs of 160.
cx=$((wx + 1)); cy=$((wy + 27))
profile=$(lv_px $((cx + 80)) $((cy + 6)))
analytics=$(lv_px $((cx + 240)) $((cy + 6)))
"$LV_PY" "$LV_VK" "$ESPIX_HOST" "click:$((cx + 240)),$((cy + 22))" "pump:1.5" >/dev/null 2>&1
now=$(lv_px $((cx + 240)) $((cy + 6)))
if [ -n "$profile" ] && [ "$profile" != "$analytics" ] && [ "$now" = "$profile" ]; then
    espix_pass "a click in the window switches its tab"
else
    espix_fail "a click in the window switches its tab" "profile=$profile analytics=$analytics after=$now"
fi
# Narrowed by its right edge to 360, the app lays itself out again: tabs of 120, so x 140 is
# Analytics now and was Profile before.
"$LV_PY" "$LV_VK" "$ESPIX_HOST" "drag:$((wx + ww - 1)),$((wy + 100)),-20,0,6" >/dev/null 2>&1
sleep 2
lv_win=$(lv_window)
assert_contains "dragging its right edge narrows it" " 362x" "$lv_win"
read -r wx wy ww <<EOF
$(printf '%s\n' "$lv_win" | sed -E 's/.* ([0-9]+),([0-9]+) ([0-9]+)x[0-9]+.*/\1 \2 \3/')
EOF
"$LV_PY" "$LV_VK" "$ESPIX_HOST" "click:$((cx + 140)),$((cy + 22))" "pump:1.5" >/dev/null 2>&1
at140=$(lv_px $((cx + 140)) $((cy + 6)))
at40=$(lv_px $((cx + 40)) $((cy + 6)))
if [ -n "$at140" ] && [ "$at140" = "$profile" ] && [ "$at40" != "$profile" ]; then
    espix_pass "and the app lays itself out again at that width"
else
    espix_fail "and the app lays itself out again at that width" "x 140: $at140, x 40: $at40, active $profile"
fi
"$LV_PY" "$LV_VK" "$ESPIX_HOST" "click:$((wx + ww - 16)),$((wy + 13))" >/dev/null 2>&1
wait "$lv_bg"
assert_contains "its close button ends it cleanly" "rc=0" "$(cat "$LV_DIR/window")"
assert_eq "and the window goes" "" "$(lv_window)"

dev_once "$LV_APP -s 480x320 -t 60 widgets" >/dev/null 2>&1 &
lv_bg=$!
lv_app=$(lv_pid)
sleep 3
[ -n "$lv_app" ] && dev_run "kill -9 $lv_app" >/dev/null
wait "$lv_bg"
assert_eq "a window goes with its killed process" "" "$(lv_window)"

rm -rf "$LV_DIR"
case $lv_desk_was in *"owner is desktop"*) ;; *) dev_run "desktop stop" >/dev/null ;; esac
case $lv_vnc_was in *stopped*) dev_run "vnc stop" >/dev/null ;; esac
