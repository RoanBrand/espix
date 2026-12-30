# Session variables, expansion, and what a process inherits.
#
# The assertion that earns its place here is the isolation one. espix owns
# command history per *user*, so two sessions as the same account share one
# list -- and because only the lookup was locked, that was a double free which
# surfaced as four unrelated panics, none of them in history.c. The environment
# is the next thing shaped like that, so this suite proves per-session ownership
# rather than assuming it.
#
# RESOURCES: none -- everything here is per session, which is the property
# under test. Two of these running side by side is a feature.

if [ -z "${DEV_PROMPT:-}" ]; then
    espix_skip "no session"
    return 0
fi

# ---------------------------------------------------------------------------
# Expansion
# ---------------------------------------------------------------------------

dev_run 'export FOO=bar' >/dev/null
assert_eq "\$VAR expands"        "bar" "$(dev_run 'echo $FOO')"
assert_eq "\${VAR} expands"      "bar" "$(dev_run 'echo ${FOO}')"
assert_eq "it expands mid-word"  "pre-bar-post" "$(dev_run 'echo pre-$FOO-post')"
assert_eq "an unset name expands to nothing" "." "$(dev_run 'echo $NOPE.')"

# A value with a space in it. Either quote groups and is removed, wherever it
# appears in the word (R-P2.12), so both spellings set the value the way they
# look like they should -- the second did not before, and set SPACED2 to the
# two characters quote-a.
dev_run 'export "SPACED=a b"' >/dev/null
assert_eq "a quoted assignment keeps the space" "a b" \
    "$(dev_run 'echo $SPACED')"
dev_run 'export SPACED2="a b"' >/dev/null 2>&1
assert_eq "and the other spelling does too now" "a b" \
    "$(dev_run 'echo $SPACED2')"

assert_eq "single quotes group a word" "x y" "$(dev_run "echo 'x y'")"
assert_eq "and any number of \$ in them stays" '$a $b $c $d $e $f' "$(dev_run "echo '\$a \$b \$c \$d \$e \$f'")"
assert_eq "and concatenate within one" "abc" "$(dev_run "echo a'b'c")"
assert_eq "and a dollar inside them stays literal" '$HOME' \
    "$(dev_run "echo '\$HOME'")"
# ---------------------------------------------------------------------------
# $? -- tracked by the session since before there was any way to read it
# ---------------------------------------------------------------------------

dev_run 'definitelynotacommand' >/dev/null 2>&1
assert_eq "\$? reports a failed command" "127" "$(dev_run 'echo $?')"
dev_run 'uptime' >/dev/null
assert_eq "\$? reports success"          "0"   "$(dev_run 'echo $?')"

# ---------------------------------------------------------------------------
# `;`, `&&` and `||` are operators, not words. R-P2.1.
#
# The status each acts on is a real one: `cd` into a missing directory is 1,
# so `&&` must skip and `||` must run. `;` ends the chain, so a failure before
# it does not decide what follows.
# ---------------------------------------------------------------------------

assert_eq "';' runs commands in sequence" "one two" \
    "$(dev_run 'echo one; echo two' | tr '\n' ' ' | sed 's/ *$//')"

assert_eq "'&&' runs the next command on success" "yes" \
    "$(dev_run 'cd / && echo yes')"

# The failing `cd` prints to stderr, which dev_run folds into the output, so
# the assertion is on the marker the skipped command would have printed.
assert_not_contains "'&&' skips the next command on failure" "SHOULD-NOT-PRINT" \
    "$(dev_run 'cd /definitely-not-a-dir && echo SHOULD-NOT-PRINT')"

assert_contains "'||' runs the next command on failure" "recovered" \
    "$(dev_run 'cd /definitely-not-a-dir || echo recovered')"

assert_not_contains "'||' skips the next command on success" "SHOULD-NOT-PRINT" \
    "$(dev_run 'cd / || echo SHOULD-NOT-PRINT')"

assert_contains "';' ends the chain a failure started" "after" \
    "$(dev_run 'cd /definitely-not-a-dir && echo SHOULD-NOT-PRINT; echo after')"

# An operator is only an operator unquoted. The quotes are removed and the word
# kept whole, so the assertion is that the semicolon did not split the command.
assert_contains "a quoted ';' is an argument, not an operator" "a;b" \
    "$(dev_run "echo 'a;b'")"
assert_eq "thirty words all arrive" "$(echo {2..31})" "$(dev_run "echo $(echo {2..31})")"
assert_contains "and a line with too many is refused, not cut" "too many words" "$(dev_run "echo $(echo {1..40}) 2>&1")"

# ---------------------------------------------------------------------------
# The defaults a login starts with
# ---------------------------------------------------------------------------

assert_eq "HOME is the account's home" "/home/$ESPIX_USER" "$(dev_run 'echo $HOME')"
assert_eq "USER is the login name"     "$ESPIX_USER"       "$(dev_run 'echo $USER')"
assert_eq "PATH defaults to /bin"      "/bin"              "$(dev_run 'echo $PATH')"
# As Linux's sshd does, TERM is the client's own; the harness's ssh runs with TERM=dumb.
assert_eq "TERM is the SSH client's own"  "dumb"             "$(dev_run 'echo $TERM')"

# TZ is not a session variable: it belongs to the machine, lives in the system
# environment where tzset() reads it, and `env` shows it because a process
# inherits it.
assert_contains "the system environment reaches env" "TZ=" "$(dev_run 'env')"
assert_eq "env -i and an assignment leave one variable" "ONLY=1" "$(dev_run 'env -i ONLY=1')"
assert_not_contains "env -u leaves one out" "HOME=" "$(dev_run 'env -u HOME')"
assert_eq "env runs a command with the environment it made" "ONLY=2" "$(dev_run 'env -i ONLY=2 env')"
assert_status "and its status is the command's" 1 dev_status "env ONLY=3 false"
assert_status "127 for no such command" 127 dev_status "env no-such-command"
script=/tmp/env-$ESPIX_WORKER
dev_run "echo '#!/usr/bin/env cat' > $script; chmod 755 $script" >/dev/null
assert_eq "a script may name its interpreter through /usr/bin/env" "#!/usr/bin/env cat" "$(dev_run "$script")"
dev_run "rm $script" >/dev/null

# ---------------------------------------------------------------------------
# export vs set: the distinction only a spawned process can see
# ---------------------------------------------------------------------------

if ! dev_testapp_present; then
    espix_skip "test app not built -- the inheritance checks need it"
else
    APP="/home/$ESPIX_USER/testapp"

    dev_run 'PRIVATE=hidden' >/dev/null
    assert_eq "a bare assignment is visible to the shell" "hidden" \
        "$(dev_run 'echo $PRIVATE')"
    assert_contains "and not to a program" "PRIVATE=(unset)" \
        "$(dev_run "$APP env get PRIVATE")"

    dev_run 'export PRIVATE' >/dev/null
    assert_contains "until it is exported" "PRIVATE=hidden" \
        "$(dev_run "$APP env get PRIVATE")"

    # The app reaches espix's getenv, not newlib's: this name exists only in
    # the session's table, so newlib's global would answer "unset".
    dev_run 'export ONLYHERE=proof' >/dev/null
    assert_contains "a program's getenv is espix's, not newlib's" \
        "ONLYHERE=proof" "$(dev_run "$APP env get ONLYHERE")"

    assert_contains "a program inherits HOME" "HOME=/home/$ESPIX_USER" \
        "$(dev_run "$APP env get HOME")"

    # The one that needs argc to prove: an expansion holding a space arrives as
    # ONE argument, not two. espix does not re-split after expanding -- that is
    # where shells get their sharp edges, and there is no quoting here to defend
    # it with. argc 4 rather than 5 is the whole assertion.
    assert_contains "an expansion is one argument, not re-split" "argc 4" \
        "$(dev_run "$APP argv \$SPACED tail")"
    assert_contains "and the space survived into it" "argv[2] a b" \
        "$(dev_run "$APP argv \$SPACED tail")"

    # `#!`: the interpreter gets its argument, the script's path, then what the script was given.
    SCRIPT=/tmp/espix-script-$ESPIX_WORKER
    dev_run "echo '#! $APP argv ' > $SCRIPT; echo '#!$SCRIPT' > $SCRIPT.2; echo '#!/nowhere' > $SCRIPT.3; echo text > $SCRIPT.4" >/dev/null
    dev_run "chmod +x $SCRIPT $SCRIPT.2 $SCRIPT.3 $SCRIPT.4" >/dev/null
    script_out=$(dev_run "$SCRIPT 'a b' c")
    assert_contains "a script runs its interpreter" "argc 5" "$script_out"
    assert_contains "with the script's path" "argv[2] $SCRIPT" "$script_out"
    assert_contains "and its arguments" "argv[3] a b" "$script_out"
    assert_contains "whose interpreter may be a script too" "argv[3] $SCRIPT.2" "$(dev_run "$SCRIPT.2 x")"
    assert_contains "an app's exec does the same" "argv[2] $SCRIPT" "$(dev_run "$APP execv $SCRIPT")"
    assert_contains "a missing interpreter says so" "bad interpreter" "$(dev_run "$SCRIPT.3 2>&1")"
    assert_contains "and a file that is no program" "Exec format error" "$(dev_run "$SCRIPT.4 2>&1")"
    dev_run "rm $SCRIPT $SCRIPT.2 $SCRIPT.3 $SCRIPT.4" >/dev/null

    # Its copy is its own. This is the history bug's lesson applied one level
    # down: a process changing its environment must not reach back.
    dev_run "$APP env set ONLYHERE=changed" >/dev/null
    assert_eq "a program's setenv does not reach the shell" "proof" \
        "$(dev_run 'echo $ONLYHERE')"

    # One-shot assignments.
    assert_contains "FOO=bar cmd reaches the program" "ONESHOT=yes" \
        "$(dev_run "ONESHOT=yes $APP env get ONESHOT")"
    assert_eq "and does not survive the command" "" "$(dev_run 'echo $ONESHOT')"

    dev_run 'export OVER=session' >/dev/null
    assert_contains "a one-shot beats the session's value for that command" \
        "OVER=oneshot" "$(dev_run "OVER=oneshot $APP env get OVER")"
    assert_eq "and the session's value survives it" "session" \
        "$(dev_run 'echo $OVER')"

    # unset removes the session's override. It cannot remove a system variable
    # -- the machine's environment is not a login's to edit -- so the program
    # falls back to the machine's answer, which is the intended behaviour and
    # not a gap.
    assert_contains "a program sees the system TZ" "TZ=" \
        "$(dev_run "$APP env get TZ")"
    dev_run 'export TZ=Mars/Olympus' >/dev/null
    assert_contains "a session can override it for its programs" \
        "TZ=Mars/Olympus" "$(dev_run "$APP env get TZ")"
    dev_run 'unset TZ' >/dev/null
    assert_not_contains "and unset drops back to the system value, not to nothing" \
        "Mars/Olympus" "$(dev_run "$APP env get TZ")"
fi

# ---------------------------------------------------------------------------
# PATH is walked, not assumed
# ---------------------------------------------------------------------------

# The test app, put in /bin for the check, by its bare name.
PATH_APP="testapp-path-$ESPIX_WORKER"
if dev_testapp_present && dev_status "sudo cp /home/$ESPIX_USER/testapp /bin/$PATH_APP"; then
    assert_contains "a bare name is found on the default PATH" "argc 2" "$(dev_run "$PATH_APP argv")"
    assert_contains "an empty PATH finds nothing" "not found" "$(dev_run "PATH= $PATH_APP argv" 2>&1)"
    assert_contains "a PATH without it finds nothing" "not found" \
        "$(dev_run "PATH=/nowhere $PATH_APP argv" 2>&1)"
    assert_contains "and a later entry is still searched" "argc 2" \
        "$(dev_run "PATH=/nowhere:/bin $PATH_APP argv")"
    dev_run "sudo rm /bin/$PATH_APP" >/dev/null 2>&1
else
    espix_skip "PATH is walked: no test app to put in /bin (make test-app)"
fi

# ---------------------------------------------------------------------------
# The kernel's commands are programs in /bin: any program can run them, and a
# file of the same name is used instead. `bridge` stands in, as nothing else here
# runs it.
# ---------------------------------------------------------------------------

assert_contains "/bin lists the kernel's commands" "bridge" "$(dev_run 'ls /bin')"
assert_eq "as files of no bytes" "0" "$(dev_run 'ls -l /bin/bridge' | awk '{ print $4 }')"
assert_contains "that read as what they are" "Part of the kernel" "$(dev_run 'cat /bin/bridge')"
assert_contains "and answer --help" "usage: bridge" "$(dev_run '/bin/bridge --help')"
assert_contains "none can be removed" "Read-only" "$(dev_run 'sudo rm /bin/bridge' 2>&1)"
assert_contains "type says where a command is" "in the kernel (/bin/bridge)" "$(dev_run 'type bridge')"

if dev_testapp_present; then
    APP="/home/$ESPIX_USER/testapp"
    KDIR="/tmp/kcmd-$ESPIX_WORKER"
    dev_run "mkdir -p $KDIR; echo abc > $KDIR/abc" >/dev/null

    assert_eq "a program can exec one" "$ESPIX_USER" "$(dev_run "$APP execv /bin/whoami")"
    assert_eq "in its own directory" "/etc" "$(dev_run "cd /etc; $APP execv /bin/pwd; cd")"
    assert_contains "with its environment" "KCMD=yes" "$(dev_run "KCMD=yes $APP execv /bin/env")"
    assert_contains "its status is the program's" "st=1" "$(dev_run "$APP execv /bin/false; echo st=\$?")"
    assert_eq "its output goes where the program's did" "$ESPIX_USER" \
        "$(dev_run "$APP execv /bin/whoami > $KDIR/out; cat $KDIR/out")"
    assert_contains "sudo becomes the command, as root" "uid=0(root)" "$(dev_run "$APP execv /bin/sudo id")"
    assert_eq "with its arguments as they were" "a  b" "$(dev_run "$APP execv /bin/sudo echo 'a  b'")"
    assert_contains "or a program" "argc 2" "$(dev_run "$APP execv /bin/sudo $APP argv")"
    assert_contains "confine becomes a program that sees one directory" "No such file" \
        "$(dev_run "$APP execv /bin/confine $KDIR /bin/cat /etc/hostname" 2>&1)"
    assert_eq "and what is in it" "abc" "$(dev_run "$APP execv /bin/confine $KDIR /bin/cat $KDIR/abc")"
    assert_contains "sha256sum -c checks what sha256sum wrote" "abc: OK" \
        "$(dev_run "sha256sum $KDIR/abc > $KDIR/sums; sha256sum -c $KDIR/sums")"

    dev_run "echo '#!$APP argv' > $KDIR/bridge; chmod 755 $KDIR/bridge; sudo cp $KDIR/bridge /bin/bridge" >/dev/null 2>&1
    assert_contains "a file in /bin is used instead" "/bin/bridge" "$(dev_run "$APP execv /bin/bridge x")"
    assert_contains "by its name as well" "argc 4" "$(dev_run 'bridge x')"
    assert_eq "and type says so" "bridge is /bin/bridge" "$(dev_run 'type bridge')"
    dev_run 'sudo rm /bin/bridge' >/dev/null
    assert_contains "removing it brings the kernel's back" "usage: bridge" "$(dev_run 'bridge --help')"
    dev_run "rm -r $KDIR" >/dev/null

    assert_contains "a raw socket is root's" "rawsock: EPERM" "$(dev_run "$APP rawsock")"
    assert_contains "and root may have one" "rawsock: ok" "$(dev_run "sudo $APP rawsock")"
else
    espix_skip "kernel commands from a program: no test app (make test-app)"
fi

# ---------------------------------------------------------------------------
# The limits are refusals, not truncations
# ---------------------------------------------------------------------------

assert_contains "a name that is not an identifier is refused" "not a valid" \
    "$(dev_run 'export 9bad=x' 2>&1)"

LONG=$(printf 'x%.0s' $(seq 1 200))
assert_contains "an over-long value is refused, not truncated" "longer than" \
    "$(dev_run "export BIG=$LONG" 2>&1)"

i=0
while [ "$i" -lt 26 ]; do
    dev_run "export FILL$i=$i" >/dev/null 2>&1
    i=$((i + 1))
done
assert_contains "a full table is refused with the limit named" "is the limit" \
    "$(dev_run 'export LAST=x' 2>&1)"

# ---------------------------------------------------------------------------
# `&` runs a builtin as a background process. R-P2.8.
#
# The shell strips a trailing `&` before dispatch, so no command ever sees it
# as an argument -- `cat f &` used to open a file called `&`. The `; sleep 1`
# keeps the line open long enough that the job's output lands inside the frame
# dev_run reads; output that arrives at an idle prompt is a harness blind spot
# rather than a device one.
# ---------------------------------------------------------------------------

assert_contains "a builtin backgrounds and reports its pid" "] cat" \
    "$(dev_run 'cat /etc/hostname & ; sleep 1' 2>&1)"
assert_contains "and the job actually runs" "$(dev_run 'cat /etc/hostname')" \
    "$(dev_run 'cat /etc/hostname & ; sleep 1' 2>&1)"
assert_not_contains "the operator never becomes a filename" "no such file" \
    "$(dev_run 'cat /etc/hostname & ; sleep 1' 2>&1)"

assert_contains "a backgrounded builtin is listed as a job" "sleep" \
    "$(dev_run 'sleep 5 & ; jobs')"
assert_contains "and it shows as running" " run " \
    "$(dev_run 'sleep 5 & ; jobs')"
assert_contains "fg waits for a builtin job" "fg=0" \
    "$(dev_run 'sleep 1 & ; fg ; echo fg=$?')"

assert_contains "a job may merge its streams" "$(dev_run 'cat /etc/hostname')" \
    "$(dev_run 'cat /etc/hostname 2>&1 & ; sleep 1' 2>&1)"
assert_contains "an assignment with & is refused" "assignments with &" \
    "$(dev_run 'FOO=bar cat /etc/hostname &' 2>&1)"

# The exec path ends the session the moment the line returns, and its hangup
# reaches a backgrounded builtin as it does an app.
assert_status "a backgrounded builtin does not outlive an exec session" 0 \
    dev_status 'sleep 30 &'

if dev_testapp_present; then
    APP="/home/$ESPIX_USER/testapp"

    assert_contains "a program backgrounds and reports its pid" "$APP" \
        "$(dev_run "$APP exit 0 &")"
    assert_contains "and confine backgrounds the same way" "$APP" \
        "$(dev_run "confine / $APP exit 0 &")"
else
    espix_skip "backgrounding a program needs the test app"
fi

# ---------------------------------------------------------------------------
# Background jobs: `jobs`, `bg`, `fg`. R-P2.6.
#
# The job table belongs to the session, so this needs one session across the
# commands, which is what dev_run gives. A backgrounded app is a normal
# process, so STOP and CONT are the same signals the process table already
# has; `jobs` is the shell remembering what it started. A backgrounded builtin
# shares the table but has no pid (R-P2.8), which is why fg and bg apply only
# to the process kind.
# ---------------------------------------------------------------------------

if ! dev_testapp_present; then
    espix_skip "job control needs the test app"
else
    APP="/home/$ESPIX_USER/testapp"

    # The table holds four, and the sections above leave jobs running (sleep 5 &, apps still
    # loading): this starts from none, or the job below may find no slot.
    for p in $(dev_run 'jobs' | sed -n 's/^\[[0-9]*\] *\([0-9][0-9]*\) .*/\1/p'); do
        dev_run "kill -9 $p" >/dev/null 2>&1
    done
    wait_i=0
    while [ "$wait_i" -lt 10 ] && ! dev_run 'jobs' | grep -q 'no jobs'; do
        sleep 0.5
        wait_i=$((wait_i + 1))
    done

    j=$(dev_run "$APP hold 20 1000 &")
    pid=$(printf '%s' "$j" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
    if [ -z "$pid" ]; then
        espix_fail "a backgrounded app is listed as a job" "no [pid] line: $j"
    else
        assert_contains "a backgrounded app is listed as a job" "$pid" \
            "$(dev_run 'jobs')"
        assert_contains "and its name comes with it" "testapp" \
            "$(dev_run 'jobs')"

        dev_run "kill -STOP $pid" >/dev/null
        # Polled: the stop lands at the app's next call into the kernel, later under load.
        jobs_out=""
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            jobs_out=$(dev_run 'jobs')
            case $jobs_out in *stop*) break ;; esac
            sleep 0.5
        done
        assert_contains "a stopped job shows as stopped" "stop" "$jobs_out"

        dev_run 'bg' >/dev/null
        sleep 1
        assert_not_contains "bg resumes it" "stop" "$(dev_run 'jobs')"

        dev_run 'kill -9 %1' >/dev/null
        sleep 1
        assert_not_contains "kill %1 ends the first job" "$pid" "$(dev_run 'jobs')"
        assert_contains "kill names a job that is not there" "no such job" \
            "$(dev_run 'kill %9' 2>&1)"

        # `fg` resumes it too, and waits: the job is the shell's again and it is
        # gone from the table once it finishes. The assertion is on that effect
        # rather than on the status, because dev_status opens its own connection
        # -- an empty job table -- and there is no in-session status helper.
        j=$(dev_run "$APP hold 2 1000 &")
        pid=$(printf '%s' "$j" | sed -n 's/^\[\([0-9][0-9]*\)\].*/\1/p')
        dev_run "kill -STOP $pid" >/dev/null
        sleep 1
        dev_run 'fg' >/dev/null
        assert_not_contains "fg resumes a stopped job and waits for it" "$pid" \
            "$(dev_run 'jobs')"
    fi
fi

# $? is per command, not per line: a later segment of one line sees the status
# of the segment before it. R-P2.10.
assert_eq "\$? updates between ; segments" "1" "$(dev_run 'false; echo $?')"
assert_eq "\$? follows the last segment, not the first" "0" \
    "$(dev_run 'false; true; echo $?')"
assert_eq "\$? after an && skip and an || run" "1" \
    "$(dev_run 'false && echo no || echo $?')"

# & ends a command as ; does, starting it as a job; $! names it and wait reaps it.
bg_out=$(dev_run 'sleep 1 & echo pid=$!; wait $!; echo st=$?')
bg_pid=$(printf '%s\n' "$bg_out" | sed -n 's/^pid=\([0-9]*\)$/\1/p')
if [ -n "$bg_pid" ] && [ "$bg_pid" -gt 0 ]; then
    espix_pass "\$! names the job a mid-line & started ($bg_pid)"
else
    espix_fail "\$! names the job a mid-line & started" "$bg_out"
fi
assert_contains "wait \$! returns its status" "st=0" "$bg_out"
assert_contains "a bare wait waits for every job" "no jobs" "$(dev_run 'sleep 1 & sleep 1 & wait; jobs')"
assert_contains "wait on a pid that is no child of the shell" "st=127" "$(dev_run 'wait 99999; echo st=$?' 2>&1)"

# What a line grows to past the limit is refused whole: cut and run, an rm of twelve files removed nine.
assert_contains "a line past the limit is refused, not cut" "line too long" \
    "$(dev_once "A=$(printf 'x%.0s' $(seq 150)); echo $(printf '$A%.0s' $(seq 30))" 2>&1)"
assert_eq "and the session goes on" "ok" "$(dev_run 'echo ok')"

# A line is as long as a terminal's on Linux, all the way: over SSH, by sudo, expanded and printed.
chars=3000 times=20
dev_has_psram || chars=900 times=6
long=$(printf 'x%.0s' $(seq $chars))
assert_eq "a line of $chars characters runs whole" "$long" "$(dev_run "echo $long")"
assert_eq "and by sudo" "$long" "$(dev_run "sudo echo $long")"
assert_eq "and grows by what is in it" "${times}01" "$(dev_once "A=$(printf 'y%.0s' $(seq 100)); echo $(printf '$A%.0s' $(seq $times)) | wc -c" | tr -d ' ')"
