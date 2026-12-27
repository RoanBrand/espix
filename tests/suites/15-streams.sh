# stdout and stderr are different streams.
#
# espix had one output path until recently: espix_printf() carried results and
# error messages alike, and `>` captured both. That is not merely untidy -- it
# cost a wrong conclusion during the test-suite work, when a failed ELF load's
# message vanished into a redirect and the loader was blamed for not naming a
# symbol it had named perfectly. That specific failure is the first check here.
#
# RESOURCES: none -- its /tmp paths carry the worker number.

T=/tmp/espix-streams-$ESPIX_WORKER
dev_run "rm -r $T" >/dev/null 2>&1
dev_run "mkdir $T" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# `>` captures output and leaves diagnostics alone.
# ---------------------------------------------------------------------------

out=$(dev_run "/bin/nosuchprogram > $T/log")
assert_contains "a diagnostic still reaches the terminal" "not found" "$out"
assert_eq "and the redirect did not swallow it" "" "$(dev_run "cat $T/log")"

# The control: ordinary output still goes to the file and not the terminal.
out=$(dev_run "echo hello-stdout > $T/out")
assert_eq "output goes to the file, not the terminal" "" "$out"
assert_eq "and the file has it" "hello-stdout" "$(dev_run "cat $T/out")"

# /dev/tty is the terminal whatever became of stdout, and there is none without a pty. 6 is ENXIO.
if dev_testapp_present; then
    out=$(dev_run "/home/$ESPIX_USER/testapp tty > $T/tty")
    assert_contains "/dev/tty reaches the terminal past a redirect" "said to /dev/tty" "$out"
    out=$(dev_run "cat $T/tty")
    assert_contains "and is a terminal, read and written" "/dev/tty isatty 1, rdwr 1, wrote 1, writable 1" "$out"
    assert_contains "which a process that left its session has not got" "after setsid errno 6" "$out"
    assert_contains "nor one without a pty" "/dev/tty errno 6" "$(dev_once "/home/$ESPIX_USER/testapp tty")"
fi

# A job's redirects are its own, whatever the shell does next.
out=$(dev_run "ls /etc > $T/job 2>&1 &")
assert_contains "a command redirects with &, and its number is told" "] ls" "$out"
sleep 1
assert_contains "its output is in the file" "passwd" "$(dev_run "cat $T/job")"
if dev_testapp_present; then
    dev_run "/home/$ESPIX_USER/testapp tty > $T/bg 2>&1 &" >/dev/null
    sleep 2
    assert_contains "so does a program" "tty: isatty 1 0" "$(dev_run "cat $T/bg")"
    dev_run "/home/$ESPIX_USER/testapp tty < /etc/hostname > $T/fg" >/dev/null
    assert_contains "to which a file is not a terminal" "tty: isatty 0 0" "$(dev_run "cat $T/fg")"
    out=$(dev_run "/home/$ESPIX_USER/testapp nosuch > $T/fg")
    assert_contains "the shell says how a program ended" "[exit 2]" "$out"
    assert_not_contains "and not in its file" "[exit" "$(dev_run "cat $T/fg")"
fi
dev_run "<<<INTR 1>>> sleep 20 > $T/cut" >/dev/null
assert_eq "nor the line it ends after Ctrl-C" "0" "$(dev_run "wc -c $T/cut" | sed 's/[^0-9]*\([0-9][0-9]*\).*/\1/')"

# A named pipe: the command waits at it, not the shell.
dev_run "mkfifo $T/pipe" >/dev/null
assert_contains "ls -l has a named pipe's type" "prw-r--r--" "$(dev_run "ls -l $T/pipe")"
dev_run "echo through > $T/pipe &" >/dev/null
assert_eq "a writer in the background waits for a reader" "through" "$(dev_run "cat $T/pipe")"
dev_run "<<<INTR 1>>> echo nobody > $T/pipe" >/dev/null
assert_eq "Ctrl-C ends the wait of one in front" "$ESPIX_USER" "$(dev_run "whoami")"

# ---------------------------------------------------------------------------
# `2>` captures diagnostics and leaves output alone.
# ---------------------------------------------------------------------------

out=$(dev_run "/bin/nosuchprogram 2> $T/err")
assert_eq "2> takes the diagnostic off the terminal" "" "$out"
assert_contains "and puts it in the file" "not found" "$(dev_run "cat $T/err")"

out=$(dev_run "ls / 2> $T/err2")
assert_contains "2> leaves ordinary output alone" "etc" "$out"

# ---------------------------------------------------------------------------
# `2>&1` sends both to the same place, without closing one stream twice.
# ---------------------------------------------------------------------------

out=$(dev_run "/bin/nosuchprogram > $T/both 2>&1")
assert_eq "2>&1 takes the diagnostic off the terminal" "" "$out"
assert_contains "and merges it into the output file" "not found" \
    "$(dev_run "cat $T/both")"

# Still alive afterwards: a double fclose would have taken the session with it.
assert_eq "the session survived 2>&1" "$ESPIX_USER" "$(dev_run 'whoami')"

# ---------------------------------------------------------------------------
# Both streams reach the client when nothing is redirected.
# ---------------------------------------------------------------------------

both=$(dev_run "/bin/nosuchprogram" 2>&1)
assert_contains "unredirected, a diagnostic is still visible" "not found" "$both"

# ---------------------------------------------------------------------------
# Over SSH the two streams are genuinely separate on the wire.
#
# espix sends diagnostics as CHANNEL_EXTENDED_DATA (RFC 4254 5.2, type 1), so
# the *client* puts them on its own stderr. That is what this checks, and it is
# the only check that can tell the difference: if espix simply sent them as
# ordinary CHANNEL_DATA, everything else in this file would still pass and
# `ssh host cmd 2>/dev/null` would still show the error.
# ---------------------------------------------------------------------------

# dev_ssh_raw is device.sh's: deadlined, budgeted against the device's session
# limit, and retried if the device says it is full. This suite used to carry its
# own copy of those four lines, which meant its own connection went unbudgeted
# and a refusal under load read as "the app produced no output".
_ssh() { dev_ssh_raw "$@"; }

assert_eq "the client's 2>/dev/null swallows a diagnostic" "" \
    "$(_ssh /bin/nosuchprogram 2>/dev/null)"

case "$(_ssh /bin/nosuchprogram 2>&1)" in
    *"not found"*) espix_pass "and its 2>&1 shows it" ;;
    *)             espix_fail "and its 2>&1 shows it" "no message came through" ;;
esac

case "$(_ssh uname -a 2>/dev/null)" in
    *espix*) espix_pass "ordinary output still arrives on stdout" ;;
    *)       espix_fail "ordinary output still arrives on stdout" ;;
esac

# ---------------------------------------------------------------------------
# A loaded app's own streams.
#
# stdout and stderr are two separate funopen() streams over the session, so an
# app's fprintf(stderr, ...) has to land on the error side like a builtin's
# diagnostics do.
# ---------------------------------------------------------------------------

if dev_testapp_present; then
    APP="/home/$ESPIX_USER/testapp"

    both=$(dev_run "$APP both")
    assert_contains "an app's stdout arrives"  "this-is-stdout" "$both"
    assert_contains "and so does its stderr"   "this-is-stderr" "$both"

    # A *foreground* app's streams are redirected, and the qualifier is the
    # whole of it: run_program() blocks in espix_proc_wait() for a foreground
    # process, so the redirect FILE outlives it. A backgrounded one does not,
    # and redirects_release() closes that FILE when the command returns.
    dev_run "$APP both > $T/app-out" >/dev/null
    assert_contains "a foreground app's stdout follows >" "this-is-stdout" \
        "$(dev_run "cat $T/app-out")"
    assert_not_contains "and its stderr does not go with it" "this-is-stderr" \
        "$(dev_run "cat $T/app-out")"

    dev_run "$APP both 2> $T/app-err" >/dev/null
    assert_contains "a foreground app's stderr follows 2>" "this-is-stderr" \
        "$(dev_run "cat $T/app-err")"
    assert_not_contains "and its stdout does not"          "this-is-stdout" \
        "$(dev_run "cat $T/app-err")"

    # Both to one file, and the app survives it -- the double-close trap again,
    # this time with the app's own two streams pointed at one shell-owned FILE.
    dev_run "$APP both > $T/app-both 2>&1" >/dev/null
    both=$(dev_run "cat $T/app-both")
    assert_contains "2>&1 merges an app's streams"  "this-is-stdout" "$both"
    assert_contains "and keeps both of them"        "this-is-stderr" "$both"
    assert_eq "the session survived an app's 2>&1" "$ESPIX_USER" "$(dev_run 'whoami')"

    # `2>&1` with no `>` at all, checked from the client, which is the only
    # place the difference shows. espix has no redirect FILE to share here, so
    # it has to send the app's diagnostics as ordinary CHANNEL_DATA -- if it
    # sent them as extended data instead, the client would put them on its own
    # stderr and `2>/dev/null` below would throw them away.
    merged=$(_ssh "$APP both 2>&1" 2>/dev/null)
    assert_contains "an app's 2>&1 merges onto stdout for the client" \
        "this-is-stdout" "$merged"
    assert_contains "and its stderr comes with it"  "this-is-stderr" "$merged"

    # The control: without 2>&1 the client's stderr is where the app's
    # diagnostics land, so the same redirect discards them.
    assert_not_contains "control: without 2>&1 they are separable again" \
        "this-is-stderr" "$(_ssh "$APP both" 2>/dev/null)"

    out=$(dev_run "$APP both > $T/app-bg &")
    sleep 2
    assert_eq "a backgrounded app's output is in its file" "this-is-stdout" "$(dev_run "cat $T/app-bg")"

    # ---------------------------------------------------------------------
    # Standard input.
    #
    # The check that the readfn is real: espix hands a process a stream over
    # the queue chan_poll_interrupt() fills from CHANNEL_DATA. Until that
    # existed the readfn was NULL and stdin returned EOF at once -- which is
    # indistinguishable from an empty file, so the byte count matters as much
    # as the text.
    # ---------------------------------------------------------------------

    stdin_src=$(espix_mktemp_dir)/in.txt
    printf 'alpha\nbeta\ngamma\n' > "$stdin_src"

    got=$(_ssh "$APP cat" < "$stdin_src")
    assert_contains "an app reads stdin over ssh"    "alpha" "$got"
    assert_contains "and reads all of it"            "gamma" "$got"
    assert_contains "and counts the bytes it read"   "cat: 17 bytes" "$got"

    # EOF has to arrive as EOF rather than as a hang: no input at all must end
    # the read, not block until the client gives up.
    assert_contains "empty stdin reads as end of input" "cat: 0 bytes" \
        "$(_ssh "$APP cat" < /dev/null)"

    # And the shell's own `<`, which is the file and not the terminal.
    dev_run "echo from-a-file > /tmp/in-$ESPIX_WORKER.txt" >/dev/null
    got=$(dev_run "$APP cat < /tmp/in-$ESPIX_WORKER.txt")
    assert_contains "a program reads the file its input is redirected from" "from-a-file" "$got"
    assert_contains "to its end" "cat: 12 bytes" "$got"
    assert_contains "and it is not a terminal" "isatty 0" "$(dev_run "$APP tty < /tmp/in-$ESPIX_WORKER.txt" 2>&1)"
    dev_run "rm /tmp/in-$ESPIX_WORKER.txt" >/dev/null

    rm -rf "$(dirname "$stdin_src")"

    # ---------------------------------------------------------------------
    # Force-killing a process must not take the device with it.
    #
    # Two crash paths, each needing a kill at a moment nothing else in this
    # suite produces -- which is exactly why 118 passing assertions did not
    # see either of them. Both are about what a *deleted* task leaves behind:
    # ESP-IDF runs esp_cleanup_r() on task deletion, which fcloses stdin,
    # stdout and stderr independently whenever each differs from the global
    # one, and FreeRTOS never deregisters a deleted task from a stream buffer.
    # ---------------------------------------------------------------------

    mins_before=$(dev_uptime_minutes)

    # A foreground app with `> f 2>&1` had stdout *and* stderr pointing at one
    # FILE -- the shell's. A clean exit restores the globals first, so this only
    # bites on a kill: esp_cleanup_r() fclosed it twice and redirects_release()
    # then closed it a third time.
    # A copy under a name of this worker's own: ps is the whole board's, and the first testapp in it
    # may be another suite's.
    VICTIM="$T/victim$ESPIX_WORKER"
    dev_run "cp $APP $VICTIM" >/dev/null 2>&1
    dev_run "chmod 755 $VICTIM" >/dev/null 2>&1
    ( _ssh "$VICTIM sleep 20 > $T/killed 2>&1" >/dev/null 2>&1 ) &
    victim=$!

    # Wait for it to appear rather than sleeping a guess at how long a login
    # plus an ELF load takes. Four seconds was the guess and it was enough on a
    # quiet device and not on a busy one -- the assertion then reported "nothing
    # was killed", which is true and is not what it was asking about.
    pid=""
    wait_i=0
    while [ "$wait_i" -lt 20 ]; do
        pid=$(dev_run 'ps' | sed -n '1,/^finished:/p' | awk -v n="victim$ESPIX_WORKER" '$2 == n { print $1; exit }')
        [ -n "$pid" ] && break
        sleep 1
        wait_i=$((wait_i + 1))
    done

    if [ -z "$pid" ]; then
        espix_fail "a redirected foreground app is running to be killed" \
                   "no victim$ESPIX_WORKER in ps; nothing was killed, so the next" \
                   "assertion would pass without testing anything"
    else
        dev_run "kill -9 $pid" >/dev/null
        sleep 2
        assert_contains "the session survives force-killing a redirected app" \
            "$ESPIX_USER" "$(dev_run 'whoami')"
    fi
    wait "$victim" 2>/dev/null

    # A stdin reader killed inside its read, then a second one: the terminal
    # must forget the first reader's task, or the next wake notifies a freed TCB.
    #
    # Backgrounded on purpose: a background reader stops on SIGTTIN inside its
    # read, as on Linux, so `cat` is in the read when the kill lands, and the
    # prompt keeps the keys.
    pid=$(dev_run "$APP cat &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
    if [ -z "$pid" ]; then
        espix_fail "a stdin reader is running to be killed" "no [pid] line"
    else
        sleep 2
        assert_contains "a background stdin reader stops on SIGTTIN" "stop" \
            "$(dev_run 'jobs' | grep " $pid ")"
        dev_run "kill -9 $pid" >/dev/null
        sleep 1

        pid2=$(dev_run "$APP cat &" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
        sleep 2
        assert_contains "a second stdin reader survives the first being killed" \
            "$ESPIX_USER" "$(dev_run 'whoami')"
        [ -n "$pid2" ] && dev_run "kill -9 $pid2" >/dev/null 2>&1
    fi

    # The cheapest possible check that neither of the above rebooted the board:
    # uptime cannot go backwards on a device that stayed up.
    mins_after=$(dev_uptime_minutes)
    if [ "$mins_before" -ge 0 ] && [ "$mins_after" -ge 0 ] \
       && [ "$mins_after" -lt "$mins_before" ]; then
        espix_fail "the device did not reboot during the kill tests" \
                   "uptime went ${mins_before}min -> ${mins_after}min"
    else
        espix_pass "the device did not reboot during the kill tests"
    fi

    # An app's fds 0-2 are its session's terminal -- isatty, termios, the size, and a poll that waits for a
    # key -- in either build; over an exec without a pty, stdin is a pipe and not a terminal.
    out=$(dev_run "$APP tty")
    assert_contains "an app's stdin is a terminal, with termios and a size" \
        "isatty 1 1, termios ok, canon 1 echo 1, size ok" "$out"
    assert_contains "and the termios it sets reaches the terminal" "raw reached it 1" "$out"
    assert_contains "and poll on stdin waits for a key" "poll 0 after the timeout" "$out"
    # A key's bytes in one packet, as an escape sequence comes: read takes one, and poll sees the rest at once.
    out=$(dev_keys "$APP keyburst" "expect:keyburst: ready" "send:1b4f50")
    assert_contains "a key's bytes are each there for the next read, as poll says" \
        "first 1 1b, then poll 1, rest 4f 50" "$out"
    # Three arrows and a q in one write, as a fast typist's keys come: none is lost.
    out=$(dev_keys "$APP keyburst" "expect:keyburst: ready" "send:1b4f421b4f421b4f4271")
    assert_contains "a burst of keys lands whole" "first 1 1b, then poll 1, rest 4f 42 1b 4f 42 1b 4f 42 71" "$out"
    assert_contains "over an exec without a pty, stdin is not a terminal" "isatty 0 0, termios none" \
        "$(dev_once "$APP tty")"
else
    espix_skip "test app not built -- run 'make test-app'"
fi

assert_eq "printf repeats its format, with C's escapes" "1-a|31-b|A" "$(dev_once "printf '%d-%s|' 1 a 0x1f b; printf '\\101'")"
assert_eq "printf's widths and echo -n" "[   7][ab  ][q]" "$(dev_once "printf '[%4d][%-4s]' 7 ab; echo -n [q]")"
assert_status "printf says so when a number is not one" 1 dev_status "printf %d x"

# stty changes the session's terminal, and needs one.
assert_contains "stty shows a flag it changed" "-echo" "$(dev_run 'stty -echo; stty; stty sane')"
assert_not_contains "and stty sane puts it back" "-echo" "$(dev_run 'stty')"
assert_contains "stty without a terminal says so" "not a terminal" "$(dev_once 'stty')"

# The built-in editor takes keys raw: an arrow moves the cursor rather than being echoed as
# ^[[B and kept for the next Enter. Down a line, a letter, ^O ^X: the letter starts line two.
dev_run "echo one > $T/edit.txt; echo two >> $T/edit.txt" >/dev/null
dev_keys "nano $T/edit.txt" "expect:one" "send:1b5b42" "send:58" "send:0f" "expect:wrote" "send:18" >/dev/null
assert_contains "nano moves with the arrow keys" "one Xtwo" "$(dev_run "cat $T/edit.txt" | tr -d '\r' | tr '\n' ' ')"

dev_run "rm -r $T" >/dev/null 2>&1
