# Processes and the app ABI, through the test app.
#
# RESOURCES: none -- its /tmp paths carry the worker number, and the test app
# is staged once by the runner rather than by each suite that wants it.

if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi
espix_pass "test app is present and current"

# Everything this suite makes on the device carries the worker number, so a
# second copy of it running beside this one is invisible to it.
APPTXT=/tmp/espix-app-$ESPIX_WORKER.txt

APP="/home/$ESPIX_USER/testapp"

# argv, which is the whole reason a loaded app is more than a script.
argv_out=$(dev_run "$APP argv one two")
assert_contains "argc counts the app's own name" "argc 4" "$argv_out"
assert_contains "argv[0] is the app path"        "argv[0] $APP" "$argv_out"
assert_contains "arguments arrive in order"      "argv[2] one"  "$argv_out"

# Exit status has to come from its own connection: the shell has no $?.
assert_status "an app's exit status reaches the client" 7 dev_status "$APP exit 7"
assert_status "and zero is zero"                        0 dev_status "$APP exit 0"

# The library exit path, which is a different path from the return above: the
# app's libc, then the exit syscall. The assertions that follow each one are
# also the evidence that the board survived it.
assert_status "exit() reaches the client" 5 dev_status "$APP exitcall 5"
assert_contains "and says so on the way out" "calling exit(5)" \
    "$(dev_run "$APP exitcall 5")"

assert_status "_Exit() reaches the client" 6 dev_status "$APP _Exit 6"

# 128 + SIGABRT.
assert_status "abort() reports 128 + SIGABRT" 134 dev_status "$APP abort"

# assert() is the one a symbol override could not have fixed on its own: a
# failing assert calls the *firmware's* __assert_func, which calls the
# firmware's abort at its own link time. __assert_func is claimed by the same
# table, so the wording is newlib's and the status is the same 134.
assert_status "a failing assert reports 128 + SIGABRT" 134 dev_status "$APP assert"
assert_contains "and prints newlib's own wording" "assertion" \
    "$(dev_run "$APP assert" 2>&1)"

# The whole point, and what the three above depend on being true afterwards.
assert_contains "the device is still up after all four" "espix" \
    "$(dev_run uname)"

# The file ABI: an app reaching the filesystem through libc, checked by espix.
dev_run "rm $APPTXT" >/dev/null 2>&1
assert_contains "an app can create a file" "ok" \
    "$(dev_run "$APP write $APPTXT hello-from-app")"
assert_contains "and read it back" "[hello-from-app]" \
    "$(dev_run "$APP read $APPTXT")"

# Permissions apply to apps exactly as to builtins -- checking in the shell
# alone would be a boundary you step around by running a program.
assert_contains "an app is refused /etc/shadow too" "EACCES" \
    "$(dev_run "$APP probe /etc/shadow")"
assert_contains "an app can read a world-readable file" "ok" \
    "$(dev_run "$APP probe /etc/hostname")"

# ps sees the processes that ran.
assert_contains "ps lists finished processes" "testapp" "$(dev_run 'ps')"

dev_run "rm $APPTXT" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# Confinement: `confine <dir> <cmd>` -- the process may not name a path outside
# <dir>, and gets ENOENT rather than EACCES so it cannot map the filesystem by
# probing one path at a time.
#
# The controls matter as much as the checks. /etc/hostname is world-readable and
# is asserted readable above, so if the confined probe fails it is confinement
# doing it and not permissions -- otherwise this suite would pass just as well
# against a root that did nothing.
# ---------------------------------------------------------------------------

JAIL=/tmp/espix-jail-$ESPIX_WORKER
dev_run "rm $JAIL/inside.txt" >/dev/null 2>&1
dev_run "rm -r $JAIL"         >/dev/null 2>&1
dev_run "mkdir $JAIL"         >/dev/null 2>&1

assert_contains "a confined app reads a file inside its root" "ok" \
    "$(dev_run "confine $JAIL $APP write $JAIL/inside.txt hello")"

assert_contains "a confined app cannot see outside it" "ENOENT" \
    "$(dev_run "confine $JAIL $APP probe /etc/hostname")"

# The binary itself lives outside the root, which is not a loophole: it is read
# before the process exists, exactly where execve(2) draws the same line.
assert_contains "and the binary may live outside the root" "argc" \
    "$(dev_run "confine $JAIL $APP argv")"

# chmod does not enter the VFS -- abi_fs.c resolves its own paths and calls
# espix_fs_chmod() directly, because IDF's chmod is a stub. So the root has to
# be checked separately in espix_fs_admin_check(), and for exactly one commit it
# was not. This is that regression.
#
# The target has to be a file the app *could* chmod when unconfined, or the
# check proves nothing: an earlier version of this aimed at /etc/hostname, which
# is root-owned, so the confined chmod failed on permissions and would have
# passed just as happily with the root bypassed. Hence the control below -- the
# same call, the same file, differing only in the confinement.
OUTSIDE=/tmp/espix-outside-$ESPIX_WORKER.txt
dev_run "rm $OUTSIDE" >/dev/null 2>&1
dev_run "$APP write $OUTSIDE owned-by-the-app" >/dev/null 2>&1

assert_contains "control: unconfined, the app may chmod its own file" \
    "chmod $OUTSIDE ok" \
    "$(dev_run "$APP chmod $OUTSIDE 0644")"

assert_not_contains "chmod is not a way out of the root" \
    "chmod $OUTSIDE ok" \
    "$(dev_run "confine $JAIL $APP chmod $OUTSIDE 0600")"

dev_run "rm $OUTSIDE" >/dev/null 2>&1

# A root that is not there gives the process nothing at all, so say so rather
# than starting something that cannot reach anything.
assert_contains "confine refuses a directory that does not exist" "not a directory" \
    "$(dev_run "confine $JAIL/nope $APP argv" 2>&1)"
assert_contains "confine refuses a file"                          "not a directory" \
    "$(dev_run "confine $JAIL/inside.txt $APP argv" 2>&1)"

dev_run "rm $JAIL/inside.txt" >/dev/null 2>&1
dev_run "rm -r $JAIL"         >/dev/null 2>&1

# ---------------------------------------------------------------------------
# The app arena (R-P1.2). An app's malloc() now comes from PSRAM the process
# owns, and both a clean exit and a hard kill give all of it back. This is the
# Doom leak in miniature: two runs used to leave 571 KB of a 13.2 MB pool free,
# and only a reboot returned the rest.
#
# The measurement is PSRAM free, not the table: a slot whose accounting was
# zeroed would look identical after a kill however much memory it still held.
# ---------------------------------------------------------------------------

# PSRAM free in KB -- column 4 of the psram row of 'free'.
psram_free_kb() { dev_run free | awk '$1 == "psram" { print $4 }'; }

# The 1-based index of a named column in ps's header, so a column that moves is
# one edit here rather than a silent wrong read in several places. It was a
# silent wrong read once already: CPU% moved to the last column (R-P4.5) and
# these two hard-coded indices kept reading whatever had shifted into their
# place.
ps_col() {
    dev_run ps | head -1 |
        awk -v want="$1" '{ for (i = 1; i <= NF; i++) if ($i == want) { print i; exit } }'
}

# The live arena bytes of the backgrounded test app, from the HEAP column of
# 'ps'; empty if it is not listed.
app_heap_bytes() {                    # <pid>
    # The index first, on its own line: dev_run owns one shared session, and
    # nesting one inside another's pipeline races them for the same FIFOs. By
    # pid, because another testapp may still be running.
    local c
    c=$(ps_col HEAP)
    dev_run ps | awk -v c="$c" -v p="$1" '$1 == p { print $c; exit }'
}

app_running() {
    dev_run ps | sed -n '1,/^finished:/p' | grep -q "$1 testapp"
}

wait_app_gone() {
    local i
    for i in 1 2 3 4 5 6 7 8 9 10; do
        app_running "$1" || return 0
        sleep 1
    done
    return 1
}

assert_contains "ps has an arena column" "HEAP" "$(dev_run ps | head -1)"

base=$(psram_free_kb)
if [ -z "$base" ]; then
    espix_fail "free reports PSRAM" "no psram row"
    return 0
fi
espix_pass "free reports PSRAM free ($base KB)"

# --- a hard kill returns the arena -----------------------------------------

pid=$(dev_run "$APP hold 300 2000000 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -z "$pid" ]; then
    espix_fail "the hold app is backgrounded and reports its pid" "no [pid] line"
    return 0
fi

sleep 3
heap=$(app_heap_bytes "$pid")
if [ -n "$heap" ] && [ "$heap" -ge 1000000 ] 2>/dev/null; then
    espix_pass "ps shows the app's live arena (HEAP $heap bytes)"
else
    espix_fail "ps shows the app's live arena" "HEAP read '$heap'"
fi

held=$(psram_free_kb)
if [ -n "$held" ] && [ $((base - held)) -ge 1000 ]; then
    espix_pass "and PSRAM free fell with it ($base KB -> $held KB)"
else
    espix_fail "PSRAM free falls when an app holds memory" \
        "base ${base}K, holding ${held}K"
fi

dev_run "kill -9 $pid" >/dev/null
wait_app_gone "$pid" || espix_fail "the killed process leaves the table" \
    "pid $pid still running"

sleep 2
back=$(psram_free_kb)
if [ -n "$back" ] && [ $((base - back)) -le 1024 ]; then
    espix_pass "kill -9 returns the arena to PSRAM ($held KB -> $back KB, base $base KB)"
else
    espix_fail "kill -9 returns the arena to PSRAM" \
        "base ${base}K, holding ${held}K, after kill ${back}K"
fi

# --- a request too large for the first region makes a second ----------------

base2=$(psram_free_kb)
out=$(dev_run "$APP hold 0 524288 2097152")
assert_contains "an app holds blocks that need two arena regions" \
    "held 2 block(s)" "$out"

sleep 2
back2=$(psram_free_kb)
if [ -n "$back2" ] && [ $((base2 - back2)) -le 1024 ]; then
    espix_pass "both regions are returned on a clean exit (${base2}K -> ${back2}K)"
else
    espix_fail "both regions are returned on a clean exit" \
        "PSRAM free fell from ${base2}K to ${back2}K"
fi


# --- a free from a thread that has no espix slot ---------------------------
#
# The one arena path that cannot be reasoned about from the main task. The
# thread is not the process, so espix_proc_self() finds no slot and the region
# has to be found by address alone; without that walk this free would reach the
# global heap on a region pointer -- corruption, not a leak.

base3=$(psram_free_kb)
out=$(dev_run "$APP holdthread 1048576")
assert_contains "a free from the app's own thread finds the arena" \
    "freed in a thread" "$out"

sleep 1
back3=$(psram_free_kb)
if [ -n "$back3" ] && [ $((base3 - back3)) -le 1024 ]; then
    espix_pass "and the arena is still returned (${base3}K -> ${back3}K)"
else
    espix_fail "a thread free leaves the arena intact" \
        "PSRAM free ${base3}K -> ${back3}K"
fi

assert_contains "the device survives a thread free" "espix" \
    "$(dev_run uname)"


# --- the request list must never fail an ordinary allocation ---------------
#
# Each region is one fixed-size heap, so a request that will not fit beside an
# earlier block takes a region of its own, and the list of regions has no fixed
# size: small allocations share a region, large ones get as many as they need,
# and all of it is reclaimed at exit.

out=$(dev_run "$APP hold 0 1000 1000 1000 1000 1000 1000 1000 1000")
assert_contains "eight small allocations share one arena region" \
    "held 8 block(s), 8000 bytes" "$out"

out=$(dev_run "$APP hold 0 700000 700000 700000 700000 700000")
assert_contains "five large allocations, a region each, all succeed" \
    "held 5 block(s), 3500000 bytes" "$out"

base4=$(psram_free_kb)
out=$(dev_run "$APP hold 0 300000 300000 300000 300000 300000 300000 300000 300000 300000 300000")
assert_contains "many regions are tracked, with no fixed list to exhaust" \
    "held 10 block(s), 3000000 bytes" "$out"

sleep 2
back4=$(psram_free_kb)
if [ -n "$back4" ] && [ $((base4 - back4)) -le 1024 ]; then
    espix_pass "and the arena's regions still come back (${base4}K -> ${back4}K)"
else
    espix_fail "the arena's regions come back after many allocations" \
        "PSRAM free ${base4}K -> ${back4}K"
fi



# --- an app that never frees still gives everything back --------------------
#
# The case the arena exists for, and the one a test has to prove directly: the
# app deliberately exits holding three blocks it never frees. Before R-P1.2
# nothing recorded what an app took, so this memory was gone until a reboot.

base5=$(psram_free_kb)
out=$(dev_run "$APP leak 1048576 1048576 524288")
assert_contains "an app can exit without freeing what it holds" \
    "leaked 2621440 bytes" "$out"

sleep 2
back5=$(psram_free_kb)
if [ -n "$back5" ] && [ $((base5 - back5)) -le 1024 ]; then
    espix_pass "and the arena reclaims every byte (${base5}K -> ${back5}K)"
else
    espix_fail "the arena reclaims an app's leaked memory" \
        "PSRAM free ${base5}K -> ${back5}K"
fi



# --- memory an app's *thread* allocates belongs to the process too ----------
#
# R-P1.10. A thread is a different FreeRTOS task from the one that entered
# app_main(), so the allocator used to find no process for it and its malloc()
# went to the global heap -- unowned, and still there after the process ended.
# The command allocates in a thread, never frees, and returns.

base6=$(psram_free_kb)
out=$(dev_run "$APP leakthread 1048576")
assert_contains "a thread can allocate and never free it" \
    "thread done, process returning without freeing" "$out"

sleep 2
back6=$(psram_free_kb)
if [ -n "$back6" ] && [ $((base6 - back6)) -le 1024 ]; then
    espix_pass "and the process's arena reclaims what its thread took (${base6}K -> ${back6}K)"
else
    espix_fail "the arena reclaims a thread's allocation" \
        "PSRAM free ${base6}K -> ${back6}K"
fi



# --- threads can coordinate, and a thread can talk -------------------------
#
# Four threads each add to one counter under a mutex, so the total checks
# mutual exclusion rather than arithmetic. Before this, the mutex did not
# resolve at all -- an app calling pthread_mutex_lock failed to *load* -- and a
# thread's printf went to the UART instead of the session.

out=$(dev_run "$APP threaded 5000")
assert_contains "a thread's output reaches the session" \
    "thread running for 5000" "$out"
assert_contains "four threads share a counter under a mutex" \
    "counter 20000 after 4 thread(s) x 5000" "$out"
assert_contains "the main thread has an identity too" "the main thread is its own" "$out"
assert_contains "locks between threads and between processes are as Linux's" "sync: 59 of 59" "$(dev_run "$APP sync")"
out=$(dev_run "$APP atomics")
assert_contains "atomics on two cores all count" "every change counts" "$out"
assert_contains "and none loses another's store" "atomics: 0 stores lost" "$out"
assert_contains "busy threads share the processor with it" "never kept waiting" "$(dev_run "$APP shared")"
assert_eq "and leaving with pthread_exit, leaves the process to its threads" "still here after main
rc=0" "$(dev_run "$APP mainexit; echo rc=\$?")"
assert_contains "and the device is still up" "espix" "$(dev_run uname)"


# --- dup/dup2/fcntl(F_DUPFD): a second descriptor for one open file --------
#
# R-P1.8. A duplicate is another descriptor for the same open file: the offset
# is shared, closing one does not close the file, and the file goes when the
# last does. The command checks all of that itself and reopens at the end, so
# its exit status is the assertion and the summary line is the evidence.

DUPFILE=/tmp/espix-dup-$ESPIX_WORKER.txt
dev_run "rm $DUPFILE" >/dev/null 2>&1

assert_status "dup/dup2/F_DUPFD share one open file correctly" 0 \
    dev_status "$APP dup $DUPFILE"
assert_contains "and the run leaves no descriptor behind" "dup ok:" \
    "$(dev_run "$APP dup $DUPFILE")"

# dup2 onto a number the app did not open: its table is its own, so its stdin is replaced, as on Linux.
assert_contains "dup2 onto an app's own stdin replaces it" "dup2 onto 0: rc=0" \
    "$(dev_run "$APP dup $DUPFILE onto 0")"

dev_run "rm $DUPFILE" >/dev/null 2>&1

# A device's and a /proc file's descriptors duplicate as a file's do, which is what daemon() and posix_spawn's
# /dev/null onto a stream need.
out=$(dev_run "$APP dupdev")
assert_contains "/dev/null dups onto stdin" "/dev/null onto 0 rc=0 errno=0" "$out"
assert_contains "and stdin then reads its end" "stdin reads 0" "$out"
assert_contains "a /proc file's dup shares its offset and outlives the first close" \
    "offset shared 1, open after the first close 1" "$out"
if [ "$ESPIX_TARGET" = esp32s31 ]; then
    assert_contains "fork copies a device's descriptor" "fork holding /dev/null rc=0 errno=0" "$out"
fi

# The ABI itself: raw calls, with Linux's literal numbers for every flag, signal, errno and structure.
out=$(dev_run "$APP linuxabi /tmp")
assert_contains "the system calls take and give Linux's values" "as on Linux, 0 not" "$out"
assert_not_contains "each of them" "linuxabi: FAIL" "$out"

# Libc's calls over several buffers, statvfs, and strsep's empty last field.
out=$(dev_run "$APP iov")
assert_contains "writev and readv keep each buffer's part" "iov: writev 6, readv 6: one|two" "$out"
assert_contains "so do sendmsg and recvmsg, with the sender" "iov: sendmsg 6, recvmsg 6: one|two, from itself 1" "$out"
assert_contains "statvfs gives the root's size" "iov: statvfs 0, size 1" "$out"
assert_contains "strsep's empty last field is a string" "last field empty" "$out"
assert_contains "getline ends with -1, each line whole" "getline 16 1 3 -1 -1" "$(printf '%s' "$out" | tr -d '\r')"
assert_contains "open_memstream grows, and can be written over" "memstream 0 5000 5000 0999 4 over" "$out"

# mmap, munmap, mprotect, msync, madvise: by pages on the S31, by heap blocks without an MMU.
assert_contains "the mapping calls keep their contract" "mmap ok" "$(dev_run "$APP mmap /tmp")"
assert_contains "exec keeps the process, its plain descriptors and ignored signals" \
    "execd: pid same, kept open, cloexec closed, handler default, ignored kept, env passed" \
    "$(dev_run "$APP exec /tmp")"
assert_contains "and twenty in a row each replace the last" "execn: done" "$(dev_run "$APP execn 20")"
assert_contains "vfork's child exits, execs, is killed or faults alone; spawn, system, popen, from two threads" \
    "vfork ok" "$(dev_run "$APP vfork")"
VFK=/tmp/espix-vfk-$ESPIX_WORKER
vfk_out=$(dev_run "rm -f $VFK; $APP vforkhold 2 $VFK; echo rc=\$?; sleep 5; cat $VFK; rm -f $VFK")
assert_contains "a vfork's parent killed by its child ends as killed" "rc=137" "$vfk_out"
assert_contains "and the child, on its memory, carries on to the end" "survived" "$vfk_out"
assert_not_contains "and the parent never runs again" "parent resumed" "$vfk_out"

# An app's libc state is its own: two at once, each sleeping while the other changes it.
opts_out=$(dev_run "$APP opts -a A -s 2 -b B & $APP opts -a C -b D; wait")
assert_contains "getopt's state is each app's own" "opts: a=A b=B optind=7" "$opts_out"
assert_contains "and the other's too" "opts: a=C b=D optind=5" "$opts_out"
tz_out=$(dev_run "$APP tz UTC-2 2 & $APP tz UTC+5 0; wait")
assert_contains "TZ is each app's own" "tz UTC-2: 14:00" "$tz_out"
assert_contains "and the other's too" "tz UTC+5: 07:00" "$tz_out"
assert_eq "atexit handlers run on exit(), last first" \
    "atexit: registered atexit: first atexit: second" "$(dev_run "$APP atexit exit" | tr '\n' ' ' | sed 's/ $//')"
assert_eq "and on a return from main" \
    "atexit: registered atexit: first atexit: second" "$(dev_run "$APP atexit return" | tr '\n' ' ' | sed 's/ $//')"
# The same libc linked whole (-static): its state is the app's own there too.
SAPP="/home/$ESPIX_USER/testapp-static"
if dev_status "ls $SAPP"; then
    assert_contains "a -static app's getopt state is its own" "opts: a=A b=B optind=5" \
        "$(dev_run "$SAPP opts -a A -b B")"
    assert_eq "and its atexit handlers run" "atexit: registered atexit: first atexit: second" \
        "$(dev_run "$SAPP atexit exit" | tr '\n' ' ' | sed 's/ $//')"
else
    espix_skip "a -static app's getopt state is its own: no testapp-static (make test-app)"
fi

# An app built for another ABI is refused at exec, by its note, before it can make the wrong syscalls.
abi_dir=$(espix_mktemp_dir)
if "$ESPIX_PYTHON" - "$ESPIX_ROOT/fsroot/home/$ESPIX_USER/testapp" "$abi_dir/old" <<'PY'
import sys
b = bytearray(open(sys.argv[1], 'rb').read())
i = b.find(b'\x06\0\0\0\x18\0\0\0\x01\0\0\0espix\0\0\0')     # .note.espix's header and name; the version follows
if i < 0:
    sys.exit(1)
v = int.from_bytes(b[i + 20:i + 24], 'little')
if v < 2:
    sys.exit(1)
b[i + 20:i + 24] = (v - 1).to_bytes(4, 'little')
open(sys.argv[2], 'wb').write(b)
PY
then
    old="/home/$ESPIX_USER/testapp-abi2-$ESPIX_WORKER"
    dev_push "$abi_dir/old" "$old" >/dev/null
    assert_contains "an app built for an older ABI is refused at exec" "built for an older espix" \
        "$(dev_run "chmod 755 $old; $old exit 0" 2>&1)"
    dev_run "rm $old" >/dev/null
else
    espix_skip "an app built for an older ABI is refused at exec: no ABI note in the test app"
fi
rm -rf "$abi_dir"

# libc's own lock is each app's: one killed holding it leaves every other app's libc alone.
pid=$(dev_run "$APP libclock &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -n "$pid" ]; then
    sleep 1
    dev_run "kill -9 $pid" >/dev/null
    assert_eq "an app killed holding libc's lock stops no other app" \
        "atexit: registered atexit: first atexit: second" "$(dev_run "$APP atexit exit" | tr '\n' ' ' | sed 's/ $//')"
else
    espix_fail "an app killed holding libc's lock stops no other app" "no [pid] line"
fi

assert_eq "long double maths, and printing it" \
    "longdouble: 1.414214 0.909297426825682 -2.18503986326152 floorl 7 fmodl 1.5 powl 56.25 longdouble: 1 -0.01" \
    "$(dev_run "$APP longdouble" | tr '\n' ' ' | sed 's/ $//')"
assert_eq "clock() counts as CLOCKS_PER_SEC says" "clock: ok" "$(dev_run "$APP clock")"

# --- the process tree: a shell is a process, and an app is its child -------
#
# The shell this suite talks through is the parent of what it starts; the app
# is a job of its own (its own group) in the shell's session. Over SSH the shell
# is the connection's task, which keeps the sshd:conn name.

assert_contains "ps has a parent column" "PPID" "$(dev_run ps | head -1)"

ids=$(dev_run "$APP ids")
ids_pid=$(printf '%s' "$ids" | sed -n 's/.*pid=\([0-9]*\) ppid.*/\1/p')
ids_ppid=$(printf '%s' "$ids" | sed -n 's/.*ppid=\([0-9]*\).*/\1/p')
ids_pgrp=$(printf '%s' "$ids" | sed -n 's/.*pgrp=\([0-9]*\).*/\1/p')
ids_sid=$(printf '%s' "$ids" | sed -n 's/.*sid=\([0-9]*\).*/\1/p')
if [ -n "$ids_ppid" ] && [ "$ids_ppid" -gt 0 ] 2>/dev/null; then
    espix_pass "an app has a parent ($ids_ppid)"
    assert_eq "and the parent is its shell" "sshd:conn" \
        "$(dev_run ps | awk -v p="$ids_ppid" '$1 == p { print $2; exit }')"
else
    espix_fail "an app has a parent" "got: $ids"
fi
assert_eq "\$\$ is the shell's pid" "$ids_ppid" "$(dev_run 'echo $$')"
assert_eq "an app is a job of its own" "$ids_pid" "$ids_pgrp"
assert_eq "in its shell's session" "$ids_ppid" "$ids_sid"

pid=$(dev_run "$APP hold 60 1000 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -z "$pid" ]; then
    espix_fail "an app can be listed for its parent" "no [pid] line"
else
    sleep 1
    ppid_idx=$(ps_col PPID)
    ppid_col=$(dev_run ps | awk -v c="$ppid_idx" -v p="$pid" '$1 == p { print $c; exit }')
    assert_eq "ps shows the same parent" "$ids_ppid" "$ppid_col"
    dev_run "kill -9 $pid" >/dev/null
fi

assert_contains "a shell cannot be signalled" "cannot be signalled" \
    "$(dev_run "kill -TERM $ids_ppid" 2>&1)"

# kill -9 while an app is still loading: the loader holds the filesystem's locks, so the app
# leaves once it is loaded rather than being deleted holding them.
for _ in 1 2 3 4 5; do
    lpid=$(dev_run "$APP exit 0 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
    [ -n "$lpid" ] && dev_run "kill -9 $lpid" >/dev/null
done
sleep 2
assert_contains "a kill during loading leaves logins and the filesystem working" \
    "$(dev_run 'cat /etc/hostname')" "$(dev_once 'cat /etc/hostname')"

# A builtin is a process too: a child of its shell, in a group of its own.
bpid=$(dev_run 'sleep 20 &' | sed -n 's/^\[\([0-9][0-9]*\)\] sleep.*/\1/p')
if [ -n "$bpid" ]; then
    brow=$(dev_run ps | awk -v p="$bpid" '$1 == p')
    assert_contains "a backgrounded builtin is listed by ps" "sleep" "$brow"
    assert_eq "and its parent is the shell" "$ids_ppid" \
        "$(printf '%s' "$brow" | awk -v c="$(ps_col PPID)" '{ print $c }')"
    dev_run "kill -INT $bpid" >/dev/null
    sleep 1
    assert_eq "and SIGINT ends it" "" \
        "$(dev_run ps | sed -n '1,/^finished:/p' | awk -v p="$bpid" '$1 == p')"
else
    espix_fail "a backgrounded builtin reports its pid" "$(dev_run 'sleep 1 &')"
fi
# sudo runs its command inside its own process, on a PSRAM stack; one that maps
# flash still gets a process with an internal stack. On sudo's own, `sudo
# coredump` and `sudo upgrade` asserted in the cache freeze and reset the board.
assert_contains "sudo can run a command that maps flash" "core dump" \
    "$(dev_run 'sudo coredump')"
# espix's own tasks are processes too (R-P8.5): the supervisor is init, pid 1,
# and a login's socket reader is a thread of the login.
pslist=$(dev_run ps | sed -n '1,/^finished:/p')
assert_eq "init is pid 1" "init" \
    "$(printf '%s' "$pslist" | awk '$1 == 1 { print $2; exit }')"
assert_eq "no espix task is left without a pid" "" \
    "$(printf '%s' "$pslist" | awk '$1 == "-" && $2 ~ /^(espix:|usb:|sshd|init)/')"
assert_eq "a login's reader is its thread" "$ids_ppid" \
    "$(printf '%s' "$pslist" | awk -v c="$(ps_col PPID)" '$2 == "{sshd:rx}" && $c == '"$ids_ppid"' { print $c; exit }')"
# /proc/<pid>: a directory per process, with status and its threads under task.
assert_contains "/proc lists a directory per process" "1" \
    "$(dev_run 'ls -1 /proc' | awk '$0 == 1')"
assert_contains "and init's status names it" "Name:	init" \
    "$(dev_run 'cat /proc/1/status')"
st=$(dev_run "cat /proc/$ids_ppid/status")
assert_contains "a login's status says it is a shell" "Kind:	shell" "$st"
assert_contains "and names its parent" "PPid:	$(dev_run ps | awk '$2 == "sshd" { print $1; exit }')" "$st"
rx=$(printf '%s' "$pslist" | awk '$2 == "{sshd:rx}" && $NF != "" { print $1 }' |
     while read -r t; do dev_run "ls -1 /proc/$ids_ppid/task" | grep -qx "$t" && echo "$t"; done | head -1)
if [ -n "$rx" ]; then
    espix_pass "and its task directory lists its reader ($rx)"
    assert_contains "whose status names it" "Name:	sshd:rx" \
        "$(dev_run "cat /proc/$ids_ppid/task/$rx/status")"
else
    espix_fail "a login's task directory lists its reader" \
        "$(dev_run "ls -1 /proc/$ids_ppid/task")"
fi
assert_contains "type names a shell builtin" "cd is a shell builtin" \
    "$(dev_run 'type cd')"
assert_contains "and a command run as a process" "ls is a command" \
    "$(dev_run 'type ls')"


# --- a finished process leaves the table, and the log keeps the record ------
#
# R-P1.5. A finished process used to keep its slot, so history competed with
# concurrency inside a 12-slot table, and espix_proc_find() still answered for
# a process that was gone -- `kill` could signal it. Now the slot is released
# the moment the process finishes and the completed log is the only record:
# kill(2) answers ESRCH, and ps still shows what ran, from the log.

# The log is bounded: eight entries, however many processes have finished.
# Count only real finished rows -- column 3 is the state -- so a backgrounded
# app's output arriving in the same session cannot inflate the count.
hist=$(dev_run ps | sed -n '/^finished:/,$p' | awk '$3 ~ /^(exit|fault|kill)$/' | wc -l | tr -d ' ')
if [ "$hist" -ge 1 ] && [ "$hist" -le 8 ]; then
    espix_pass "ps history is bounded by the completed log ($hist entries)"
else
    espix_fail "ps history is bounded by the completed log" "read '$hist' rows"
fi

# A process that has finished is not signallable -- its slot is gone. The pid
# comes from the completed log rather than from racing a backgrounded app: the
# foreground run is reaped by the shell and stays listed in the log, so this is
# deterministic and costs three round trips instead of a poll loop.
gone=$(dev_run "$APP exit 0; ps" | sed -n '/^finished:/,$p' | awk '$2 == "testapp" { p = $1 } END { print p }')
if [ -z "$gone" ]; then
    espix_fail "a finished process stops being signallable" "no testapp pid in the log"
else
    out=$(dev_run "kill -9 $gone" 2>&1)
    assert_contains "a finished process is not signallable" "no such process" "$out"
fi

assert_contains "and the device is still up" "espix" "$(dev_run uname)"

# --- a finished process is torn down by the reaper -------------------------
#
# R-P1.6. A process no longer deletes itself: it hands the slot to the reaper,
# which runs the teardown and deletes the task, so prvDeleteTCB -- the PSRAM
# stack free and the newlib reent reclaim -- happens on a normal stack instead
# of the idle task's small one. What it must not do is leave the task parked
# in the scheduler's list, so after a run nothing named testapp is a task.

dev_run "$APP exit 0" >/dev/null 2>&1

# Waiting rather than asking once. The process parks itself and the reaper
# deletes the task, which is asynchronous by design (R-P1.6) and later still
# when the device is occupied. A single read measured the reaper's scheduling
# rather than whether it ever ran, and under a parallel run it read as a leak.
left=1
for _ in 1 2 3 4 5 6 7 8 9 10; do
    left=$(dev_run ps | sed -n '1,/^finished:/p' | grep -c 'testapp')
    [ "$left" = 0 ] && break
    sleep 1
done
assert_eq "a finished process is deleted by the reaper" "0" "$left"

# One process, one name (R-P7.6): the live table prints the process name, so a
# running app and its finished entry agree, and awk on the NAME column works
# across both states.
pid=$(dev_run "$APP hold 60 1000 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -z "$pid" ]; then
    espix_fail "a live app and its finished entry share a name" "no pid"
else
    live=$(dev_run ps | sed -n '1,/^finished:/p' | awk -v p="$pid" '$1 == p { print $2; exit }')
    # Polled from the kill on: the reaper records it a moment after, and load pushes it out of
    # ps's last 8 if the check waits long.
    dev_run "kill -9 $pid" >/dev/null 2>&1
    ended=""
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        ended=$(dev_run ps | sed -n '/^finished:/,$p' | awk -v p="$pid" '$1 == p { print $2; exit }')
        [ -n "$ended" ] && break
        sleep 0.2
    done
    assert_eq "a live app reads as its process name" "testapp" "$live"
    assert_eq "and its finished entry agrees" "testapp" "$ended"
fi

# timeout: run a program with a limit, and reuse the foreground wait. R-P2.11.
if dev_testapp_present; then
    assert_status "timeout ends a command that overruns" 124 \
        dev_status "timeout 1 $APP hold 60 1000"
    assert_status "and passes a command that finishes through" 7 \
        dev_status "timeout 5 $APP exit 7"
    assert_status "timeout 0 means no limit" 0 \
        dev_status "timeout 0 $APP exit 0"
    assert_status "timeout reports an unknown program" 127 \
        dev_status 'timeout 1 no-such-program-at-all'
    assert_status "timeout refuses bad arguments" 125 dev_status 'timeout'
else
    espix_skip "timeout tests need the test app"
fi

# strace: a program's system calls, as text on its stderr or in a file.
TRACE=/tmp/trace-$ESPIX_WORKER.txt
traced=$(dev_run "strace $APP read /etc/hostname")
assert_contains "strace writes a call with its arguments" 'openat(AT_FDCWD, "/etc/hostname", O_RDONLY' "$traced"
assert_contains "and what a read brought" "$(dev_run "cat /etc/hostname")\\n\", " "$traced"
assert_contains "a call that failed says why" '"/no/such", O_RDONLY, 0) = -1 (No such file or directory)' \
    "$(dev_run "strace $APP read /no/such")"
assert_status "the status is the program's" 7 dev_status "strace $APP exit 7"
assert_status "an unknown program's is 127" 127 dev_status "strace no-such-program-at-all"
assert_not_contains "strace -o leaves stderr alone" "exit_group" "$(dev_run "strace -T -o $TRACE $APP read /etc/hostname")"
assert_eq "and the file has the calls, with -T their time" 1 \
    "$(dev_run "cat $TRACE" | grep -c -E '^close\(3\) = 0 <0\.[0-9]{6}>')"
assert_contains "strace -f follows a child" "] execve(" "$(dev_run "strace -f $APP vfork")"
assert_not_contains "and without it does not" "execve(" "$(dev_run "strace $APP vfork")"
dev_run "rm $TRACE" >/dev/null
