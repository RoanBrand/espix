# The desktop, driven over VNC: the pointer is sent as a shape or drawn into the pixels, never
# kept in the canvas; its apps open by name, the start menu and the taskbar work, a
# dragged window reaches a viewer as copies with nothing left behind and a corner resizes it,
# its UI is never sent as a lossy JPEG, Tight, ZRLE and Hextile show one picture, stopping it
# gives back what it held, and desktop entries are its menu's programs and its icons.
#
# RESOURCES: exclusive -- one screen, and memory measured across it.
#
# With the app suites, because it starts VNC (see 63-desktop-term.sh).

if [ "${ESPIX_APPS:-0}" != 1 ]; then
    espix_skip "the desktop suites need --apps (or 'make test-apps')"
    return 0
fi
case $(dev_run "desktop status" 2>&1) in
    *"command not found"*) espix_skip "this build has no desktop (CONFIG_ESPIX_DESKTOP)"; return 0 ;;
esac

desk_vnc_was=$(dev_run vnc)
case $desk_vnc_was in *stopped*) dev_run "vnc start" >/dev/null ;; esac
export ESPIX_VNC_PASSWORD=$(dev_run "sudo vnc password")
dev_run "desktop stop" >/dev/null

VK="$ESPIX_ROOT/tests/lib/vnc_keys.py"
PY="${ESPIX_PYTHON:-python3}"
DESK_DIR=$(espix_mktemp_dir)

desk_free() {   # <internal|psram>: free KB
    dev_run "free" | awk -v k="$1" '$1 == k { print $4 }'
}

# A viewer's buffers stay for the next viewer, so one has come and gone before the first count,
# as one will have by the last.
"$PY" "$VK" "$ESPIX_HOST" "pixel:0,0" >/dev/null 2>&1
int_before=$(desk_free internal)
ps_before=$(desk_free psram)

dev_run "desktop start" >/dev/null
assert_contains "the desktop shows its start button" "start " "$(dev_run 'desktop ls')"

# The pointer is never in the canvas: a viewer that draws it is sent its shape, and its own moves
# send no pixels; one that does not has it drawn into what it is sent.
ptr=$("$PY" -c '
import sys, time
sys.path.insert(0, sys.argv[2])
from rfb import Rfb, pixel
px = lambda f, c, x, y: "%02x%02x%02x" % pixel(f, c.width, x, y)
pixels = lambda c: sum(v for k, v in c.wire["encodings"].items() if k in ("raw", "hextile"))
a = Rfb(sys.argv[1], cursor=True); a.connect(); a.frame(full=True)
a.pointer(600, 300); time.sleep(0.5); a.frame()
n0 = pixels(a)
for i in range(1, 11):
    a.pointer(600 + 4 * i, 300); time.sleep(0.05)
time.sleep(0.5)
a.frame()
print("moves sent %d pixel rects" % (pixels(a) - n0))
f = a.frame(full=True)
print("shape", a.cursor_shape)
print("under", px(f, a, 640, 300), px(f, a, 680, 340))
a.close()
b = Rfb(sys.argv[1]); b.connect(); f = b.frame(full=True)
print("drawn", px(f, b, 640, 300))
b.close()' "$ESPIX_HOST" "$ESPIX_ROOT/tests/lib" 2>&1)
assert_contains "a viewer that draws the pointer is sent its shape" "shape (" "$ptr"
assert_contains "and its own moves send no pixels" "moves sent 0 pixel rects" "$ptr"
under=$(printf '%s\n' "$ptr" | sed -n 's/^under \([0-9a-f]*\) \([0-9a-f]*\)$/\1 \2/p')
assert_eq "the canvas under the pointer is the desktop, not the sprite" "${under##* } ${under##* }" "$under"
drawn=$(printf '%s\n' "$ptr" | sed -n 's/^drawn //p')
if [ -n "$drawn" ] && [ "$drawn" != "${under##* }" ]; then
    espix_pass "and a viewer that does not draw it has it drawn in ($drawn over ${under##* })"
else
    espix_fail "and a viewer that does not draw it has it drawn in" "$ptr"
fi

# Every app the desktop ships, by name, and a picture by its path.
for app in files terminal settings about; do
    dev_run "desktop open $app" >/dev/null
done
"$PY" "$VK" - "jpeg:$DESK_DIR/test.jpg"
dev_push "$DESK_DIR/test.jpg" "/home/$ESPIX_USER/desk-test.jpg" >/dev/null
dev_run "desktop open /home/$ESPIX_USER/desk-test.jpg" >/dev/null
sleep 2
ls_out=$(dev_run "desktop ls")
for title in '"/home/' '"Terminal"' '"Settings"' '"About"' '"desk-test.jpg"'; do
    assert_contains "opens a window: $title" "$title" "$ls_out"
done
assert_contains "the last one opened has the keyboard" '"desk-test.jpg"' \
    "$(printf '%s\n' "$ls_out" | grep focused)"

# The taskbar: the focused window's button minimises it, and pressing it again brings it back.
task=$(dev_desk_at task desk-test.jpg)
"$PY" "$VK" "$ESPIX_HOST" "click:$task" >/dev/null 2>&1
assert_contains "the taskbar minimises the window in front" "minimised" \
    "$(dev_run 'desktop ls' | grep '"desk-test.jpg"')"
"$PY" "$VK" "$ESPIX_HOST" "click:$task" >/dev/null 2>&1
assert_not_contains "and brings it back" "minimised" "$(dev_run 'desktop ls' | grep '"desk-test.jpg"')"

# A window dragged up past the top of the screen, the pointer still going after the drop.
title=$(dev_desk_at window About)
"$PY" "$VK" "$ESPIX_HOST" "click:$title" >/dev/null 2>&1
drag=$("$PY" "$VK" "$ESPIX_HOST" "drag:$title,4,-6,16" 2>&1)
case $drag in
    *"stale=0 "*) espix_pass "a dragged window leaves nothing behind on a viewer ($drag)" ;;
    *)            espix_fail "a dragged window leaves nothing behind on a viewer" "$drag" ;;
esac
copies=$(printf '%s\n' "$drag" | sed -n 's/.*copies=\([0-9]*\).*/\1/p')
if [ -n "$copies" ] && [ "$copies" -ge 8 ]; then
    espix_pass "and reaches it as copies ($copies CopyRects for 16 motions)"
else
    espix_fail "and reaches it as copies" "$drag"
fi
# A diagonal motion uncovers an L of strips; the window itself is the copy's, never pixels again.
bytes=$(printf '%s\n' "$drag" | sed -n 's/.*bytes=\([0-9]*\).*/\1/p')
if [ -n "$bytes" ] && [ "$bytes" -lt 4096 ]; then
    espix_pass "and a motion sends the strips it uncovers, not the window ($bytes bytes)"
else
    espix_fail "and a motion sends the strips it uncovers, not the window" "$drag"
fi

# A viewer that draws the pointer itself: the desktop leaves the dragged window's body out of
# the canvas until the drop. Nothing may be stale after it -- nor after a whole frame taken
# mid-drag, which went out with the body stale and has to be sent it again.
title=$(dev_desk_at window About)
drag=$("$PY" "$VK" "$ESPIX_HOST" cursor "drag:$title,5,3,16" 2>&1)
case $drag in
    *"stale=0 "*) espix_pass "a window dragged under a viewer's own pointer leaves nothing behind ($drag)" ;;
    *)            espix_fail "a window dragged under a viewer's own pointer leaves nothing behind" "$drag" ;;
esac
title=$(dev_desk_at window About)
drag=$("$PY" "$VK" "$ESPIX_HOST" cursor "dragx:$title,-5,3,16" 2>&1)
case $drag in
    *"stale=0 "*) espix_pass "nor with a whole frame taken mid-drag ($drag)" ;;
    *)            espix_fail "nor with a whole frame taken mid-drag" "$drag" ;;
esac
# macOS draws the pointer too but takes no copies: it is sent the window as pixels, so they have to be there.
title=$(dev_desk_at window About)
drag=$("$PY" "$VK" "$ESPIX_HOST" macos "drag:$title,5,-3,16" 2>&1)
case $drag in
    *"copies=0 stale=0 "*) espix_pass "nor for a viewer that draws the pointer and takes no copies ($drag)" ;;
    *)                     espix_fail "nor for a viewer that draws the pointer and takes no copies" "$drag" ;;
esac

# A window's corner dragged up and left: it is resized to where the pointer let go.
desk_settings() {
    dev_run 'desktop ls' | grep '^window "Settings"' | sed -E 's/.* (-?[0-9]+),(-?[0-9]+) ([0-9]+)x([0-9]+).*/\1 \2 \3 \4/'
}
read -r sx sy sw sh <<EOF
$(desk_settings)
EOF
"$PY" "$VK" "$ESPIX_HOST" "click:$((sx + 60)),$((sy + 12))" >/dev/null 2>&1
"$PY" "$VK" "$ESPIX_HOST" "drag:$((sx + sw - 1)),$((sy + sh - 1)),-6,-4,5" >/dev/null 2>&1
assert_eq "a window's corner resizes it" "$sx $sy $((sw - 30)) $((sh - 20))" "$(desk_settings)"

# A viewer that allows JPEG still gets the desktop's own pixels exactly.
jpegs=$("$PY" -c '
import sys
sys.path.insert(0, sys.argv[2])
from rfb import Rfb
c = Rfb(sys.argv[1], tight=True); c.connect(); c.frame(full=True)
c.type_text("ls /bin\n")
for _ in range(10):
    c.frame()
print(c.wire["tight"]["rects"])
c.close()' "$ESPIX_HOST" "$ESPIX_ROOT/tests/lib" 2>&1)
assert_eq "the desktop's own pixels are never sent as JPEG" "0" "$jpegs"

# What a viewer is sent is the first it offers of Tight, ZRLE and Hextile, and all three show one picture:
# the text cursor and the clock may change between them.
enc=$("$PY" -c '
import sys
sys.path.insert(0, sys.argv[2])
from rfb import Rfb, count_differing
def look(**kw):
    c = Rfb(sys.argv[1], lossy=False, **kw); c.connect(); c.frame(full=True); f = c.frame(full=True); e = c.wire["encodings"]; c.close()
    return f, " ".join("%s=%d" % (n, e.get(k, 0)) for n, k in (("tight", 7), ("zrle", 16), ("hextile", "hextile")))
h, eh = look()
t, et = look(tight=True, zrle=True)
z, ez = look(zrle=True)
m, _ = look(zrle=True, depth=32)
print("%s; %s; %s" % (et, ez, eh))
print("tight differs in %d, zrle in %d, zrle as macOS asks in %d" % tuple(count_differing(f, h) for f in (t, z, m)))' "$ESPIX_HOST" "$ESPIX_ROOT/tests/lib" 2>&1)
if printf '%s\n' "$enc" | grep -qE '^tight=[1-9][0-9]* zrle=0 hextile=0; tight=0 zrle=[1-9][0-9]* hextile=0; tight=0 zrle=0 hextile=[1-9]'; then
    espix_pass "a viewer is sent Tight if it has it, else ZRLE, else Hextile"
else
    espix_fail "a viewer is sent Tight if it has it, else ZRLE, else Hextile" "$enc"
fi
if printf '%s\n' "$enc" | grep -qE '^tight differs in [0-4]?[0-9]?[0-9], zrle in [0-4]?[0-9]?[0-9], zrle as macOS asks in [0-4]?[0-9]?[0-9]$'; then
    espix_pass "and all three show the same picture ($(printf '%s\n' "$enc" | tail -1))"
else
    espix_fail "and all three show the same picture" "$enc"
fi

# RealVNC times the line before it asks for all colours: Raw first in its list, and a few rows afresh.
line=$("$PY" -c '
import sys
sys.path.insert(0, sys.argv[2])
from rfb import Rfb
c = Rfb(sys.argv[1], zrle=True); c.connect(); c.frame(full=True); e = c.wire["encodings"]
def sent(what):
    was, at = dict(e), c.wire["bytes"]
    what()
    return " ".join("%s" % k for k in sorted(e, key=str) if e[k] != was.get(k, 0) and k != "still"), c.wire["bytes"] - at
c.offer(raw_first=True)
kind, n = sent(lambda: c.frame(area=(0, 0, c.width, 13)))
c.offer()
print(kind, "the rows" if c.width * 13 * 4 <= n < c.width * c.height * 2 else n, "then", sent(lambda: c.frame(full=True))[0])
for _ in range(4):
    c.frame()
print("still" if e.get("still") else "nothing")
c.close()' "$ESPIX_HOST" "$ESPIX_ROOT/tests/lib" 2>&1)
assert_eq "a viewer that puts Raw first is sent that, and the rows it asks for alone" "raw the rows then 16" "${line%%$'\n'*}"
# macOS asks once for every rectangle it gets, so an answer without one would be its last.
assert_eq "a still screen is answered with a pixel" "still" "${line##*$'\n'}"

# The start menu brings an app forward.
"$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at start)" >/dev/null 2>&1
row=$(dev_desk_at menu settings)
"$PY" "$VK" "$ESPIX_HOST" "click:$row" "sleep:1" >/dev/null 2>&1
assert_contains "the start menu brings an app forward" '"Settings"' \
    "$(dev_run 'desktop ls' | grep focused)"

# Stopping gives it all back: started and stopped again, then measured.
dev_run "desktop stop" >/dev/null
for _ in 1 2; do
    dev_run "desktop start; desktop open terminal; desktop open files" >/dev/null
    sleep 2
    dev_run "desktop stop" >/dev/null
done
sleep 2
int_after=$(desk_free internal)
ps_after=$(desk_free psram)
if [ -n "$int_after" ] && [ "$((int_before - int_after))" -le 4 ] && [ "$((ps_before - ps_after))" -le 64 ]; then
    espix_pass "stopping gives back what it held (internal ${int_before}K then ${int_after}K, PSRAM ${ps_before}K then ${ps_after}K)"
else
    espix_fail "stopping gives back what it held" \
        "internal ${int_before}K then ${int_after}K, PSRAM ${ps_before}K then ${ps_after}K"
fi

# Launchers, from desktop entries. A system one in /usr/share/applications and a user's own in
# ~/.local/share/applications are the start menu's Applications, and a user's Hidden=true of the
# same name takes the system's away; an entry in ~/Desktop is an icon, looked for within 5 s.
launch_sys="/usr/share/applications"
launch_apps="/home/$ESPIX_USER/.local/share/applications"
launch_desk="/home/$ESPIX_USER/Desktop"
APP="/home/$ESPIX_USER/testapp"
dev_run "desktop start; mkdir -p $launch_apps; mkdir -p $launch_desk; sudo mkdir -p $launch_sys" >/dev/null 2>&1
printf '[Desktop Entry]\nType=Application\nName=Test system\nExec=%s gfx window 320 240 60\n' "$APP" \
    > "$DESK_DIR/espix-sys.desktop"
printf '[Desktop Entry]\nType=Application\nName=Test window\nExec=%s gfx window 320 240 60\n' "$APP" \
    > "$DESK_DIR/espix-test.desktop"
printf '[Desktop Entry]\nType=Application\nName=Test system\nExec=%s\nHidden=true\n' "$APP" \
    > "$DESK_DIR/espix-hide.desktop"
printf '[Desktop Entry]\nType=Application\nName=Test icon\nExec=%s sleep 20\nTerminal=true\n' "$APP" \
    > "$DESK_DIR/espix-icon.desktop"
dev_push "$DESK_DIR/espix-sys.desktop" "/home/$ESPIX_USER/espix-sys.desktop" >/dev/null
dev_run "sudo mv /home/$ESPIX_USER/espix-sys.desktop $launch_sys/espix-sys.desktop" >/dev/null 2>&1
dev_push "$DESK_DIR/espix-test.desktop" "$launch_apps/espix-test.desktop" >/dev/null
desk_apps_menu() {
    "$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at start)" >/dev/null 2>&1
    "$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at menu apps)" >/dev/null 2>&1
    dev_run "desktop ls" | grep '^menu'
}
menu=$(desk_apps_menu)
assert_contains "the start menu's Applications lists a system desktop entry" "menu espix-sys " "$menu"
assert_contains "and a user's" "menu espix-test " "$menu"
"$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at menu espix-test)" "sleep:3" >/dev/null 2>&1
assert_contains "an entry chosen there starts its app beside the desktop, in a window" \
    'window "testapp"' "$(dev_run 'desktop ls')"
assert_contains "and the desktop keeps the screen" "owner is desktop" "$(dev_run 'desktop status' 2>&1)"
dev_push "$DESK_DIR/espix-hide.desktop" "$launch_apps/espix-sys.desktop" >/dev/null
assert_not_contains "a user's Hidden=true takes the system's away" "menu espix-sys " "$(desk_apps_menu)"
"$PY" "$VK" "$ESPIX_HOST" "click:$(dev_desk_at start)" >/dev/null 2>&1

dev_push "$DESK_DIR/espix-icon.desktop" "$launch_desk/espix-icon.desktop" >/dev/null
sleep 6
icon=$(dev_desk_at icon "Test icon")
assert_contains "an entry put in ~/Desktop becomes an icon" "," "$icon"
windows=$(dev_run 'desktop ls' | grep -c '^window')
"$PY" "$VK" "$ESPIX_HOST" "dbl:$icon" "sleep:3" >/dev/null 2>&1
assert_eq "and a Terminal=true one opens a terminal to run in" "$((windows + 1))" \
    "$(dev_run 'desktop ls' | grep -c '^window')"
dev_run "rm $launch_desk/espix-icon.desktop" >/dev/null 2>&1
sleep 6
assert_not_contains "and the icon goes with the file" '"Test icon"' "$(dev_run 'desktop ls')"
dev_run "desktop stop; rm $launch_apps/espix-test.desktop; rm $launch_apps/espix-sys.desktop; sudo rm $launch_sys/espix-sys.desktop" >/dev/null 2>&1

dev_run "rm /home/$ESPIX_USER/desk-test.jpg" >/dev/null 2>&1
case $desk_vnc_was in *stopped*) dev_run "vnc stop" >/dev/null ;; esac
rm -rf "$DESK_DIR"
