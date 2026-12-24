# Signals: delivery, handlers, and the escalation to SIGKILL.
#
# Every claim about signals in docs/KNOWN-ISSUES.md was hand-tested until now.
# The fixture for it lived in apps/sigtest -- in the *examples* directory, so
# tools/build-apps.sh built it on every firmware build and shipped it in every
# rootfs image, while apps/README.md's table never mentioned it. It is a lever
# for this suite, so it moved into the test app as `testapp sig`.
#
# Assertions are on `ps` rather than on the app's own output. A backgrounded
# process writes to the session asynchronously, so its lines arrive inside
# whichever framed command happens to be in flight -- unassertable. Process
# state is not.
#
# RESOURCES: none -- every assertion here is scoped by pid, including the
# dmesg ones, so another suite's processes are invisible to it.

if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi

APP="/home/$ESPIX_USER/testapp"

# `ps` prints running tasks, then a `finished:` section -- but that section is
# the completed log the process table keeps and holds at
# most ESPIX_PROC_DONE_MAX (8) entries, so by the time this suite runs the
# earlier ones have filled it. So how a process *ended* is read from dmesg,
# which is a ring rather than a fixed array, and whose wording is the exact
# discriminator wanted here:
#
#   "pid N stopped on request"      the handler ran and the app returned
#   "pid N did not stop when asked" the grace expired
#   "killed pid N"                  the task was deleted, so no cleanup ran
ps_running() { dev_run 'ps' | sed -n '1,/^finished:/p'; }

# Start `testapp sig <mode>` in the background and echo its pid, which the shell reports as
# `[13] /home/esp/testapp` -- once a mode that says so is ready ("sig: pid N, ..."): a signal
# sent while the app still loads finds no handler, and its default action ends it.
bg_start() {
    local out pid i
    out=$(dev_run "$APP sig $1 & ; sleep 1")
    pid=$(printf '%s\n' "$out" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
    case "$1" in
        handlers|ignore|spin)
            for i in 1 2 3 4 5; do
                case "$out" in *"sig: pid $pid,"*) break ;; esac
                out=$(dev_run 'sleep 1')
            done ;;
    esac
    echo "$pid"
}

is_running() {
    case "$(ps_running)" in
        *"$1 testapp"*) return 0 ;;
        *)                  return 1 ;;
    esac
}

# Wait for a pid to leave the running list. Bounded: a process that never goes
# is the failure, and waiting forever reports it as a hang instead.
wait_gone() {
    local i
    for i in 1 2 3 4 5 6 7 8 9 10; do
        is_running "$1" || return 0
        sleep 1
    done
    return 1
}

# The same wait, and how the pid ended ("exit 137"), read from the ps that first shows it gone:
# ps keeps only the last 8 that ended, and load pushes it out of those within the wait.
GONE_STATUS=""
wait_gone_status() {
    local i out
    GONE_STATUS=""
    for i in $(seq 40); do
        out=$(dev_run 'ps')
        if [ -z "$(printf '%s\n' "$out" | sed -n '1,/^finished:/p' | awk -v p="$1" '$1 == p')" ]; then
            GONE_STATUS=$(printf '%s\n' "$out" | sed -n '/^finished:/,$p' | awk -v p="$1" '$1 == p {print $3, $4}')
            return 0
        fi
        sleep 0.25
    done
    return 1
}

# ---------------------------------------------------------------------------
# A handled signal: the app runs its cleanup and returns.
#
# This is also the control for everything below, and it has to come first --
# the later checks say what happens when a signal is *not* handled, and a
# `kill` that did nothing at all would satisfy those just as well.
# ---------------------------------------------------------------------------

pid=$(bg_start handlers)
if [ -z "$pid" ]; then
    espix_fail "backgrounding an app reports its pid" "no [pid] line from the shell"
    return 0
fi
espix_pass "backgrounding an app reports its pid ($pid)"

assert_eq "and it is running" "yes" "$(is_running "$pid" && echo yes || echo no)"

dev_run "kill $pid" >/dev/null
if wait_gone "$pid"; then
    espix_pass "control: kill ends a process that handles SIGTERM"
else
    espix_fail "control: kill ends a process that handles SIGTERM" \
               "pid $pid still running 10s later" \
               "nothing below this line means anything if kill does not work"
    return 0
fi

# Stopped on request, not deleted. That difference is the whole point of espix
# having signals at all: the handler ran, `teardown` equivalents got to run,
# and main() returned.
assert_contains "and it stopped on request rather than being deleted" \
    "pid $pid stopped on request" "$(dev_run 'dmesg')"

# ---------------------------------------------------------------------------
# SIGUSR1 is survivable: the handler runs, returns, and the sleep it
# interrupted resumes. A process that treated every signal as fatal would fail
# this, and so would delivery that never happened.
# ---------------------------------------------------------------------------

pid=$(bg_start handlers)
dev_run "kill -USR1 $pid" >/dev/null
sleep 2
assert_eq "SIGUSR1 is handled and the process carries on" "yes" \
    "$(is_running "$pid" && echo yes || echo no)"

dev_run "kill $pid" >/dev/null
wait_gone "$pid" || espix_fail "cleanup: pid $pid would not stop"

# ---------------------------------------------------------------------------
# Ignoring the polite signals.
#
# espix's `kill` is not POSIX's: espix_proc_stop() sends SIGTERM, waits
# TERM_GRACE_MS, and deletes the task if it is still there. So SIG_IGN buys an
# app the grace period and not survival -- `kill -TERM` on Unix would leave it
# running for ever.
#
# Deliberate (an embedded system that cannot reclaim a task has a worse
# problem than a rude shutdown), and worth pinning precisely because it is a
# divergence someone will otherwise trip over. What is asserted is the
# *mechanism*: the grace expired, and then the task was deleted -- which is
# also why no cleanup ran.
# ---------------------------------------------------------------------------

pid=$(bg_start ignore)
sleep 1
dev_run "kill $pid" >/dev/null
if wait_gone_status "$pid"; then
    espix_pass "a process ignoring SIGTERM is stopped anyway, after the grace"
else
    espix_fail "a process ignoring SIGTERM is stopped anyway, after the grace" \
               "pid $pid still running"
    dev_run "kill -9 $pid" >/dev/null
fi

log=$(dev_run 'dmesg')
assert_contains "the grace expired before it was deleted" \
    "pid $pid did not stop when asked" "$log"
# Not deleted: an app ends itself as SIGKILL ends it, on its way back to U or at its next syscall.
assert_eq "and then it ended as SIGKILL ends it, so no cleanup ran" "exit 137" "$GONE_STATUS"
# SIGKILL takes the same route with no grace at all.
pid=$(bg_start ignore)
sleep 1
dev_run "kill -9 $pid" >/dev/null
if wait_gone "$pid"; then
    espix_pass "kill -9 needs no grace"
else
    espix_fail "kill -9 needs no grace" "pid $pid survived SIGKILL"
fi
assert_not_contains "and does not ask first" "pid $pid did not stop when asked" \
    "$(dev_run 'dmesg')"

# ---------------------------------------------------------------------------
# A compute loop, and the delivery point it needs.
#
# espix delivers signals where a process calls into it, so a loop that blocks
# on nothing has no delivery point -- which is what espix_sigcheck() is
# exported for. `sig spin` calls it, so `kill` reaches it; the documented
# hazard is the loop that does not, and there is nothing to assert about a
# process that cannot be stopped except that it cannot.
# ---------------------------------------------------------------------------

pid=$(bg_start spin)
sleep 1
dev_run "kill $pid" >/dev/null
if wait_gone "$pid"; then
    espix_pass "a compute loop calling espix_sigcheck() can be stopped"
else
    espix_fail "a compute loop calling espix_sigcheck() can be stopped" \
               "pid $pid still spinning"
    dev_run "kill -9 $pid" >/dev/null
fi

# On request, not deleted -- so espix_sigcheck() really was the delivery point
# and the grace never had to expire.
assert_contains "and it stops on request, not by deletion" \
    "pid $pid stopped on request" "$(dev_run 'dmesg')"

# ---------------------------------------------------------------------------
# `kill -l`, and the names the numeric forms have to agree with.
# ---------------------------------------------------------------------------

sigs=$(dev_run 'kill -l')
assert_contains "kill -l names SIGTERM" "TERM" "$sigs"
assert_contains "kill -l names SIGKILL" "KILL" "$sigs"
assert_contains "and numbers SIGUSR1 as Linux does" "10) SIGUSR1" "$sigs"

assert_contains "kill rejects a pid that is not there" "no such process" \
    "$(dev_run 'kill 9999' 2>&1)"

# ---------------------------------------------------------------------------
# kill -9 on an app that is writing hard must not take the board down.
#
# This reproduced a panic on the first attempt, every attempt: an app has two
# possible deleters -- itself at the end of proc_task(), and proc_force_kill()
# -- and the killer used to copy the task handle, release the table lock, and
# only then delete. In that window the app could finish and delete itself, so
# the kill freed a TCB that was already gone. What two deletes of one task look
# like is IDLE taking an IllegalInstruction inside filled stack memory, then an
# assert that the scheduler cannot select a task.
#
# The reset *reason* rather than uptime-in-minutes, because this board reboots
# and is answering again inside one minute -- which is how the panic went
# unnoticed while the suite was busy reporting dead sessions instead.
# ---------------------------------------------------------------------------

# Runs by default, and it did not always: killing a writing app used to strand
# the connection task that killed it, so this left a held session behind every
# time. Both halves are closed now -- the stdio detach keeps the newlib teardown
# off the killer, and chan_tx_take() bounds the transmit lock -- so the session
# is expected back, and the health check between suites is what notices if it is
# not.
reason_before=$(_dev_parse_reason "$(dev_run 'uptime')")
kill_pid=$(dev_run "$APP out 200000 40 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -z "$kill_pid" ]; then
    espix_skip "kill -9 on a writing app: could not start one"
else
    dev_run "kill -9 $kill_pid" >/dev/null 2>&1
    reason_after=$(_dev_parse_reason "$(dev_once 'uptime')")
    case "$reason_after" in
        '')      espix_fail "kill -9 on a writing app leaves the board up" \
                            "the device did not answer afterwards at all" ;;
        *panic*) espix_fail "kill -9 on a writing app leaves the board up" \
                            "reset reason is now '$reason_after' (was '$reason_before')" ;;
        *)       espix_pass "kill -9 on a writing app leaves the board up ($reason_after)" ;;
    esac
fi

# A program killed in the middle of malloc must not keep the allocator's lock, which every process
# shares: ps reads each process's memory under it, and would never finish.
for i in 1 2 3 4; do
    hog_pid=$(dev_run "$APP hog &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
    dev_run "sleep 1; kill -9 $hog_pid" >/dev/null 2>&1
done
hog_out=$(ps_running)
assert_contains "ps still answers after kill -9 on a program in malloc" "sshd" "$hog_out"
assert_not_contains "and the program is gone" " $hog_pid testapp" "$hog_out"

# alarm() is the only source of SIGALRM, and its done-when is that it interrupts
# sleep(). Run in the foreground, so the output is inside the frame. R-P6.5.
alarm_out=$(dev_run "$APP sig alarm")
assert_contains "alarm fires and interrupts sleep" "seen=1" "$alarm_out"
alarm_ms=$(printf '%s' "$alarm_out" | sed -n 's/.*after \([0-9][0-9]*\) ms.*/\1/p')
if [ -n "$alarm_ms" ] && [ "$alarm_ms" -lt 5000 ]; then
    espix_pass "and the sleep was cut short ($alarm_ms ms, not 60 s)"
else
    espix_fail "and the sleep was cut short" "got: $alarm_out"
fi

# The terminal size an app acts on, and SIGWINCH reaching a handler. The
# transport half (a real resize) is winch-wait, which someone resizes a
# terminal to exercise. R-P6.5.
assert_contains "an app can ask for the terminal size" "cols=" \
    "$(dev_run "$APP sig size")"
winch_out=$(dev_run "$APP sig winch")
assert_contains "SIGWINCH reaches a handler" "seen=1" "$winch_out"
assert_contains "and the handler can read the size" "cols=" "$winch_out"

# SIGPIPE when a send finds the connection gone: the trigger is a loopback peer
# that closes, and the send wrapper turns the stack's error into the signal.
# R-P6.5.
assert_contains "a send to a gone peer raises SIGPIPE" "seen=1" "$(dev_run "$APP sig pipe")"

# A signal must interrupt a process blocked in select(), which is R-P6.6's whole
# point. The alarm is the signal; the elapsed time is how we know select() did
# not run its full 60 seconds.
sel_out=$(dev_run "$APP sig select")
assert_contains "a signal interrupts select" "seen=1" "$sel_out"
assert_contains "and select reports EINTR" "errno=4" "$sel_out"
sel_ms=$(printf '%s' "$sel_out" | sed -n 's/.*after \([0-9][0-9]*\) ms.*/\1/p')
if [ -n "$sel_ms" ] && [ "$sel_ms" -lt 5000 ]; then
    espix_pass "and it returned at the alarm ($sel_ms ms, not 60 s)"
else
    espix_fail "and it returned at the alarm" "got: $sel_out"
fi
assert_contains "an ignored signal leaves select waiting" "selign: rc=0 errno=0 after 3" \
    "$(dev_run "$APP sig selign")"

# A signal ends only a wait that is waiting for one. A lock wait and a join are
# not: before notify index 1, a signal woke them anyway, so IDF's
# pthread_mutex_lock returned EBUSY without the lock (rc=16, measured), and
# pthread_join deleted a thread that was still running -- a panic.
assert_contains "a signal does not break a lock wait" "mutex rc=0" \
    "$(dev_run "$APP sig mutex")"
ts_out=$(dev_run "$APP sig threadsleep")
assert_contains "a signal reaches a thread asleep in sleep()" "handler ran" "$ts_out"
# One thread takes a process's signal, as on Linux: here the main one, in its join (32-umode's sigasync aims one).

# An app's thread is listed under its process: tid in the PID column, the
# process's name in braces, the process as its parent.
pid=$(bg_start mutex)
if [ -n "$pid" ]; then
    # Polled: the shell reports the pid once the process is admitted, and the
    # app is still being loaded then -- its thread comes a moment later.
    rows=""
    for i in 1 2 3 4 5; do
        rows=$(ps_running | awk -v p="$pid" '$2 == "{testapp}" && $8 == p')
        [ -n "$rows" ] && break
        sleep 1
    done
    if [ -n "$rows" ]; then
        espix_pass "ps lists the app's thread under its process"
    else
        espix_fail "ps lists the app's thread under its process" "$(ps_running)"
    fi

    # Killed while its thread retries an interrupted usleep() in a loop. That
    # thread once took the table lock on every pass, and ps stopped answering.
    dev_run "kill $pid" >/dev/null
    assert_contains "ps still answers while it is being killed" "PID" \
        "$(dev_run 'ps')"
    if wait_gone "$pid"; then
        espix_pass "and it goes"
    else
        espix_fail "and it goes" "still running: $(ps_running)"
    fi
else
    espix_fail "backgrounding sig mutex reports its pid" "no [pid] line"
fi

# A signal that would end a process blocked reading stdin. The read's signal
# check runs inside fgets(), with the FILE's lock held, and the default action
# used to be a longjmp out of it: the exit path's fclose() then asserted on the
# held lock, and the board went down. Ctrl-C did that to any app waiting for
# input. The signal now ends the read as EOF and the app exits with 128+sig.
# Under a name of its own: other suites run testapp at the same time, and a
# kill aimed by name would land on theirs. And with input that outlives the
# test, since under load the login alone can take ten seconds.
CAT="/tmp/sigcat-$ESPIX_WORKER"
dev_run "cp $APP $CAT; chmod 755 $CAT" >/dev/null 2>&1
( sleep 60 | _dev_ssh_once "$CAT cat" >/dev/null 2>&1 ) &
reader=$!
pid=""
for i in 1 2 3 4 5 6; do
    sleep 1
    pid=$(ps_running | awk -v n="sigcat-$ESPIX_WORKER" '$2 == n {print $1}')
    [ -n "$pid" ] && break
done
if [ -n "$pid" ]; then
    dev_run "kill -INT $pid" >/dev/null
    if wait_gone_status "$pid"; then
        espix_pass "SIGINT ends an app blocked reading stdin"
    else
        espix_fail "SIGINT ends an app blocked reading stdin" "$(ps_running)"
    fi
    assert_eq "and the board stayed up" "ok" "$(dev_run 'echo ok')"
    assert_eq "and it exited as SIGINT does" "exit 130" "$GONE_STATUS"
else
    espix_fail "an app reading stdin over its own connection starts" "$(ps_running)"
fi
kill "$reader" 2>/dev/null
wait "$reader" 2>/dev/null
dev_run "rm $CAT" >/dev/null 2>&1

# Ctrl-C as a keystroke, not a kill: the transport reports it and the shell
# sends SIGINT to the foreground job's whole group.
t0=$(date +%s)
intr_out=$(dev_run "<<<INTR 2>>> $APP sleep 30")
t1=$(date +%s)
assert_contains "Ctrl-C reaches a foreground app" "^C" "$intr_out"
if [ $((t1 - t0)) -lt 10 ]; then
    espix_pass "and ends it ($((t1 - t0)) s, not 30)"
else
    espix_fail "and ends it" "took $((t1 - t0)) s"
fi

# fg used to wait with no way out; it is the same foreground wait now.
pid=$(bg_start handlers)
if [ -n "$pid" ]; then
    t0=$(date +%s)
    dev_run "<<<INTR 2>>> fg $pid" >/dev/null
    t1=$(date +%s)
    if [ $((t1 - t0)) -lt 10 ] && wait_gone "$pid"; then
        espix_pass "fg can be interrupted ($((t1 - t0)) s)"
    else
        espix_fail "fg can be interrupted" "took $((t1 - t0)) s; $(ps_running)"
        dev_run "kill -9 $pid" >/dev/null
    fi
else
    espix_fail "backgrounding sig handlers reports its pid" "no [pid] line"
fi

# A negative pid is a process group: an app is its own job, so -pid ends it.
# An app that ends silently: kill returns before a handler's last line would
# be written, and that line would land after the prompt.
bg_out=$(dev_run "$APP sleep 60 &")
pid=$(printf '%s\n' "$bg_out" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -n "$pid" ]; then
    dev_run "kill -INT -$pid" >/dev/null
    if wait_gone "$pid"; then
        espix_pass "kill -INT -<pgid> reaches the group"
    else
        espix_fail "kill -INT -<pgid> reaches the group" "$(ps_running)"
    fi
else
    espix_fail "kill -INT -<pgid> reaches the group" "no [pid] line in: $bg_out"
fi

assert_contains "kill(0) reaches the caller's own group, the caller included" \
    "rc=0 seen=1 probe=0" "$(dev_run "$APP sig group")"
# Ctrl-Z: the foreground app stops and becomes a job; fg brings it back, and ^C ends it there.
z_out=$(dev_run "<<<SUSP 2>>> $APP sleep 30; echo st=\$?")
assert_contains "Ctrl-Z stops a foreground app" "Stopped" "$z_out"
assert_contains "and the shell's status is 128 + SIGTSTP" "st=148" "$z_out"
zpid=$(dev_run jobs | awk '$3 == "stop" && $4 == "testapp" { p = $2 } END { print p }')
if [ -n "$zpid" ]; then
    espix_pass "and it is a stopped job ($zpid)"
    t0=$(date +%s)
    dev_run "<<<INTR 2>>> fg" >/dev/null
    t1=$(date +%s)
    if [ $((t1 - t0)) -lt 10 ] && wait_gone "$zpid"; then
        espix_pass "fg resumes it, and ^C then ends it ($((t1 - t0)) s)"
    else
        espix_fail "fg resumes it, and ^C then ends it" "took $((t1 - t0)) s; $(ps_running)"
        dev_run "kill -9 $zpid" >/dev/null
    fi
else
    espix_fail "and it is a stopped job" "$(dev_run jobs)"
fi

assert_contains "sigaction's siginfo, mask and reset; sigsuspend; pthread_sigmask" \
    "siginfo 1, deferred 1, reset 1, sigsuspend 1, pthread_sigmask 1" "$(dev_run "$APP sig action")"
assert_contains "a caught signal ends a read, or with SA_RESTART does not" "ended 1, went on 1" "$(dev_run "$APP sig restart")"
if [ "$ESPIX_TARGET" = esp32s31 ]; then
    assert_contains "pthread_kill reaches its thread, with signal 40, on its alternate stack" \
        "sigthread: kill 0, signal 40, in that thread 1, sigaltstack 0, on it 1" "$(dev_run "$APP sig thread")"
fi
killself_out=$(dev_run "$APP sig killself; echo rc=\$?")
assert_contains "an app's SIGKILL to its own group ends it with 137" "rc=137" "$killself_out"
assert_not_contains "and nothing after it runs" "still here" "$killself_out"

# `ssh host cmd` is a session too, so what it leaves running is hung up when
# it ends rather than outliving it. Under a name of its own, as above.
HUP="/tmp/exechup-$ESPIX_WORKER"
dev_run "cp $APP $HUP; chmod 755 $HUP" >/dev/null 2>&1
dev_once "$HUP sleep 60 &" >/dev/null 2>&1
left=""
for i in 1 2 3 4 5 6; do
    sleep 1
    left=$(dev_run 'ps' | sed -n '1,/^finished:/p' |
           awk -v n="exechup-$ESPIX_WORKER" '$2 == n' | grep -c . || true)
    [ "$left" = 0 ] && break
done
assert_eq "an exec session's background app ends with it" "0" "$left"
# And the one it waits for, when the client leaves first: one that makes no call never looks for a signal.
ESPIX_SSH_TIMEOUT=4 dev_once "$HUP hog" >/dev/null 2>&1
left=""
for i in 1 2 3 4 5 6; do
    sleep 1
    left=$(dev_run 'ps' | sed -n '1,/^finished:/p' |
           awk -v n="exechup-$ESPIX_WORKER" '$2 == n' | grep -c . || true)
    [ "$left" = 0 ] && break
done
assert_eq "and so does its foreground app when the client leaves" "0" "$left"
dev_run "rm $HUP" >/dev/null 2>&1

# An ignored signal does not cut a sleep short; only a caught one does. SIGCONT
# from fg used to end a sleep(60) at once, which the app saw as time passed.
pid=$(dev_run "$APP sleep 20 &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
if [ -n "$pid" ]; then
    sleep 1
    dev_run "kill -CONT $pid" >/dev/null
    dev_run "kill -WINCH $pid" >/dev/null
    sleep 2
    if is_running "$pid"; then
        espix_pass "an ignored signal leaves a sleep alone"
    else
        espix_fail "an ignored signal leaves a sleep alone" "pid $pid ended early"
    fi
    dev_run "kill -9 $pid" >/dev/null
else
    espix_fail "an ignored signal leaves a sleep alone" "no [pid] line"
fi

# A builtin is a process, so ^C reaches it as it does an app: a sleep, every
# stage of a pipeline, and a ping that runs until it is told to stop.
t0=$(date +%s)
out=$(dev_run "<<<INTR 2>>> sleep 30 ; echo st=\$?")
t1=$(date +%s)
assert_contains "Ctrl-C ends a builtin with 130" "st=130" "$out"
[ $((t1 - t0)) -lt 10 ] && espix_pass "at once ($((t1 - t0)) s)" ||
    espix_fail "at once" "took $((t1 - t0)) s"

t0=$(date +%s)
out=$(dev_run "<<<INTR 2>>> sleep 30 | cat ; echo st=\$?")
t1=$(date +%s)
assert_contains "Ctrl-C ends a whole pipeline" "st=130" "$out"
[ $((t1 - t0)) -lt 10 ] && espix_pass "every stage of it ($((t1 - t0)) s)" ||
    espix_fail "every stage of it" "took $((t1 - t0)) s"

out=$(dev_run "<<<INTR 3>>> ping 127.0.0.1")
assert_contains "ping runs until Ctrl-C, then reports" "packets transmitted" "$out"
