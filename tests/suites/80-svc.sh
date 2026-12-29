# Services: units in systemd's format, run by init and outliving the login that started them.
#
# RESOURCES: none -- its units are t-*.service and t-*.timer, which it removes again, and it
# leaves the operator's alone. What a unit prints goes to the klog, not to this session.

if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
    return 0
fi

APP="/home/$ESPIX_USER/testapp"
ETC=/etc/systemd/system
UNITS=$(mktemp -d "${TMPDIR:-/tmp}/espix-units.XXXXXX")

svc_clean() {
    local u
    for u in $(dev_run "ls -1 $ETC" | tr -d '\r' | grep '^t-'); do
        dev_run "sudo systemctl disable --now $u" >/dev/null 2>&1
        dev_run "sudo rm $ETC/$u" >/dev/null 2>&1
    done
    dev_run "sudo systemctl daemon-reload" >/dev/null 2>&1
}

unit() {        # <name> <line>...: a unit file, one line each
    local name="$1"; shift
    printf '%s\n' "$@" > "$UNITS/$name"
}

service() {     # <name> <line>...: one with only a [Service] section
    local name="$1"; shift
    unit "$name.service" "[Service]" "$@"
}

rc_of() {       # <command>: its exit status
    dev_run "$1; echo rc=\$?" 2>&1 | tr -d '\r' | sed -n 's/^rc=//p' | tail -1
}

state_of() { dev_run "systemctl is-active $1" | tr -d '\r'; }

wait_for() {    # <tries> <state> <unit>
    local tries="$1" seen
    while seen=$(state_of "$3"); [ "$seen" != "$2" ] && [ "$tries" -gt 0 ]; do
        sleep 0.5; tries=$((tries - 1))
    done
    printf '%s' "$seen"
}

klog_of() {     # <unit>: what init logged of it, without the times
    dev_run dmesg | tr -d '\r' | sed -n "s/^.* init: $1: //p"
}

pid_of() { dev_run "systemctl status $1" | tr -d '\r' | sed -n 's/^ *Main PID: //p'; }

# --- all of the suite's units, in one copy -----------------------------------------------

unit t-probe.service "[Unit]" "Description=The probe" "" "[Service]" "ExecStart=$APP hold 300 1000" \
    "Restart=always" "" "[Install]" "WantedBy=multi-user.target"
unit t-good.service "[Unit]" "Wants=network-online.target" "After=network-online.target" "" "[Service]" "Type=oneshot" \
    "ExecStart=$APP exit 0"
service t-bad   "Type=oneshot" "ExecStart=$APP exit 7"
service t-okcode "Type=oneshot" "ExecStart=$APP exit 100" "SuccessExitStatus=100"
service t-seq   "Type=oneshot" "ExecStartPre=/bin/echo one" "ExecStartPre=-$APP exit 3" "ExecStart=/bin/echo two" \
    'ExecStart=/bin/echo "three  words" and \' "    a second line"
service t-remain "Type=oneshot" "RemainAfterExit=yes" "ExecStart=/bin/echo is up" "ExecStop=/bin/echo is down"
service t-first "Type=oneshot" "RemainAfterExit=yes" "ExecStart=$APP sleep 2"
unit t-second.service "[Unit]" "Requires=t-first.service" "After=t-first.service" "" "[Service]" \
    "ExecStart=/bin/sleep 600"
unit t-needsbad.service "[Unit]" "Requires=t-bad.service" "After=t-bad.service" "" "[Service]" "ExecStart=/bin/sleep 600"
unit t-needsnone.service "[Unit]" "Requires=nosuch.service" "" "[Service]" "ExecStart=/bin/sleep 600"
unit t-if.service "[Unit]" "ConditionPathExists=/nosuch" "" "[Service]" "Type=oneshot" "ExecStart=/bin/echo ran"
unit t-ifany.service "[Unit]" "ConditionPathExists=|/nosuch" "ConditionPathExists=|/etc" "ConditionPathExists=!/nosuch" "" \
    "[Service]" "Type=oneshot" "ExecStart=/bin/echo ran"
unit t-loop1.service "[Unit]" "After=t-loop2.service" "Wants=t-loop2.service" "" "[Service]" "Type=oneshot" "ExecStart=/bin/true"
unit t-loop2.service "[Unit]" "After=t-loop1.service" "" "[Service]" "Type=oneshot" "ExecStart=/bin/true"
service t-deaf  "ExecStart=$APP sig ignore" "TimeoutStopSec=1"
service t-crash "ExecStart=$APP exit 1" "Restart=on-failure" "RestartSec=200ms" "RestartMaxDelaySec=800ms"
unit t-limit.service "[Unit]" "StartLimitBurst=3" "" "[Service]" "ExecStart=$APP exit 1" "Restart=always" "RestartSec=100ms"
service t-who   "Type=oneshot" "User=$ESPIX_USER" "WorkingDirectory=/etc" 'Environment="T_ONE=a b" T_TWO=c' \
    "ExecStart=/bin/id" "ExecStart=/bin/pwd" "ExecStart=$APP env get T_ONE" \
    "ExecStart=$APP env get T_TWO" "ExecStart=$APP env get HOME"
service t-nouser "Type=oneshot" "User=nobodyhere" "ExecStart=/bin/true"
service t-dyn   "Type=oneshot" "DynamicUser=yes" "StateDirectory=t-dyn" "RuntimeDirectory=t-dyn" "ExecStart=$APP id" "ExecStart=/bin/env" \
    "ExecStart=/bin/touch /var/lib/t-dyn/mine" "ExecStart=/bin/ls -l /var/lib/t-dyn" "ExecStart=$APP may /etc/passwd"
service t-bang  "Type=oneshot" "DynamicUser=yes" "StateDirectory=t-bang" "ExecStart=-!$APP id" "ExecStart=$APP id" \
    "ExecStart=/bin/ls -l /var/lib"
service t-both  "Type=oneshot" "ExecStart=$APP both"
service t-family "Type=oneshot" "ExecStart=$APP orphan 60 keep"
service t-odd   "Type=oneshot" "ExecStart=/bin/true" "ProtectSystem=strict"
service t-up    "Type=notify" "ExecStart=$APP notify up"
unit t-later.service "[Unit]" "After=t-up.service" "Wants=t-up.service" "" "[Service]" "Type=oneshot" "ExecStart=/bin/echo later"
service t-child "Type=notify" "NotifyAccess=all" "ExecStart=$APP notify child"
service t-other "Type=notify" "TimeoutStartSec=3" "ExecStart=$APP notify child"
service t-mute  "Type=notify" "ExecStart=$APP exit 0"
service t-nofile "ExecStart=/bin/nosuchprogram" "Restart=always"
service t-tick  "Type=oneshot" "ExecStart=/bin/echo tick"
unit t-tick.timer "[Timer]" "OnBootSec=1s" "OnUnitActiveSec=2s" "" "[Install]" "WantedBy=timers.target"

svc_clean
dev_run "mkdir /tmp/t-units" >/dev/null 2>&1
assert_contains "the units are copied" "all of them" \
    "$(_dev_scp "$UNITS"/t-* "$ESPIX_USER@$ESPIX_HOST:/tmp/t-units/" 2>&1 && echo all of them)"
for f in "$UNITS"/t-*; do
    dev_run "sudo cp /tmp/t-units/${f##*/} $ETC/${f##*/}" >/dev/null 2>&1
done
rm -rf "$UNITS"
assert_eq "the units are read" 0 "$(rc_of 'sudo systemctl daemon-reload')"

# --- one service's life ------------------------------------------------------------------

assert_eq "a service starts" 0 "$(rc_of 'sudo systemctl start t-probe')"
out=$(dev_run systemctl)
assert_contains "and is listed" "t-probe.service" "$out"
assert_contains "as running, by its description" "active       running      The probe" "$out"
assert_eq "a different login sees it" "active" "$(dev_once 'systemctl is-active t-probe' | tr -d '[:space:]')"

pid=$(pid_of t-probe)
ps=$(dev_run ps | tr -d '\r')
ppid() { printf '%s\n' "$ps" | awk -v p="$1" 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "PPID") c = i }
                                              $1 == p { print $c; exit }'; }
assert_eq "its parent is init" 1 "$(ppid "$pid")"
assert_eq "this login's is sshd, which is a service too" "$(pid_of sshd)" "$(ppid "$(dev_run 'echo $$' | tr -d '\r')")"

assert_contains "a user may look, and not touch" "Access denied" "$(dev_run 'systemctl stop t-probe' 2>&1)"

dev_run "kill -9 $pid" >/dev/null 2>&1
dev_run "sudo kill -9 $pid" >/dev/null 2>&1
sleep 0.3
assert_eq "killed, it waits to be started again" "activating" "$(state_of t-probe)"
assert_eq "and is" "active" "$(wait_for 10 active t-probe)"
again=$(pid_of t-probe)
[ -n "$again" ] && [ "$again" != "$pid" ] && espix_pass "with a new pid" || espix_fail "with a new pid" "$pid, then $again"

assert_eq "service takes Linux's order" 0 "$(rc_of 'sudo service t-probe stop')"
assert_eq "a stopped service says so" 3 "$(rc_of 'systemctl is-active t-probe')"
sleep 1.5
assert_eq "and stays stopped" "inactive" "$(state_of t-probe)"

dev_run "sudo systemctl enable t-probe" >/dev/null 2>&1
assert_eq "enable is an entry in wants" 0 "$(rc_of "ls $ETC/multi-user.target.wants/t-probe.service")"
assert_eq "which is-enabled reads" "enabled" "$(dev_run 'systemctl is-enabled t-probe' | tr -d '\r')"
dev_run "sudo systemctl disable t-probe" >/dev/null 2>&1
assert_eq "disable takes it out" "disabled" "$(dev_run 'systemctl is-enabled t-probe' | tr -d '\r')"
assert_contains "a unit with no [Install] cannot be" "no [Install] section" "$(dev_run 'sudo systemctl enable t-good' 2>&1)"

dev_run "sudo systemctl start t-probe" >/dev/null 2>&1
dev_run "sudo rm $ETC/t-probe.service" >/dev/null 2>&1
dev_run "sudo systemctl daemon-reload" >/dev/null 2>&1
assert_contains "a service whose file has gone runs on" "not-found active       running" "$(dev_run systemctl | grep t-probe)"
dev_run "sudo systemctl stop t-probe" >/dev/null 2>&1
dev_run "sudo systemctl daemon-reload" >/dev/null 2>&1
assert_eq "until it is stopped" 4 "$(rc_of 'systemctl status t-probe')"
assert_eq "there is no such unit" 5 "$(rc_of 'sudo systemctl start nosuch')"

# --- what a oneshot runs -----------------------------------------------------------------

assert_eq "start waits for a oneshot, and is its result" 0 "$(rc_of 'sudo systemctl start t-good')"
assert_eq "bad ones included" 1 "$(rc_of 'sudo systemctl start t-bad')"
assert_eq "which is a failed unit" "failed" "$(state_of t-bad)"
assert_eq "SuccessExitStatus= is success" 0 "$(rc_of 'sudo systemctl start t-okcode')"
dev_run "sudo systemctl start t-seq" >/dev/null 2>&1
assert_eq "commands run in order, a '-' one may fail, and quotes hold" "one two three  words and a second line" \
    "$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* t-seq: //p' | tr '\n' ' ' | sed 's/ $//')"
dev_run "sudo systemctl start t-remain" >/dev/null 2>&1
assert_eq "RemainAfterExit= stays active" "active" "$(state_of t-remain)"
dev_run "sudo systemctl stop t-remain" >/dev/null 2>&1
assert_contains "and ExecStop= takes it down" "t-remain: is down" "$(dev_run dmesg)"
assert_eq "a missing program fails at once" 1 "$(rc_of 'sudo systemctl start t-nofile')"
assert_contains "a key espix does not know is named, and skipped" "t-odd.service:4: ProtectSystem= in [Service] is not supported" \
    "$(dev_run dmesg)"

# --- order -------------------------------------------------------------------------------

assert_eq "starting a unit starts what it requires" 0 "$(rc_of 'sudo systemctl start t-second')"
assert_eq "which is up by then" "active" "$(state_of t-first)"
assert_contains "having been waited for" "waiting for t-first.service" "$(klog_of t-second.service)"
dev_run "sudo systemctl stop t-first" >/dev/null 2>&1
assert_eq "stopping it stops what requires it" "inactive" "$(state_of t-second)"
order=$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* init: \(t-[a-z]*\).service: stopping$/\1/p' | tail -2 | tr '\n' ' ')
assert_eq "and that goes first" "t-second t-first " "$order"
assert_eq "a requirement that fails fails the unit" 1 "$(rc_of 'sudo systemctl start t-needsbad')"
assert_contains "for that reason" "failed (dependency)" "$(dev_run 'systemctl status t-needsbad')"
assert_eq "so does one that does not exist" 1 "$(rc_of 'sudo systemctl start t-needsnone')"
assert_eq "units that wait for each other start all the same" 0 "$(rc_of 'sudo systemctl start t-loop1')"
assert_eq "a unit whose condition is not met is skipped, which is no failure" 0 "$(rc_of 'sudo systemctl start t-if')"
assert_contains "and says so" "Condition: not met" "$(dev_run 'systemctl status t-if')"
dev_run "sudo systemctl start t-ifany" >/dev/null 2>&1
assert_contains "of the conditions marked |, one is enough" "t-ifany: ran" "$(dev_run dmesg)"
assert_not_contains "and the skipped one never ran" "t-if: ran" "$(dev_run dmesg)"

# --- time --------------------------------------------------------------------------------

dev_run "sudo systemctl start t-deaf" >/dev/null 2>&1
sleep 0.5
before=$(date +%s)
dev_run "sudo systemctl stop t-deaf" >/dev/null 2>&1
took=$(($(date +%s) - before))
assert_contains "a service deaf to SIGTERM is killed" "did not stop in time, killing it" "$(klog_of t-deaf.service)"
[ "$took" -le 3 ] && espix_pass "after its TimeoutStopSec=" || espix_fail "after its TimeoutStopSec=" "took $took s"

dev_run "sudo systemctl start t-crash" >/dev/null 2>&1
sleep 2.5
dev_run "sudo systemctl stop t-crash" >/dev/null 2>&1
assert_contains "the restart delay doubles, up to its limit" "200 400 800 800" \
    "$(klog_of t-crash.service | sed -n 's/^starting again in \([0-9]*\) ms$/\1/p' | tr '\n' ' ')"
dev_run "sudo systemctl start t-limit" >/dev/null 2>&1
assert_eq "one that starts too often is left" "failed" "$(wait_for 6 failed t-limit)"
assert_contains "for that reason" "failed (start-limit-hit)" "$(dev_run 'systemctl status t-limit')"

assert_eq "a timer starts" 0 "$(rc_of 'sudo systemctl start t-tick.timer')"
assert_contains "and is listed" "t-tick.service" "$(dev_run 'systemctl list-timers')"
sleep 5
ticks=$(dev_run dmesg | grep -c 't-tick: tick')
[ "$ticks" -ge 2 ] && espix_pass "its service runs on time ($ticks times in 5 s)" || espix_fail "its service runs on time" "$ticks"
dev_run "sudo systemctl stop t-tick.timer" >/dev/null 2>&1

# --- as whom, where, and with what --------------------------------------------------------

assert_eq "a service runs as its User=" 0 "$(rc_of 'sudo systemctl start t-who')"
who=$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* t-who: //p')
assert_contains "with its ids" "uid=1000($ESPIX_USER)" "$who"
assert_contains "in its WorkingDirectory=" "/etc" "$who"
assert_contains "and its Environment=, quotes and all" "T_ONE=a b" "$who"
assert_contains "more than one to a line" "T_TWO=c" "$who"
assert_contains "and the user's HOME" "HOME=/home/$ESPIX_USER" "$who"
assert_eq "a user there is none of fails it" 1 "$(rc_of 'sudo systemctl start t-nouser')"

dev_run "sudo systemctl start t-both" >/dev/null 2>&1
assert_contains "what a program says on stderr is logged by the line" "this-is-stderr" "$(dev_run dmesg | grep 't-both: ')"

assert_eq "DynamicUser= needs no account" 0 "$(rc_of 'sudo systemctl start t-dyn')"
dyn=$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* t-dyn: //p')
uid=$(printf '%s\n' "$dyn" | sed -n 's/^uid=\([0-9]*\) .*/\1/p')
{ [ "${uid:-0}" -ge 61184 ] && [ "$uid" -le 65519 ]; } && espix_pass "it gets a uid of systemd's range" ||
    espix_fail "it gets a uid of systemd's range" "$uid"
assert_contains "and nobody's rights to others' files" "f=0 r=0 w=13 x=13 now=13 then=1" "$dyn"
assert_contains "StateDirectory= is named to it" "STATE_DIRECTORY=/var/lib/t-dyn" "$dyn"
assert_contains "and is its own to write" " $uid $uid 0 " "$(printf '%s\n' "$dyn" | grep mine | tr -s ' ')"
dev_run "sudo rm -r /var/lib/t-dyn" >/dev/null 2>&1
dev_run "sudo systemctl start t-bang" >/dev/null 2>&1
bang=$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* t-bang: //p')
uid=$(printf '%s\n' "$bang" | sed -n 's/^uid=\([0-9]*\) .*/\1/p' | tr '\n' ' ')
case "$uid" in
    "0 6"????" ") espix_pass "ExecStart=! starts as root, the next line as the unit's user" ;;
    *) espix_fail "ExecStart=! starts as root, the next line as the unit's user" "$uid" ;;
esac
assert_contains "and its StateDirectory= is that user's" " ${uid#0 }" "$(printf '%s\n' "$bang" | grep 't-bang/' | tr -s ' ')"
dev_run "sudo rm -r /var/lib/t-bang" >/dev/null 2>&1
assert_contains "RuntimeDirectory= is one in /run" "RUNTIME_DIRECTORY=/run/t-dyn" "$dyn"
assert_not_contains "which goes with the service" "t-dyn" "$(dev_run 'ls /run')"

# --- a service that says when it is up -------------------------------------------------------

assert_eq "what comes after a Type=notify service starts" 0 "$(rc_of 'sudo systemctl start t-later')"
log=$(dev_run dmesg | tr -d '\r' | grep -n 't-up.service: is up\|t-later.service: started' | tail -2)
assert_contains "once that says READY=1" "t-up.service: is up" "$(printf '%s\n' "$log" | head -1)"
assert_contains "and no sooner" "t-later.service: started" "$(printf '%s\n' "$log" | tail -1)"
assert_contains "its STATUS= is shown" 'Status: "serving"' "$(dev_run 'systemctl status t-up')"
assert_eq "it stops" 0 "$(rc_of 'sudo systemctl stop t-up')"
assert_eq "a child may say it with NotifyAccess=all" 0 "$(rc_of 'sudo systemctl start t-child')"
dev_run "sudo systemctl stop t-child" >/dev/null 2>&1
assert_eq "and not without: it is given up on" 1 "$(rc_of 'sudo systemctl start t-other')"
assert_contains "after TimeoutStartSec=" "failed (timeout)" "$(dev_run 'systemctl status t-other')"
assert_eq "one that ends without a word has failed" 1 "$(rc_of 'sudo systemctl start t-mute')"
assert_contains "though its status is 0" "failed (protocol)" "$(dev_run 'systemctl status t-mute')"

# /dev/log, which every libc's syslog() sends to.
dev_run "$APP devlog" >/dev/null 2>&1
log=$(dev_run dmesg | tr -d '\r')
assert_contains "syslog() lands in the log, with its level and pid" "] W devlog[" "$log"
assert_contains "a time stamp is left out" "] E stamped[7]: an error" "$log"
assert_contains "a line without a name gets its sender's" "] I testapp: bare text" "$log"
assert_contains "and each line is one" "] I two: line two" "$log"

# --- what is left behind -------------------------------------------------------------------

dev_run "sudo systemctl start t-family" >/dev/null 2>&1
child=$(dev_run dmesg | tr -d '\r' | sed -n 's/^.* t-family: orphan: child \([0-9]*\), .*$/\1/p' | tail -1)
sleep 0.5
if [ -n "$child" ]; then
    assert_eq "what a service leaves running ends with it" "" \
        "$(dev_run ps | sed '/^finished:/,$d' | awk -v p="$child" '$1 == p')"
else
    espix_fail "what a service leaves running ends with it" "no child pid"
fi

# An orphan of a login is init's child, and init reaps it with the status it ended with.
opid=$(dev_run "$APP orphan 3" | sed -n 's/^orphan: child \([0-9]*\), own session 1.*$/\1/p')
if [ -n "$opid" ]; then
    ps=$(dev_run ps | tr -d '\r')
    assert_eq "an orphan's parent is init" "1" "$(ppid "$opid")"
    reaped=""
    for i in 1 2 3 4 5 6 7 8; do
        reaped=$(dev_run 'dmesg' | grep -c "pid $opid exited (7), reaped by init")
        [ "$reaped" = 1 ] && break
        sleep 1
    done
    assert_eq "init reaps it with its status" "1" "$reaped"
else
    espix_fail "an orphan's parent is init" "no child pid"
fi

svc_clean
dev_run "rm -r /tmp/t-units" >/dev/null 2>&1
