# U-mode apps on the S31 (docs/USER-MODE.md): an app in its own address space
# reaches the kernel only through syscalls, and a fault ends only the app.
#
# RESOURCES: none -- the binaries carry the worker number.

if [ "$ESPIX_TARGET" != "esp32s31" ]; then
    espix_skip "user mode is S31-only"
    return 0
fi

UM_DIR=$(mktemp -d)
UAPP="/home/$ESPIX_USER/uapp-$ESPIX_WORKER"
UHELLO="/home/$ESPIX_USER/hello-u-$ESPIX_WORKER"

if ! "$ESPIX_ROOT/tools/espix-cc" -Os -I"$ESPIX_ROOT/components/espix_proc/include" \
        -I"$ESPIX_ROOT/components/espix_display/include" -I"$ESPIX_ROOT/components/espix_audio/include" \
        -o "$UM_DIR/uapp" "$ESPIX_ROOT/tests/uapp/uapp.c" >/dev/null 2>&1 ||
   ! "$ESPIX_ROOT/tools/espix-cc" -Os -o "$UM_DIR/hello-u" "$ESPIX_ROOT/apps/hello/main/hello.c" >/dev/null 2>&1; then
    espix_fail "the U-mode apps build" "tools/espix-cc failed"
    rm -rf "$UM_DIR"
    return 0
fi
dev_push "$UM_DIR/uapp" "$UAPP" >/dev/null
dev_push "$UM_DIR/hello-u" "$UHELLO" >/dev/null
dev_run "chmod +x $UAPP $UHELLO" >/dev/null

# The same hello.c as the M-mode app, linked against picolibc and libespix-u.
hello_out=$(dev_run "$UHELLO one two")
assert_contains "hello runs in U-mode"          "hello from an espix app" "$hello_out"
assert_contains "and its arguments arrive"      "argv[2] = two"           "$hello_out"

assert_contains "a U-mode app prints through write()" "hello from U-mode, argc 2" \
    "$(dev_run "$UAPP hello")"
assert_status "its exit status reaches the client" 42 dev_status "$UAPP exit 42"

# Each fault is SIGSEGV for the app alone; the next assertion is the board still answering.
assert_status   "a write to address 0 ends the app with SIGSEGV" 139 dev_status "$UAPP null"
assert_contains "and the fault is reported"  "Segmentation fault" "$(dev_run "$UAPP null")"
assert_status   "kernel memory is out of reach"                  139 dev_status "$UAPP kernel"
assert_status   "the app's own data does not execute"            139 dev_status "$UAPP exec-data"
assert_status   "an illegal instruction is SIGILL"               132 dev_status "$UAPP ill"
assert_status   "and after the thread's first FP instruction"    132 dev_status "$UAPP ill-fp"
assert_contains "the board is still up after the faults" "up " "$(dev_run uptime)"

# Preemption and the FPU in U-mode, one app and then two sharing a core.
assert_contains "floating point survives preemption" "fp ok" "$(dev_run "$UAPP spin 1")"
# FP registers held across ticks, and float work in two threads and the main one at once.
assert_contains "two threads using the FPU keep their own state" "uapp: fpu ok" "$(dev_run "$UAPP fpu")"
assert_contains "and so does one that computes while others start" "uapp: fpustart ok" "$(dev_run "$UAPP fpustart 10")"
assert_contains "threads move between the cores" "3 of 3 threads ran on both cores" "$(dev_run "$UAPP moves")"
# Their own connections: dev_run's session is one shell, and two commands in it interleave.
dev_once "$UAPP spin 1" > "$UM_DIR/a" 2>&1 & um_a=$!
dev_once "$UAPP spin 1" > "$UM_DIR/b" 2>&1 & um_b=$!
wait "$um_a" "$um_b"
assert_contains "two U-mode apps run side by side (first)"  "fp ok" "$(cat "$UM_DIR/a")"
assert_contains "two U-mode apps run side by side (second)" "fp ok" "$(cat "$UM_DIR/b")"

# Syscalls into the kernel's files, clocks and identities.
assert_contains "every file syscall, through one file's life" "uapp: files ok" \
    "$(dev_run "$UAPP files /home/$ESPIX_USER")"
assert_contains "a U-mode app is refused a root-only file" "Permission denied" \
    "$(dev_run "$UAPP read /etc/shadow")"
assert_contains "and reads it under sudo" "uapp: esp:" "$(dev_run "sudo $UAPP read /etc/shadow")"
assert_contains "chdir and getcwd" "uapp: cwd /tmp" "$(dev_run "$UAPP cwd /tmp")"
assert_contains "the app knows who it is" "euid=1000" "$(dev_run "$UAPP ids")"
sleep_out=$(dev_run "$UAPP sleep 200")
slept=$(printf '%s\n' "$sleep_out" | sed -n 's/.*slept \([0-9]*\) ms.*/\1/p')
if [ -n "$slept" ] && [ "$slept" -ge 190 ] && [ "$slept" -le 400 ]; then
    espix_pass "a 200 ms sleep takes about 200 ms on the monotonic clock ($slept ms)"
else
    espix_fail "a 200 ms sleep takes about 200 ms on the monotonic clock" "$sleep_out"
fi
printf 'alpha\nbeta\n' > "$UM_DIR/in.txt"
assert_contains "stdin reaches a U-mode app, line by line" "beta" "$(dev_ssh_raw "$UAPP cat" < "$UM_DIR/in.txt")"
assert_eq "and the end of input ends its read" "" "$(dev_ssh_raw "$UAPP cat" < /dev/null)"
dev_run "$UAPP redirect /home/$ESPIX_USER/uapp-redir-$ESPIX_WORKER" >/dev/null
assert_contains "dup2 onto stdout redirects printf" "uapp: into the file" \
    "$(dev_run "cat /home/$ESPIX_USER/uapp-redir-$ESPIX_WORKER")"
# Memory is mapped as it is touched: a heap by brk, and a stack that grows to its guard.
# Its own pages, counted by mincore: what other processes do meanwhile cannot move them.
assert_contains "4 MB of heap costs only the pages touched" "0 pages resident reserved, 64 after 64 touched" \
    "$(dev_run "$UAPP bigheap")"
assert_contains "shrinking the break unmaps its pages" "256 pages resident grown, -1 after" \
    "$(dev_run "$UAPP brkshrink")"
assert_contains "mmap, munmap, mprotect, msync and madvise, and a large malloc as a mapping" "uapp: mmap ok" \
    "$(dev_run "$UAPP mmap /home/$ESPIX_USER")"
assert_status "a page unmapped is gone" 139 dev_status "$UAPP mmapsegv gone"
assert_status "a page made read-only refuses a write" 139 dev_status "$UAPP mmapsegv ro"
assert_status "a PROT_NONE page refuses a read" 139 dev_status "$UAPP mmapsegv none"

# Two instances of one program share its text: run beside a sleeping one, uapp's pages are all shared.
dev_once "$UAPP sleep 5000" > "$UM_DIR/sleeper" 2>&1 &
um_sleeper=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do
    dev_run ps | sed -n '1,/^finished:/p' | grep -q "uapp-$ESPIX_WORKER" && break
    sleep 0.3
done
share_out=$(dev_run "$UAPP shared")
wait "$um_sleeper"
text_kb=$(printf '%s\n' "$share_out" | sed -n 's/.*text \([0-9]*\) KB.*/\1/p')
shared_kb=$(printf '%s\n' "$share_out" | sed -n 's/.*shared \([0-9]*\) KB.*/\1/p')
if [ -n "$text_kb" ] && [ -n "$shared_kb" ] && [ "$shared_kb" -ge "$text_kb" ]; then
    espix_pass "two instances share their text ($text_kb KB of text, $shared_kb KB shared)"
else
    espix_fail "two instances share their text" "$share_out"
fi

# A shared text page written by one instance is its own copy: the other still reads the original.
word=$(dev_run "$UAPP textpeek" | sed -n 's/.*text word \([0-9a-f]*\).*/\1/p')
dev_once "$UAPP textpeek 2500" > "$UM_DIR/peek" 2>&1 &
um_peek=$!
sleep 1
assert_contains "an instance can write its own text" "poked deadbeef" "$(dev_run "$UAPP textpoke")"
wait "$um_peek"
assert_contains "and another instance's stays as it was" "text word $word" "$(cat "$UM_DIR/peek")"

assert_contains "code written while running is what runs" "uapp: jit: 0 of 1000 stale" "$(dev_run "$UAPP jit")"

assert_contains "a megabyte of stack grows on demand" "uapp: deep stack ok" "$(dev_run "$UAPP deepstack")"

# fork on copy-on-write, vfork, exec in place, wait, pipes and posix_spawn, each checked from inside.
procs_out=$(dev_run "$UAPP procs $UAPP /home/$ESPIX_USER")
assert_contains "fork, vfork, exec, wait, pipes, spawn, setsid and umask" "uapp: procs ok" "$procs_out"
assert_contains "a forked child's output reaches the client" "uapp: the child speaks" "$procs_out"
exec_out=$(dev_run "$UAPP exec $UAPP /home/$ESPIX_USER")
exec_pids=$(printf '%s\n' "$exec_out" | sed -n 's/.*pid \([0-9]*\) then \([0-9]*\);.*/\1 \2/p')
if [ -n "$exec_pids" ] && [ "${exec_pids% *}" = "${exec_pids#* }" ]; then
    espix_pass "exec in place keeps the pid ($exec_pids)"
else
    espix_fail "exec in place keeps the pid" "$exec_out"
fi
assert_contains "and the descriptors, but not close-on-exec ones or handlers" \
    "kept open, cloexec closed, handler default" "$exec_out"
assert_contains "exec from a thread ends the others and runs the program" "hello from U-mode" \
    "$(dev_run "$UAPP execthread $UAPP")"
# Its shared text has at times no process left, between one that ends and one that starts.
assert_contains "a program started and ended by four at once runs whole every time" "starts: 0 of 200 went wrong" \
    "$(dev_run "/home/$ESPIX_USER/testapp starts /home/$ESPIX_USER/testapp-static 4 50")"
UDAEMON="/home/$ESPIX_USER/uapp-daemon-$ESPIX_WORKER"
dev_run "rm -f $UDAEMON; $UAPP daemon $UDAEMON" >/dev/null
sleep 1.5
assert_contains "daemon() leaves a child of init in a session of its own" "ppid 1 sid own" \
    "$(dev_run "cat $UDAEMON; rm -f $UDAEMON")"
UVFK="/home/$ESPIX_USER/uapp-vfk-$ESPIX_WORKER"
vfk_out=$(dev_run "rm -f $UVFK; $UAPP vforkkill $UVFK; echo rc=\$?; sleep 3; cat $UVFK; rm -f $UVFK")
assert_contains "a vfork's parent killed while it waits" "rc=137" "$vfk_out"
assert_contains "and its child, on the parent's memory, carries on to the end" "survived" "$vfk_out"
many_out=$(dev_run "$UAPP forkmany 40")
many=$(printf '%s\n' "$many_out" | sed -n 's/.*forked \([0-9]*\), refused \([0-9]*\), reaped \([0-9]*\).*/\1 \2 \3/p')
many_made=${many%% *}
many_refused=$(printf '%s\n' "$many" | awk '{ print $2 }')
many_reaped=${many##* }
if [ -n "$many" ] && [ "$many_refused" -gt 0 ] && [ "$many_made" = "$many_reaped" ]; then
    espix_pass "forks past a full table are refused with EAGAIN, and every child is reaped ($many)"
else
    espix_fail "forks past a full table are refused with EAGAIN, and every child is reaped" "$many_out"
fi
assert_contains "the board is still up after them" "up " "$(dev_run uptime)"
assert_status "the page below the stack is a guard" 139 dev_status "$UAPP guard"

# Syscalls from three apps at once: each runs as task code, never inside the trap (docs/USER-MODE.md).
for w in 1 2 3; do
    dev_once "$UAPP sysloop 4" > "$UM_DIR/loop$w" 2>&1 &
    eval "um_loop$w=\$!"
done
wait "$um_loop1" "$um_loop2" "$um_loop3"
assert_contains "three apps in syscall loops at once (first)"  "syscalls" "$(cat "$UM_DIR/loop1")"
assert_contains "three apps in syscall loops at once (second)" "syscalls" "$(cat "$UM_DIR/loop2")"
assert_contains "three apps in syscall loops at once (third)"  "syscalls" "$(cat "$UM_DIR/loop3")"

# A kill from another session ends an app whether it is computing in U or asleep in a syscall. The
# status is its own shell's, from an exec of its own: ps keeps only the last 8 that ended, and load
# pushes it out of those.
um_kill() {
    local name pid="" i=0 bg
    name=$(basename "$UAPP")
    dev_once "$UAPP $1; echo rc=\$?" > "$UM_DIR/kill" 2>&1 &
    bg=$!
    while [ -z "$pid" ] && [ "$i" -lt 20 ]; do
        sleep 0.5
        pid=$(dev_run "ps" | sed -n '1,/^finished:/p' | awk -v n="$name" '$2 == n { print $1; exit }')
        i=$((i + 1))
    done
    if [ -n "$pid" ]; then
        sleep 1
        dev_run "kill -$2 $pid" >/dev/null
    else
        kill "$bg" 2>/dev/null
    fi
    wait "$bg"
    sed -n 's/^rc=//p' "$UM_DIR/kill"
}
assert_eq "SIGTERM ends an app asleep in a syscall" "143" "$(um_kill 'sleep 10000' TERM)"
assert_eq "SIGTERM ends an app computing in U"      "143" "$(um_kill 'spin 30' TERM)"
assert_eq "SIGKILL ends it with 137"                "137" "$(um_kill 'spin 30' KILL)"

# Threads (M3): one address space, futex-based locks, and the process ends as a whole.
assert_contains "threads share a counter, take turns and time out" \
    "counter 8000 of 8000, ping-pong done, timed wait timed out, tid is the pid" \
    "$(dev_run "$UAPP threads 2000")"
assert_contains "malloc and printf from four threads at once" "uapp: churn ok" "$(dev_run "$UAPP tchurn")"
assert_contains "a thread's stack grows" "deep stack in a thread ok" "$(dev_run "$UAPP tstack")"
assert_status "exit() in a thread ends the process" 5 dev_status "$UAPP texit 5"
out=$(dev_run "$UAPP tdetach; echo rc=\$?")
assert_contains "the main thread's pthread_exit leaves the process to its threads" \
    "the detached thread finished" "$out"
assert_contains "and it ends with 0 when the last one does" "rc=0" "$out"
assert_eq "SIGTERM ends threads asleep in the kernel" "143" "$(um_kill tsleep TERM)"
assert_eq "SIGKILL ends threads computing on both cores" "137" "$(um_kill tspin KILL)"
# A U-mode AMO here can lose an update, so the kernel does them; LR/SC is native.
assert_contains "a thread may lower its priority, not raise it above the process's" \
    "raise EPERM, lower ok, now 2" "$(dev_run "$UAPP prio")"
assert_contains "and root may raise it" "raise ok, lower ok, now 2" "$(dev_run "sudo $UAPP prio")"
amo_out=$(dev_run "$UAPP amo")
assert_contains "an AMO add from both cores loses nothing (${amo_out#uapp: })" "amoadd lost 0 " "$amo_out"
assert_contains "and an LR/SC add" "lr/sc lost 0 " "$amo_out"

# Signals (M4): a handler runs wherever the thread is, and its frame puts every register back.
async_out=$(dev_run "$UAPP sigasync 50")
assert_contains "a handler runs in a loop that never calls in (${async_out#uapp: })" \
    "50 of 50 handlers ran in a compute loop, 0 wrong results, 0 on another thread" "$async_out"
assert_contains "a blocked signal waits; SA_RESETHAND; sigsuspend" ": ok" "$(dev_run "$UAPP sigmask")"
fault_out=$(dev_run "$UAPP sigfault; echo rc=\$?")
assert_contains "a fault reaches its SIGSEGV handler, with the address" "caught SIGSEGV at 0x10" "$fault_out"
assert_contains "and one while SIGSEGV is blocked ends the app" "rc=139" "$fault_out"
# The line is sent well after the app's alarm at 1 s: a login under load takes seconds before it runs.
assert_contains "SA_RESTART restarts a read a handler interrupted" "read 'hi', handler ran 1" \
    "$( (sleep 6; echo hi) | dev_ssh_raw "$UAPP sigread restart")"
assert_contains "and without it the read fails with EINTR" "read -1 errno 4, handler ran 1" \
    "$( (sleep 6; echo hi) | dev_ssh_raw "$UAPP sigread intr")"

# SIGSTOP stops a loop that never calls in, and the loop's own clock sees the pause.
PZ="/home/$ESPIX_USER/uapp-pz-$ESPIX_WORKER"
pid=$(dev_run "$UAPP pauses 5 $PZ &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
sleep 1
dev_run "kill -STOP $pid" >/dev/null
sleep 1
assert_eq "kill -STOP stops a computing app" "T" "$(dev_run ps | awk -v p="$pid" '$1 == p { print $3 }')"
sleep 1
dev_run "kill -CONT $pid" >/dev/null
for i in 1 2 3 4 5 6 7 8; do
    [ "$(dev_run ps | awk -v p="$pid" '$1 == p { print $3 }')" = exit ] && break
    sleep 1
done
pause=$(dev_run "cat $PZ" | sed -n 's/.*longest pause \([0-9]*\) ms.*/\1/p')
if [ -n "$pause" ] && [ "$pause" -ge 1500 ]; then
    espix_pass "and it does not run until SIGCONT (paused $pause ms)"
else
    espix_fail "and it does not run until SIGCONT" "pause: '$pause'"
fi
# Ctrl-Z stops it the same way, as a job; fg runs it to its end. The key goes to whoever is in front when it
# is typed, as on Linux -- the shell, if the app has not started yet -- so it comes well after the start.
z_out=$(dev_run "<<<SUSP 2>>> $UAPP pauses 6 $PZ; echo st=\$?")
assert_contains "Ctrl-Z stops a computing app, as a job" "st=148" "$z_out"
sleep 2
dev_run "fg" >/dev/null
pause=$(dev_run "cat $PZ" | sed -n 's/.*longest pause \([0-9]*\) ms.*/\1/p')
if [ -n "$pause" ] && [ "$pause" -ge 1500 ]; then
    espix_pass "and fg resumes it (paused $pause ms)"
else
    espix_fail "and fg resumes it" "pause: '$pause'"
fi
# Backgrounded, as a stopped foreground app would become a job; its status is polled from the kill
# on: the reaper records it a moment later, and load pushes it out of ps's last 8 if the check waits.
pid=$(dev_run "$UAPP pauses 5 $PZ &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
sleep 1
dev_run "kill -STOP $pid" >/dev/null
sleep 1
dev_run "kill -9 $pid" >/dev/null
killed=""
for _ in 1 2 3 4 5 6 7 8 9 10; do
    killed=$(dev_run ps | sed -n '/^finished:/,$p' | awk -v p="$pid" '$1 == p { print $NF }')
    [ -n "$killed" ] && break
    sleep 0.2
done
assert_eq "SIGKILL ends a stopped app" "137" "$killed"

# Sockets and poll (M6): lwIP's, behind the process's descriptors; a blocking call waits where a signal can end it.
assert_contains "TCP over loopback, across pages and past the stack's buffers" \
    "tcp 20000 bytes intact, then end of stream 0, peer 127.0.0.1" "$(dev_run "$UAPP tcp")"
nb_out=$(dev_run "$UAPP nb")
assert_contains "a non-blocking accept and recv would block (EAGAIN)" "accept -1/Resource temporarily unavailable" "$nb_out"
assert_contains "a non-blocking connect is in progress, and poll sees it and the accept" \
    "poll 2 (out 1, in 1), so_error 0" "$nb_out"
idle_ms=$(printf '%s' "$nb_out" | sed -n 's/.*idle poll 0 after \([0-9]*\) ms.*/\1/p')
if [ -n "$idle_ms" ] && [ "$idle_ms" -ge 300 ] && [ "$idle_ms" -lt 2000 ]; then
    espix_pass "poll times out with nothing to read ($idle_ms ms of 300)"
else
    espix_fail "poll times out with nothing to read" "got: $nb_out"
fi
udp_out=$(dev_run "$UAPP udp")
assert_contains "a datagram over a page boundary, and its sender" "got 3000 intact from 127.0.0.1" "$udp_out"
assert_contains "FIONREAD says how much is waiting" "udp sent 3000, FIONREAD 3000," "$udp_out"
names_out=$(dev_run "$UAPP names")
assert_contains "IPv6 text both ways" "v6 2001:db8::8:800:200c:417a -> 2001:db8::8:800:200c:417a" "$names_out"
assert_contains "and a v4-mapped address" "v6 ::ffff:10.0.0.7 -> ::ffff:10.0.0.7" "$names_out"
assert_contains "getaddrinfo answers a number" "getaddrinfo port 1883 type 1" "$names_out"
assert_contains "and no socket type asked for is each of them" "any type: 2 results" "$names_out"
assert_contains "the user and group records, and the RNG" \
    "user $ESPIX_USER home /home/$ESPIX_USER, group $ESPIX_USER, random yes" "$names_out"
assert_contains "a handler ends a blocking recv with EINTR" "recv rc=-1 errno=4" "$(dev_run "$UAPP netintr recv")"
rr_out=$(dev_run "$UAPP netintr recvr")
rr_ms=$(printf '%s' "$rr_out" | sed -n 's/.*after \([0-9]*\) ms.*/\1/p')
if [ -n "$rr_ms" ] && [ "$rr_ms" -ge 1400 ] && printf '%s' "$rr_out" | grep -q "rc=4 errno=0"; then
    espix_pass "and SA_RESTART restarts it until the data comes ($rr_ms ms)"
else
    espix_fail "and SA_RESTART restarts it until the data comes" "got: $rr_out"
fi
assert_contains "poll is not restarted" "poll rc=-1 errno=4" "$(dev_run "$UAPP netintr poll")"
pid=$(dev_run "$UAPP acceptwait &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
sleep 1
dev_run "kill -STOP $pid" >/dev/null
sleep 1
assert_eq "kill -STOP stops an app blocked in accept" "T" "$(dev_run ps | awk -v p="$pid" '$1 == p { print $3 }')"
dev_run "kill -CONT $pid" >/dev/null
sleep 1
st=$(dev_run ps | awk -v p="$pid" '$1 == p { print $3 }')
if [ -n "$st" ] && [ "$st" != T ] && [ "$st" != exit ]; then
    espix_pass "and SIGCONT puts it back in its wait ($st)"
else
    espix_fail "and SIGCONT puts it back in its wait" "state: '$st'"
fi
dev_run "kill -9 $pid" >/dev/null
assert_eq "SIGTERM ends an app blocked in accept" "143" "$(um_kill acceptwait TERM)"
assert_eq "and SIGKILL" "137" "$(um_kill acceptwait KILL)"
posix_out=$(dev_run "$UAPP posix")
assert_contains "getifaddrs lists the loopback" "if lo up loopback 127.0.0.1" "$posix_out"
assert_contains "and the address this suite reaches the board on" " $ESPIX_HOST" "$posix_out"
assert_contains "dlopen says why it cannot" "Dynamic loading not supported" "$posix_out"
assert_contains "syslog lands in the kernel log" "uapp[" "$(dev_run "dmesg | grep 'syslog from U-mode 42'")"
z_out=$(dev_run "<<<SUSP 1>>> $UAPP acceptwait; echo st=\$?")
assert_contains "Ctrl-Z stops an app blocked in accept, as a job" "st=148" "$z_out"
dev_run "kill %1" >/dev/null

# Shared libraries, bound by name at exec (umode_dl.c), and the start Linux gives a process.
TAPP="/home/$ESPIX_USER/testapp"
if dev_status "ls $TAPP"; then
    dl_out=$(dev_run "$TAPP dl")
    assert_contains "the auxv carries the page size" "dl: pagesz 4096" "$dl_out"
    assert_contains "and the object list starts with the executable" "dl: the executable at 0x00000000" "$dl_out"
    libc_line=$(printf '%s\n' "$dl_out" | grep "/lib/libc.so at")
    assert_contains "libc.so is loaded by name, in the libraries' window" "/lib/libc.so at 0x7" "$libc_line"
    assert_contains "with its own TLS beside the app's" "TLS" "$libc_line"
    # A second app at once maps the one loaded copy, at the same base.
    dev_once "$TAPP sleep 3" > /dev/null 2>&1 & dl_sleeper=$!
    sleep 1
    libc2_line=$(dev_run "$TAPP dl" | grep "/lib/libc.so at")
    wait "$dl_sleeper"
    assert_eq "two apps at once share one libc.so, at one base" "$libc_line" "$libc2_line"
    if dev_status "ls $TAPP-pie"; then
        pie_out=$(dev_run "$TAPP-pie dl")
        assert_contains "a PIE runs, moved to the first user page" "dl: the executable at 0x00010000" "$pie_out"
        assert_contains "and binds libc.so as any app does" "/lib/libc.so at 0x7" "$pie_out"
    else
        espix_skip "a PIE runs: no testapp-pie (make test-app)"
    fi
    # A library it names that is not there, and a name libc.so does not have: exec says which.
    if "$ESPIX_PYTHON" - "$ESPIX_ROOT/fsroot/home/$ESPIX_USER/testapp" "$UM_DIR" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
for out, old, new in (('noneed', b'\0libc.so\0', b'\0libq.so\0'), ('nosym', b'\0getpgrp\0', b'\0getpgrq\0')):
    if old not in b:
        sys.exit(1)
    open(sys.argv[2] + '/' + out, 'wb').write(b.replace(old, new))
PY
    then
        for f in noneed nosym; do
            dev_push "$UM_DIR/$f" "/home/$ESPIX_USER/dl-$f-$ESPIX_WORKER" >/dev/null
        done
        dev_run "chmod 755 /home/$ESPIX_USER/dl-noneed-$ESPIX_WORKER /home/$ESPIX_USER/dl-nosym-$ESPIX_WORKER" >/dev/null
        assert_contains "a missing library is named at exec" "/lib/libq.so: not found" \
            "$(dev_run "/home/$ESPIX_USER/dl-noneed-$ESPIX_WORKER id" 2>&1)"
        assert_contains "and so is a missing name, with who needs it" "symbol getpgrq not found" \
            "$(dev_run "/home/$ESPIX_USER/dl-nosym-$ESPIX_WORKER id" 2>&1)"
        dev_run "rm /home/$ESPIX_USER/dl-noneed-$ESPIX_WORKER /home/$ESPIX_USER/dl-nosym-$ESPIX_WORKER" >/dev/null
    else
        espix_skip "a missing library is named at exec: the test app's names are not where expected"
    fi
else
    espix_skip "shared libraries: no testapp (make test-app)"
fi

bench_out=$(dev_run "$UAPP bench")
assert_contains "a null syscall is timed ($bench_out)" "uapp: a syscall takes" "$bench_out"
rm -rf "$UM_DIR"

dev_run "rm $UAPP $UHELLO /home/$ESPIX_USER/uapp-redir-$ESPIX_WORKER $PZ" >/dev/null
