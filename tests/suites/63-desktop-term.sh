# The desktop's own terminal, opened from the start menu and typed at over VNC as a person at
# the board would: it sends the keys an app asks for -- ESC O under keypad mode (DECCKM, which
# ncurses' keypad() sets), ESC [ outside it, and xterm's F-keys -- so a curses app works on the
# device's screen as over SSH.
#
# RESOURCES: exclusive -- it opens a window on the one screen and types into it.
#
# With the app suites, as 64-gfx, because it starts VNC: the server keeps an eventfd for the boot
# once started (docs/ROADMAP.md), one of the S31's 16, and a -j4 run then runs out.

if [ "${ESPIX_APPS:-0}" != 1 ]; then
    espix_skip "the desktop suites need --apps (or 'make test-apps')"
    return 0
fi
case $(dev_run "desktop status" 2>&1) in
    *"command not found"*) espix_skip "this build has no desktop (CONFIG_ESPIX_DESKTOP)"; return 0 ;;
esac
if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi

term_vnc_was=$(dev_run vnc)
case $term_vnc_was in *stopped*) dev_run "vnc start" >/dev/null ;; esac
export ESPIX_VNC_PASSWORD=$(dev_run "sudo vnc password")
term_desk_was=$(dev_run "desktop status")
dev_run "desktop stop; desktop start" >/dev/null

VK="$ESPIX_ROOT/tests/lib/vnc_keys.py"
PY="${ESPIX_PYTHON:-python3}"
APP="/home/$ESPIX_USER/testapp"

"$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at start)" >/dev/null 2>&1
row=$(dev_desk_at menu terminal)
assert_contains "the start menu lists the terminal" "," "$row"
"$PY" "$VK" "$ESPIX_HOST" "click:$row" "sleep:2" >/dev/null 2>&1
assert_contains "and choosing it opens a terminal with the keyboard" '"Terminal"' \
    "$(dev_run 'desktop ls' | grep '^window' | grep focused)"

out=$("$PY" "$VK" "$ESPIX_HOST" \
    "type:$APP keyburst app /tmp/kb-up" "key:0xFF52" \
    "type:$APP keyburst app /tmp/kb-f1" "key:0xFFBE" \
    "type:$APP keyburst /tmp/kb-plain" "key:0xFF52" "sleep:1" 2>&1)
assert_contains "the desktop terminal sends Up as ESC O A to an app in keypad mode" \
    "first 1 1b, then poll 1, rest 4f 41" "$(dev_run 'cat /tmp/kb-up')$out"
assert_contains "and F1 as ESC O P" "first 1 1b, then poll 1, rest 4f 50" "$(dev_run 'cat /tmp/kb-f1')"
assert_contains "and Up as ESC [ A to one that did not ask" \
    "first 1 1b, then poll 1, rest 5b 41" "$(dev_run 'cat /tmp/kb-plain')"
dev_run "rm /tmp/kb-up /tmp/kb-f1 /tmp/kb-plain" >/dev/null 2>&1

# Output that scrolls the screen reaches a viewer as it is on the board, and the board shows
# what drawing the terminal afresh gives: scrolls are copies, so a wrong one stays on screen.
title=$(dev_desk_at window Terminal)
out=$("$PY" "$VK" "$ESPIX_HOST" "click:$title" "type:motd" "type:motd" "type:motd" check 2>&1)
assert_contains "scrolling output reaches a viewer exactly" "check stale=0" "$out"

TERM_DIR=$(espix_mktemp_dir)
"$PY" "$VK" "$ESPIX_HOST" "snap:$TERM_DIR/before" >/dev/null 2>&1
dev_run "desktop redraw" >/dev/null
"$PY" "$VK" "$ESPIX_HOST" "pump:1" "snap:$TERM_DIR/after" >/dev/null 2>&1
geom=$(dev_run 'desktop ls' | sed -n 's/^window "Terminal" \([0-9]*\),\([0-9]*\) \([0-9]*\)x\([0-9]*\).*/\1 \2 \3 \4/p')
canvas_w=$(dev_run display | sed -n 's/.* \([0-9]*\)x[0-9]* canvas.*/\1/p')
redrawn=$("$PY" -c '
import sys
a, b = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
cw, x, y, w, h = (int(v) for v in sys.argv[3:8])
print(sum(1 for r in range(y, y + h) for c in range(x, x + w)
          if a[(r * cw + c) * 4:(r * cw + c) * 4 + 3] != b[(r * cw + c) * 4:(r * cw + c) * 4 + 3]))
' "$TERM_DIR/before" "$TERM_DIR/after" "$canvas_w" $geom 2>&1)
assert_eq "the terminal on screen is what drawing it afresh gives" "0" "$redrawn"
rm -rf "$TERM_DIR"

# Narrowed by its edge and widened back, the terminal is as it was: a long line rewrapped while
# narrow rather than cut, and nothing pulled back from scrollback above it. The pointer goes back
# to the title, where it was for the first picture.
term_line=""
for i in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do term_line="$term_line${i}abcdefgh"; done
TERM_DIR=$(espix_mktemp_dir)
"$PY" "$VK" "$ESPIX_HOST" "click:$title" "type:clear" "type:echo $term_line" "snap:$TERM_DIR/before" >/dev/null 2>&1
read -r tx ty tw th <<EOF
$geom
EOF
"$PY" "$VK" "$ESPIX_HOST" "drag:$((tx + tw - 1)),$((ty + th / 2)),-30,0,10" >/dev/null 2>&1
"$PY" "$VK" "$ESPIX_HOST" "drag:$((tx + tw - 301)),$((ty + th / 2)),30,0,10" "click:$title" "pump:1" \
    "snap:$TERM_DIR/after" >/dev/null 2>&1
reflowed=$("$PY" -c '
import sys
a, b = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
cw, x, y, w, h = (int(v) for v in sys.argv[3:8])
print(sum(1 for r in range(y, y + h) for c in range(x, x + w)
          if a[(r * cw + c) * 4:(r * cw + c) * 4 + 3] != b[(r * cw + c) * 4:(r * cw + c) * 4 + 3]))
' "$TERM_DIR/before" "$TERM_DIR/after" "$canvas_w" $geom 2>&1)
assert_eq "a terminal narrowed and widened back is as it was" "0" "$reflowed"
rm -rf "$TERM_DIR"

# `exit` ends a window's session, and the window with it.
"$PY" "$VK" "$ESPIX_HOST" "click:$title" "type:exit" "pump:1" >/dev/null 2>&1
assert_not_contains "exit closes the terminal's window" '"Terminal"' "$(dev_run 'desktop ls')"

dev_run "desktop stop" >/dev/null
case $term_desk_was in *"owner is desktop"*) dev_run "desktop start" >/dev/null ;; esac
case $term_vnc_was in *stopped*) dev_run "vnc stop" >/dev/null ;; esac
