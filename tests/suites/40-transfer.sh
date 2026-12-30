# scp and sftp: the transports, and the refusals that must survive them.
#
# RESOURCES: none -- the device paths carry the worker number, and device.sh
# holds a lock across every scp and sftp, so this never overlaps another
# transfer even when it runs beside another suite.

TMP=$(espix_mktemp_dir)

# The names on the *device* carry the worker number. The no-path case below
# takes its remote name from the local basename, so that one has to be named
# here rather than at the far end.
BLOB="/home/$ESPIX_USER/blob-$ESPIX_WORKER.bin"
NOPATH="nopath-$ESPIX_WORKER.txt"

# A round trip has to be byte-exact, not merely successful.
dd if=/dev/urandom of="$TMP/blob.bin" bs=4096 count=1 2>/dev/null
dev_push "$TMP/blob.bin" "$BLOB" >/dev/null
dev_pull "$BLOB" "$TMP/back.bin" >/dev/null
if cmp -s "$TMP/blob.bin" "$TMP/back.bin"; then
    espix_pass "4KB scp round-trip is byte-identical"
else
    espix_fail "4KB scp round-trip is byte-identical" "the copy differs from the original"
fi

# A larger one keeps moving: lwIP takes a timeout for each packet that is lost, so a driver that drops some stops it for minutes.
# It is kept in RAM, or without PSRAM, as a smaller one in flash.
BIG="/dev/shm/big-$ESPIX_WORKER.bin" big_kb=2048
if ! dev_has_psram; then
    BIG="/tmp/big-$ESPIX_WORKER.bin" big_kb=256
fi
dd if=/dev/urandom of="$TMP/big.bin" bs=1024 count=$big_kb 2>/dev/null
dev_push "$TMP/big.bin" "$BIG" >/dev/null
same=0 slowest=0
for _ in 1 2 3 4 5 6; do
    began=$SECONDS
    dev_pull "$BIG" "$TMP/big.back" >/dev/null
    cmp -s "$TMP/big.bin" "$TMP/big.back" && same=$((same + 1))
    took=$((SECONDS - began))
    [ "$took" -gt "$slowest" ] && slowest=$took
    rm -f "$TMP/big.back"
done
assert_eq "$big_kb KB come back the same, six times" "6" "$same"
[ "$slowest" -le 12 ] && espix_pass "and none of them stops on the way (${slowest} s at most)" ||
    espix_fail "and none of them stops on the way" "one took $slowest s"
dev_run "rm $BIG" >/dev/null 2>&1

# scp with no remote path lands in the home directory, which is the commonest
# invocation and the one that breaks if /home/<user> does not exist.
echo "no-path-marker" > "$TMP/$NOPATH"
dev_push "$TMP/$NOPATH" "" >/dev/null
assert_eq "scp with no remote path lands in the home" "no-path-marker" \
    "$(dev_run "cat /home/$ESPIX_USER/$NOPATH")"

# A new file has its own mode, less what umask 022 takes, so a copied program runs.
PROG="prog-$ESPIX_WORKER"
for mode in 775 640; do
    echo x > "$TMP/$PROG-$mode"
    chmod $mode "$TMP/$PROG-$mode"
    dev_push "$TMP/$PROG-$mode" "" >/dev/null
done
mkdir "$TMP/$PROG-dir" && chmod 750 "$TMP/$PROG-dir"
printf 'mkdir %s-made\nput -r %s/%s-dir\nchmod 700 %s-made\nquit\n' "$PROG" "$TMP" "$PROG" "$PROG" > "$TMP/batch0"
dev_sftp "$TMP/batch0" >/dev/null
modes=$(dev_run "ls -la /home/$ESPIX_USER" | awk -v p="$PROG" 'index($NF, p) == 1 { sub("/$", "", $NF); print $NF, $1 }')
assert_contains "a copied program can be run" "$PROG-775 -rwxr-xr-x" "$modes"
assert_contains "a private file stays private" "$PROG-640 -rw-r-----" "$modes"
assert_contains "a copied folder has its mode" "$PROG-dir drwxr-x---" "$modes"
assert_contains "and sftp's chmod changes a folder's" "$PROG-made drwx------" "$modes"

# sftp is checked against the same rules as the shell.
printf 'get /etc/shadow %s/stolen\nquit\n' "$TMP" > "$TMP/batch"
sftp_out=$(dev_sftp "$TMP/batch")
assert_contains "sftp refuses a root-only file" "Permission denied" "$sftp_out"
if [ -f "$TMP/stolen" ]; then
    espix_fail "sftp wrote no local file for a refused fetch" \
               "$TMP/stolen exists -- the refusal leaked content"
else
    espix_pass "sftp wrote no local file for a refused fetch"
fi

printf 'get /home/%s/%s %s/allowed.txt\nquit\n' "$ESPIX_USER" "$NOPATH" "$TMP" > "$TMP/batch2"
dev_sftp "$TMP/batch2" >/dev/null
assert_eq "sftp fetches a file the user owns" "no-path-marker" \
    "$(cat "$TMP/allowed.txt" 2>/dev/null)"

dev_run "rm $BLOB" >/dev/null 2>&1
dev_run "rm $PROG-775 $PROG-640; rmdir $PROG-dir $PROG-made" >/dev/null 2>&1
dev_run "rm /home/$ESPIX_USER/$NOPATH" >/dev/null 2>&1
rm -rf "$TMP"
