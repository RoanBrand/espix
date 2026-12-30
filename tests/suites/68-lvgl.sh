# LVGL as a shared library (tools/build-lvgl-so.sh, docs/USER-MODE.md): an app built against
# /lib/liblvgl.so.9 draws with it, with no screen, and two at once share its one loaded copy.
#
# RESOURCES: none -- the binary carries the worker number.

if ! dev_has_psram; then
    espix_skip "no PSRAM: libraries cannot be loaded"
    return 0
fi
LV_DIR=$(mktemp -d)
LVT="/home/$ESPIX_USER/lvtest-$ESPIX_WORKER"
if ! cmake -S "$ESPIX_ROOT/tests/lvgl" -B "$LV_DIR" -DCMAKE_TOOLCHAIN_FILE="$ESPIX_ROOT/cmake/espix-uapp.cmake" \
        -DESPIX_TARGET="$ESPIX_TARGET" > "$LV_DIR/build.log" 2>&1 ||
   ! cmake --build "$LV_DIR" -j 4 >> "$LV_DIR/build.log" 2>&1; then
    espix_fail "the LVGL test app builds against the shared library" "$(tail -5 "$LV_DIR/build.log")"
    rm -rf "$LV_DIR"
    return 0
fi
lv_loads() {
    dev_run "dmesg" | grep -c "/lib/liblvgl.so.9 loaded"
}
dev_install "$ESPIX_ROOT/build-lvgl-$ESPIX_TARGET/liblvgl.so.staged" /lib/liblvgl.so.9 644 >/dev/null
dev_push "$LV_DIR/lvtest" "$LVT" >/dev/null
dev_run "chmod +x $LVT" >/dev/null

draw_out=$(dev_run "$LVT draw; echo rc=\$?")
assert_contains "an app draws with /lib/liblvgl.so.9" "pixels of text" "$draw_out"
assert_contains "and the text is there" "rc=0" "$draw_out"

if [ "$ESPIX_TARGET" = esp32s31 ]; then
    lv_line=$(dev_run "$LVT dl" | grep "/lib/liblvgl.so.9 at")
    assert_contains "liblvgl.so is loaded by name, in the libraries' window" "/lib/liblvgl.so.9 at 0x7" "$lv_line"
fi
loads_before=$(lv_loads)
dev_once "$LVT hold 4" > "$LV_DIR/hold" 2>&1 & lv_holder=$!
sleep 2
[ "$ESPIX_TARGET" = esp32s31 ] && lv2_line=$(dev_run "$LVT dl" | grep "/lib/liblvgl.so.9 at")
draw2_out=$(dev_run "$LVT draw; echo rc=\$?")
wait "$lv_holder"
loads_after=$(lv_loads)
if [ "$ESPIX_TARGET" = esp32s31 ]; then
    assert_eq "two apps at once map one liblvgl.so, at one base" "$lv_line" "$lv2_line"
fi
if [ -n "$loads_before" ] && [ -n "$loads_after" ] && [ $((loads_after - loads_before)) -le 1 ]; then
    espix_pass "and it is loaded once for both ($((loads_after - loads_before)) loads)"
else
    espix_fail "and it is loaded once for both" "loads before $loads_before, after $loads_after"
fi
assert_contains "each draws with it" "rc=0" "$draw2_out"
assert_contains "the first among them" "pixels of text" "$(cat "$LV_DIR/hold")"

dev_run "rm $LVT" >/dev/null
rm -rf "$LV_DIR"
