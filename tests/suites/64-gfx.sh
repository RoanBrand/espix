# The screen and windows, from the test app. With no desktop an app claims the screen and draws
# through a surface scaled to fill it, at the canvas it has or a video mode it names; a key from
# the viewer, SIGTERM and SIGKILL each end it and give the screen, and its resolution, back.
# Under the desktop the same calls get a window: content the size asked for, clicks in content
# coordinates and keys while it has the focus, word as the focus and the pointer come and go, an
# edge dragged or maximise resizes it and the app draws again at the new size, a fixed one keeps
# its size and one with size hints keeps within them, the close button ends it, a killed app's
# window goes, a surface of another size is scaled to all of it, and one process holds two windows. On the S31 a U-mode app's surfaces are mapped into it, unmapped when freed, and given back
# when the app ends however it ends, in the middle of a drawing list too; an audio stream is paced by its sink (docs/USER-MODE.md).
#
# RESOURCES: exclusive -- the one screen.
#
# With the app suites, because it starts VNC (see 63-desktop-term.sh).

if [ "${ESPIX_APPS:-0}" != 1 ]; then
    espix_skip "the screen suites need --apps (or 'make test-apps')"
    return 0
fi
if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi

GFX_DIR=$(mktemp -d)
GFX_HOME="/home/$ESPIX_USER"
GFX_PY="${ESPIX_PYTHON:-python3}"
GFX_VK="$ESPIX_ROOT/tests/lib/vnc_keys.py"
APP="$GFX_HOME/testapp"

gfx_vnc_was=$(dev_run vnc)
case $gfx_vnc_was in *stopped*) dev_run "vnc start" >/dev/null ;; esac
export ESPIX_VNC_PASSWORD=$(dev_run "sudo vnc password")
gfx_desk_was=$(dev_run "desktop status" 2>&1)
dev_run "desktop stop" >/dev/null 2>&1

gfx_stage() {
    dev_push "$1" "$2" >/dev/null && dev_run "chmod +x $2" >/dev/null
}

# The pid of the running process named $1, waited for.
gfx_pid() {
    local pid="" i=0
    while [ -z "$pid" ] && [ "$i" -lt 20 ]; do
        sleep 0.5
        pid=$(dev_run ps | sed -n '1,/^finished:/p' | awk -v n="$1" '$2 == n { print $1; exit }')
        i=$((i + 1))
    done
    printf '%s' "$pid"
}

# Two frames a second apart, and $2 a key to send after: "moved <pixels> of <canvas>, colours <n>".
gfx_probe() {
    "$GFX_PY" "$ESPIX_ROOT/tests/lib/gfx_probe.py" "$ESPIX_HOST" ${1:-} 2>&1
}

# $1 is drawing: a third of the screen or more changes in a second, in many colours.
gfx_moving() {
    local probe="$2" moved total colours
    moved=$(printf '%s\n' "$probe" | sed -n 's/^moved \([0-9]*\) of.*/\1/p')
    total=$(printf '%s\n' "$probe" | sed -n 's/^moved [0-9]* of \([0-9]*\),.*/\1/p')
    colours=$(printf '%s\n' "$probe" | sed -n 's/.*colours \([0-9]*\)$/\1/p')
    if [ -n "$moved" ] && [ "$((moved * 3))" -gt "$total" ] && [ "$colours" -gt 32 ]; then
        espix_pass "$1 ($moved of $total pixels changed in a second, $colours colours)"
    else
        espix_fail "$1" "$probe"
    fi
}

gfx_canvas() {   # the canvas's pixel count, as a viewer gets it
    gfx_probe | sed -n 's/^moved [0-9]* of \([0-9]*\),.*/\1/p'
}

gfx_px() {   # the colour at x,y
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "pixel:$1,$2" 2>&1 | sed -n 's/^pixel [0-9,]* //p'
}

# The screen: drawn on through a scaled surface, and a q from the viewer ends it with 0.
canvas=$(gfx_canvas)
dev_once "$APP gfx screen 40; echo rc=\$?" > "$GFX_DIR/screen" 2>&1 &
bg=$!
gfx_pid testapp >/dev/null
sleep 1
assert_contains "an app takes the screen" "owner is app" "$(dev_run "desktop status" 2>&1)"
gfx_moving "it draws through a surface scaled to fill it" "$(gfx_probe q)"
wait "$bg"
assert_contains "a key from the viewer reaches it, and q ends it cleanly" "gfx: end by q" "$(cat "$GFX_DIR/screen")"
assert_contains "with 0" "rc=0" "$(cat "$GFX_DIR/screen")"
assert_not_contains "and gives the screen back" "owner is app" "$(dev_run "desktop status" 2>&1)"

# A video mode of its own: the viewer gets it, SIGTERM ends the app, and the canvas comes back.
dev_once "$APP gfx mode 640 480 40; echo rc=\$?" > "$GFX_DIR/mode" 2>&1 &
bg=$!
pid=$(gfx_pid testapp)
sleep 1
probe=$(gfx_probe)
assert_contains "an app names a video mode, and the viewer gets it" "of 307200," "$probe"
[ -n "$pid" ] && dev_run "kill -TERM $pid" >/dev/null
wait "$bg"
assert_contains "SIGTERM reaches its handler" "gfx: end by SIGTERM" "$(cat "$GFX_DIR/mode")"
assert_eq "and the canvas is as it was" "$canvas" "$(gfx_canvas)"

# Until the app draws, a viewer sees one colour there, not what the memory held before.
dev_once "$APP gfx blank 640 480 8" > /dev/null 2>&1 &
bg=$!
gfx_pid testapp >/dev/null
sleep 1
assert_contains "a mode nothing was drawn in is empty" "moved 0 of 307200, colours 1" "$(gfx_probe)"
wait "$bg"

# SIGKILL mid-frame gives the screen back too.
dev_once "$APP gfx screen 40; echo rc=\$?" > "$GFX_DIR/kill" 2>&1 &
bg=$!
pid=$(gfx_pid testapp)
sleep 2
[ -n "$pid" ] && dev_run "kill -9 $pid" >/dev/null
wait "$bg"
assert_contains "SIGKILL ends it while it draws" "rc=137" "$(cat "$GFX_DIR/kill")"
assert_not_contains "and the screen comes back" "owner is app" "$(dev_run "desktop status" 2>&1)"

# Lists of fills, copies and blends (espix_draw.h) make what a plain model of them says, whoever draws
# them: on the S31 its 2D-DMA and PPA, elsewhere the processor.
draw=$(dev_run "$APP draw")
assert_contains "drawing lists come out right" "draw: ok" "$draw"
if [ "$ESPIX_TARGET" = esp32s31 ]; then
    assert_eq "and the hardware draws them" 2 "$(printf '%s\n' "$draw" | grep -c ' 12 of 12 by hardware')"
fi
# Killed in the middle of one, five times: its surfaces come back, and the next draws as before.
gfx_psram() { dev_run free | awk '$1 == "psram" { print $4 }'; }
before=$(gfx_psram)
for i in 1 2 3 4 5; do
    dev_once "$APP draw spin; echo rc=\$?" > "$GFX_DIR/spin" 2>&1 &
    bg=$!
    pid=$(gfx_pid testapp)
    sleep 1
    [ -n "$pid" ] && dev_run "kill -9 $pid" >/dev/null
    wait "$bg"
done
assert_contains "an app killed while it draws is gone" "rc=137" "$(cat "$GFX_DIR/spin")"
after=$(gfx_psram)
if [ "$after" -ge "$((before - 200))" ]; then
    espix_pass "with its surfaces ($before K free before, $after K after)"
else
    espix_fail "with its surfaces" "$before K free before, $after K after"
fi
assert_contains "and the next one draws as before" "draw: ok" "$(dev_run "$APP draw")"
assert_not_contains "with no list the hardware left undone" "accelerator" "$(dev_run "display status")"

# Under the desktop the same app gets a window: the desktop draws the frame, a 1-pixel border and
# a 26-pixel title bar, and the app the content.
case $gfx_desk_was in *"command not found"*) gfx_desk=no ;; *) gfx_desk=yes ;; esac
if [ "$gfx_desk" = yes ]; then
    dev_run "desktop start" >/dev/null
    gfx_window() {
        dev_run "desktop ls" | grep '^window "testapp"'
    }
    gfx_geom() {   # x y w of the window
        gfx_window | sed -E 's/.* (-?[0-9]+),(-?[0-9]+) ([0-9]+)x[0-9]+.*/\1 \2 \3/'
    }
    dev_once "$APP gfx window 480 320 60; echo rc=\$?" > "$GFX_DIR/window" 2>&1 &
    bg=$!
    gfx_pid testapp >/dev/null
    sleep 2
    assert_contains "under the desktop it gets a window" 'window "testapp"' "$(gfx_window)"
    assert_contains "and the desktop keeps the screen" "owner is desktop" "$(dev_run "desktop status" 2>&1)"
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    cx=$((wx + 1)); cy=$((wy + 27))
    left=$(gfx_px $((cx + 170)) $((cy + 100)))
    right=$(gfx_px $((cx + 300)) $((cy + 100)))
    if [ -n "$left" ] && [ -n "$right" ] && [ "$left" != "$right" ]; then
        espix_pass "the desktop shows what it draws ($left left of its middle, $right right)"
    else
        espix_fail "the desktop shows what it draws" "left $left, right $right"
    fi
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((cx + 40)),$((cy + 50))" "key:0x61" >/dev/null 2>&1
    # Minimised from the taskbar and brought back: the pointer leaves the content, and the focus goes and comes.
    task=$(dev_desk_at task testapp)
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$task" "sleep:0.5" "click:$task" "sleep:0.5" >/dev/null 2>&1

    # Its right edge dragged in by 120: the app is told, and draws again at 360.
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "drag:$((wx + ww - 1)),$((wy + 100)),-20,0,6" >/dev/null 2>&1
    sleep 1
    now_left=$(gfx_px $((cx + 170)) $((cy + 100)))
    now_right=$(gfx_px $((cx + 190)) $((cy + 100)))
    if [ "$now_left" = "$left" ] && [ "$now_right" = "$right" ]; then
        espix_pass "narrowed by its edge, it draws again at the new width"
    else
        espix_fail "narrowed by its edge, it draws again at the new width" "x 170: $now_left, x 190: $now_right"
    fi
    # Maximised, then restored: the title bar's middle button, left of close.
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 44)),$((wy + 13))" "sleep:1" >/dev/null 2>&1
    maxed=$(gfx_window)
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 44)),$((wy + 13))" "sleep:1" >/dev/null 2>&1
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 16)),$((wy + 13))" >/dev/null 2>&1
    wait "$bg"
    # What it printed comes back when it ends.
    out=$(cat "$GFX_DIR/window")
    assert_contains "the window is the size it asked for" "gfx: window 480x320" "$out"
    assert_contains "a click reaches it in content coordinates" "gfx: click 40,50" "$out"
    assert_contains "and a key, while it has the focus" "gfx: key 0x61" "$out"
    assert_eq "it is told as it gains, loses and regains the focus" "1 0 1" \
        "$(printf '%s\n' "$out" | sed -n 's/^gfx: focus \([01]\).*/\1/p' | head -3 | tr '\n' ' ' | sed 's/ $//')"
    assert_contains "and when the pointer leaves its content" "gfx: leave" "$out"
    assert_contains "dragging its edge resizes it, and the app is told" "gfx: resize 360x320" "$out"
    mw=$(printf '%s\n' "$maxed" | sed -E 's/.* [0-9]+,[0-9]+ ([0-9]+)x([0-9]+).*/\1/')
    mh=$(printf '%s\n' "$maxed" | sed -E 's/.* [0-9]+,[0-9]+ ([0-9]+)x([0-9]+).*/\2/')
    assert_contains "maximised, it goes to the corner" " 0,0 " "$maxed"
    assert_contains "and the app is told its new size" "gfx: resize $((mw - 2))x$((mh - 28))" "$out"
    assert_contains "restored, it is the size it was" "gfx: resize 360x320
gfx: end by close" "$(printf '%s\n' "$out" | grep -E '^gfx: (resize|end)' | tail -2 | tr -d '\r')"
    assert_contains "its close button ends it cleanly" "gfx: end by close" "$out"
    assert_contains "with 0" "rc=0" "$(cat "$GFX_DIR/window")"
    taken=$(sed -n 's/^gfx: end by .* \([0-9]*\) taken.*/\1/p' "$GFX_DIR/window" | tr -d '\r')
    if [ -n "$taken" ] && [ "$taken" -ge 1 ]; then
        espix_pass "and it was told when its frames were taken ($taken)"
    else
        espix_fail "and it was told when its frames were taken" "$(cat "$GFX_DIR/window")"
    fi
    assert_eq "and the window goes" "" "$(gfx_window)"

    # A window the app attaches its own surface to (espix_gfx_attach): the desktop composites the
    # app's pixels with no copy, shows them again by itself, and the app attaches anew when resized.
    dev_once "$APP gfx attach 480 320 60; echo rc=\$?" > "$GFX_DIR/attach" 2>&1 &
    bg=$!
    gfx_pid testapp >/dev/null
    sleep 2
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    cx=$((wx + 1)); cy=$((wy + 27))
    left=$(gfx_px $((cx + 170)) $((cy + 100)))
    right=$(gfx_px $((cx + 300)) $((cy + 100)))
    if [ -n "$left" ] && [ -n "$right" ] && [ "$left" != "$right" ]; then
        espix_pass "an attached surface is what the desktop shows ($left, $right)"
    else
        espix_fail "an attached surface is what the desktop shows" "left $left, right $right"
    fi
    task=$(dev_desk_at task testapp)
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$task" "sleep:0.5" "click:$task" "sleep:1" >/dev/null 2>&1
    if [ "$(gfx_px $((cx + 170)) $((cy + 100)))" = "$left" ] && [ "$(gfx_px $((cx + 300)) $((cy + 100)))" = "$right" ]; then
        espix_pass "minimised and back, it is shown again while the app draws nothing"
    else
        espix_fail "minimised and back, it is shown again while the app draws nothing" \
            "x 170: $(gfx_px $((cx + 170)) $((cy + 100))), x 300: $(gfx_px $((cx + 300)) $((cy + 100)))"
    fi
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "drag:$((wx + ww - 1)),$((wy + 100)),-20,0,6" >/dev/null 2>&1
    sleep 1
    now_left=$(gfx_px $((cx + 170)) $((cy + 100)))
    now_right=$(gfx_px $((cx + 190)) $((cy + 100)))
    if [ "$now_left" = "$left" ] && [ "$now_right" = "$right" ]; then
        espix_pass "narrowed, it attaches a surface at the new width"
    else
        espix_fail "narrowed, it attaches a surface at the new width" "x 170: $now_left, x 190: $now_right"
    fi
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 16)),$((wy + 13))" >/dev/null 2>&1
    wait "$bg"
    out=$(cat "$GFX_DIR/attach")
    assert_contains "and is told the size it was resized to" "gfx: resize 360x320
gfx: attach 360x320" "$(printf '%s\n' "$out" | tr -d '\r')"
    assert_contains "its close button ends it cleanly" "gfx: end by close" "$out"
    assert_contains "with 0" "rc=0" "$out"

    # The window keeps the pixels of a surface its app freed, and an app that closes its window
    # while it still draws into the surface writes only its own memory.
    dev_once "$APP gfx attach-free 320 240 4; echo rc=\$?" > "$GFX_DIR/attach-free" 2>&1 &
    bg=$!
    gfx_pid testapp >/dev/null
    sleep 2
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    freed_left=$(gfx_px $((wx + 1 + 100)) $((wy + 27 + 100)))
    freed_right=$(gfx_px $((wx + 1 + 220)) $((wy + 27 + 100)))
    wait "$bg"
    if [ "$freed_left" = "$left" ] && [ "$freed_right" = "$right" ]; then
        espix_pass "a freed surface is still shown while it is attached"
    else
        espix_fail "a freed surface is still shown while it is attached" "x 100: $freed_left, x 220: $freed_right"
    fi
    assert_contains "and the app ends with 0" "rc=0" "$(cat "$GFX_DIR/attach-free")"
    assert_contains "a window closed before its surface is freed" "gfx: wrote after close" \
        "$(dev_run "$APP gfx attach-close 320 240")"
    assert_contains "and the board is still up" "up " "$(dev_run uptime)"
    before=$(dev_run "grep PsramFree /proc/meminfo" | tr -dc '0-9')
    for _ in 1 2 3 4 5; do
        dev_once "$APP gfx attach 320 240 30" > /dev/null 2>&1 &
        bg=$!
        pid=$(gfx_pid testapp)
        sleep 1
        [ -n "$pid" ] && dev_run "kill -9 $pid" >/dev/null
        wait "$bg"
    done
    after=$(dev_run "grep PsramFree /proc/meminfo" | tr -dc '0-9')
    if [ -n "$before" ] && [ -n "$after" ] && [ "$((before - after))" -lt 300 ]; then
        espix_pass "an attached surface is given back when its app is killed ($before KB, then $after KB)"
    else
        espix_fail "an attached surface is given back when its app is killed" "$before KB, then $after KB"
    fi

    # A fixed window keeps its size, and goes with its killed process.
    dev_once "$APP gfx fixed 320 240 60; echo rc=\$?" > "$GFX_DIR/fixed" 2>&1 &
    bg=$!
    pid=$(gfx_pid testapp)
    sleep 2
    before=$(gfx_window)
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "drag:$((wx + ww - 1)),$((wy + 100)),-20,0,3" >/dev/null 2>&1
    sleep 1
    assert_eq "a fixed window keeps its size" "$before" "$(gfx_window)"
    [ -n "$pid" ] && dev_run "kill -9 $pid" >/dev/null
    wait "$bg"
    assert_eq "a window goes with its killed process" "" "$(gfx_window)"

    # Size hints, 100 either way of 400x300: an edge stops at the minimum, and maximise at the maximum.
    dev_once "$APP gfx hinted 400 300 60; echo rc=\$?" > "$GFX_DIR/hinted" 2>&1 &
    bg=$!
    pid=$(gfx_pid testapp)
    sleep 2
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "drag:$((wx + ww - 1)),$((wy + 100)),-40,0,5" >/dev/null 2>&1
    sleep 1
    assert_contains "an edge stops at the app's minimum" " 302x328" "$(gfx_window)"
    read -r wx wy ww <<EOF
$(gfx_geom)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 44)),$((wy + 13))" "sleep:1" >/dev/null 2>&1
    assert_contains "and maximise at its maximum" " 0,0 502x428" "$(gfx_window)"
    [ -n "$pid" ] && dev_run "kill -TERM $pid" >/dev/null
    wait "$bg"
    assert_contains "and the app is told each size" "gfx: resize 300x300
gfx: resize 500x400" "$(grep '^gfx: resize' "$GFX_DIR/hinted" | tr -d '\r')"

    # A surface scaled to a window: every pixel of it, at sizes the PPA's sixteenths do not make.
    for size in "320 200 320 240" "640 360 640 400" "640 480 500 375"; do
        dev_once "$APP gfx scaled $size 6" > "$GFX_DIR/scaled" 2>&1 &
        bg=$!
        gfx_pid testapp >/dev/null
        sleep 1
        read -r wx wy ww wh <<EOF
$(gfx_window | sed -E 's/.* (-?[0-9]+),(-?[0-9]+) ([0-9]+)x([0-9]+).*/\1 \2 \3 \4/')
EOF
        assert_eq "a surface fills a window of another size ($size)" "scaled right" \
            "$("$GFX_PY" "$ESPIX_ROOT/tests/lib/gfx_scaled.py" "$ESPIX_HOST" $((wx + 1)) $((wy + 27)) $((ww - 2)) $((wh - 28)) 2>&1)"
        wait "$bg"
    done

    # Two windows from one process: each its own clicks, and closing one leaves the other.
    gfx_at() {   # <title>: x y w of that window
        dev_run "desktop ls" | grep "^window \"$1\"" | sed -E 's/.* (-?[0-9]+),(-?[0-9]+) ([0-9]+)x[0-9]+.*/\1 \2 \3/'
    }
    dev_once "$APP gfx two 320 200 60; echo rc=\$?" > "$GFX_DIR/two" 2>&1 &
    bg=$!
    gfx_pid testapp >/dev/null
    sleep 2
    ls_two=$(dev_run "desktop ls")
    assert_contains "one process opens two windows: the first" 'window "one"' "$ls_two"
    assert_contains "and the second" 'window "two"' "$ls_two"
    read -r wx wy ww <<EOF
$(gfx_at one)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + 11)),$((wy + 37))" >/dev/null 2>&1
    read -r wx wy ww <<EOF
$(gfx_at two)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 16)),$((wy + 13))" "sleep:1" >/dev/null 2>&1
    ls_two=$(dev_run "desktop ls")
    assert_not_contains "closing one window" 'window "two"' "$ls_two"
    assert_contains "leaves the other" 'window "one"' "$ls_two"
    read -r wx wy ww <<EOF
$(gfx_at one)
EOF
    "$GFX_PY" "$GFX_VK" "$ESPIX_HOST" "click:$((wx + ww - 16)),$((wy + 13))" >/dev/null 2>&1
    wait "$bg"
    out=$(tr -d '\r' < "$GFX_DIR/two")
    assert_contains "each window gets its own clicks" "gfx: 1 click 10,10" "$out"
    assert_contains "and its own close" "gfx: 2 close
gfx: 1 close
gfx: end with 0 open" "$out"
    dev_run "desktop stop" >/dev/null
else
    espix_skip "this build has no desktop (CONFIG_ESPIX_DESKTOP): no windows to check"
fi

if [ "$ESPIX_TARGET" = esp32s31 ]; then
    UAPP="$GFX_HOME/uapp-gfx-$ESPIX_WORKER"
    if "$ESPIX_ROOT/tools/espix-cc" -Os -I"$ESPIX_ROOT/components/espix_proc/include" \
           -I"$ESPIX_ROOT/components/espix_display/include" -I"$ESPIX_ROOT/components/espix_audio/include" \
           -o "$GFX_DIR/uapp" "$ESPIX_ROOT/tests/uapp/uapp.c" >/dev/null 2>&1; then
        gfx_stage "$GFX_DIR/uapp" "$UAPP"
        out=$(dev_run "$UAPP gfx")
        assert_contains "a U-mode surface is mapped into the app" "uapp: gfx: 64x48 stride 64 presented" "$out"
        assert_contains "and freeing it unmaps it" "Segmentation fault" "$out"
        assert_not_contains "so nothing is drawn through it after" "still mapped" "$out"

        # What an app holds when it ends is given back: ended on its own, and killed.
        before=$(dev_run "grep PsramFree /proc/meminfo" | tr -dc '0-9')
        for _ in 1 2 3 4 5 6; do
            dev_run "$UAPP gfxkeep" >/dev/null
        done
        dev_once "$UAPP gfxkeep 30" > "$GFX_DIR/keep" 2>&1 &
        bg=$!
        pid=$(gfx_pid "uapp-gfx-$ESPIX_WORKER")
        [ -n "$pid" ] && dev_run "kill -9 $pid" >/dev/null
        wait "$bg"
        after=$(dev_run "grep PsramFree /proc/meminfo" | tr -dc '0-9')
        if [ -n "$before" ] && [ -n "$after" ] && [ "$((before - after))" -lt 300 ]; then
            espix_pass "surfaces and streams an app ends holding are given back ($before KB, then $after KB)"
        else
            espix_fail "surfaces and streams an app ends holding are given back" "$before KB, then $after KB"
        fi

        out=$(dev_run "$UAPP audio 1000")
        case $out in
            *"no sink"*) espix_skip "no audio sink connected" ;;
            *)
                wrote=$(printf '%s\n' "$out" | sed -n 's/.*bytes in \([0-9]*\) ms,.*/\1/p')
                queued=$(printf '%s\n' "$out" | sed -n 's/.* ms, \([0-9]*\) us queued.*/\1/p')
                if [ -n "$wrote" ] && [ -n "$queued" ] && [ "$((wrote + queued / 1000))" -ge 850 ] &&
                   [ "$((wrote + queued / 1000))" -le 1300 ]; then
                    espix_pass "a second of audio is paced by the sink ($wrote ms written, $((queued / 1000)) ms queued)"
                else
                    espix_fail "a second of audio is paced by the sink" "$out"
                fi
                ;;
        esac
        dev_run "rm $UAPP" >/dev/null
    else
        espix_fail "the U-mode probe builds" "tools/espix-cc failed"
    fi
fi

case $gfx_desk_was in *"owner is desktop"*) dev_run "desktop start" >/dev/null ;; esac
case $gfx_vnc_was in *stopped*) dev_run "vnc stop" >/dev/null ;; esac
rm -rf "$GFX_DIR"
