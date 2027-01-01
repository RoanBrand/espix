# Identity: who you are, what that lets you do, and what it does not.
#
# RESOURCES: none -- `sudo <cmd>` raises privilege for that one command and
# nothing outlives it, so a second session running beside this one is
# unaffected. It was marked unsafe on the assumption that it was not.

assert_contains "id names the user"  "($ESPIX_USER)" "$(dev_run 'id')"
assert_eq "id -un is the name alone" "$ESPIX_USER" "$(dev_run 'id -un')"
assert_eq "id -u is the number" "$(dev_run 'id' | sed -n 's/^uid=\([0-9]*\).*/\1/p')" "$(dev_run 'id -u')"
assert_eq "id -g is the group's" "$(dev_run 'id' | sed -n 's/.*gid=\([0-9]*\).*/\1/p')" "$(dev_run 'id -g')"
assert_contains "groups lists a group" "$ESPIX_USER" "$(dev_run 'groups')"

# sudo is gated by /etc/sudoers, which ships seeded with %sudo the way Debian
# does it.
assert_contains "sudo reaches root"  "uid=0" "$(dev_run 'sudo id')"
assert_contains "sudo can read a root-only file" "root:" "$(dev_run 'sudo cat /etc/shadow')"
assert_eq "sudo keeps a quoted word whole" "$(printf '[a b]\n[c]')" "$(dev_run "sudo printf '[%s]\n' 'a b' c")"
assert_eq "and runs nothing that is in one" "a; echo b > c" "$(dev_run "sudo echo 'a; echo b > c'")"

# root is a real account, and it is locked: reachable through sudo, never by
# logging in.
assert_contains "root is locked in /etc/shadow" "root:!:" "$(dev_run 'sudo cat /etc/shadow')"

# The accounts are anyone's to read, in Linux's format; the hashes are not among them.
passwd_out=$(dev_run 'cat /etc/passwd')
assert_contains "anyone reads /etc/passwd" "root:x:0:0::/:/bin/sh" "$passwd_out"
assert_not_contains "which holds no hash" 'pbkdf2' "$passwd_out"
assert_contains "/etc/group is Linux's too" "root:x:0:" "$(dev_run 'cat /etc/group')"

# Changing another account's password is root's alone.
assert_contains "passwd refuses another account without root" "only root" \
    "$(dev_run 'passwd root somepassword')"
if dev_has_psram; then
    assert_contains "so are the SMB passwords" "only root" "$(dev_run "smbpasswd $ESPIX_USER somepassword")"
    assert_contains "which are for accounts there are" "no such user" "$(dev_run 'sudo smbpasswd -a nosuch somepassword')"
fi

# The same identity, asked from the app side. geteuid() and getegid() are published
# to apps because their absence is not a failed call but a failed *load*: testapp
# died with `undefined symbol: geteuid` once and would have taken every suite using
# it along. The shell's `id` above is the other side of this comparison.
if ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
else
    app_out=$(dev_run "/home/$ESPIX_USER/testapp id")
    shell_uid=$(dev_run 'id' | sed -n 's/^uid=\([0-9]*\).*/\1/p')
    app_uid=$(printf '%s\n' "$app_out" | sed -n 's/^uid=\([0-9]*\).*/\1/p')

    if [ -z "$shell_uid" ] || [ -z "$app_uid" ]; then
        espix_fail "an app is told its own uid" \
                   "shell gave '$shell_uid', the app gave '$app_uid'"
    else
        assert_eq "an app's uid is the shell's" "$shell_uid" "$app_uid"
    fi
fi

# capget, as Linux answers it for espix's model: uid 0 holds every capability and anyone else none.
if dev_testapp_present; then
    CAPS="/home/$ESPIX_USER/testapp caps"
    out=$(dev_run "$CAPS")
    assert_contains "capget: a user's process holds no capability" \
        "rc 0 errno 0 permitted 0000000000000000 effective 0000000000000000" "$out"
    assert_contains "capget refuses a version it does not know, and names its own" \
        "bad version rc -1 errno 22 version 20080522" "$out"
    assert_contains "capget: root holds every capability, and inherits none" \
        "rc 0 errno 0 permitted 000001ffffffffff effective 000001ffffffffff inheritable 0000000000000000" \
        "$(dev_run "sudo $CAPS")"
    assert_contains "capget reads another process: init, which is root" \
        "pid 1 rc 0 errno 0 permitted 000001ffffffffff" "$(dev_run "$CAPS 1")"
    assert_contains "capget of a process that is gone is ESRCH" "pid 99999 rc -1 errno 3" \
        "$(dev_run "$CAPS 99999")"

    # access(), utime() and opendir() by Linux's rules. 1 is EPERM, 2 ENOENT, 13 EACCES, 20 ENOTDIR.
    MAY="/home/$ESPIX_USER/testapp may"
    assert_contains "a root-only file is nothing to a user but there" "may f=0 r=13 w=13 x=13 now=13 then=1 dir=20" \
        "$(dev_run "$MAY /etc/shadow")"
    assert_contains "a readable one is only read" "may f=0 r=0 w=13 x=13 now=13 then=1 dir=20" "$(dev_run "$MAY /etc/passwd")"
    assert_contains "their own file is theirs" "may f=0 r=0 w=0 x=13 now=0 then=0 dir=20" \
        "$(dev_run "echo x > /tmp/may.$$; $MAY /tmp/may.$$; rm /tmp/may.$$")"
    assert_contains "a missing file is missing" "may f=2 r=2 w=2 x=2 now=2 then=2 dir=2" "$(dev_run "$MAY /tmp/none.$$")"

    # A folder that is not theirs to search hides what is in it, whatever the file's own mode.
    D=/tmp/shut.$$
    dev_run "sudo mkdir $D; sudo mkdir $D/in; sudo cp /etc/hostname $D/in/f; sudo chmod 700 $D" >/dev/null
    assert_contains "nothing under a closed folder is there to a user" "may f=13 r=13 w=13 x=13 now=13 then=13 dir=13" \
        "$(dev_run "$MAY $D/in/f")"
    assert_contains "nor can they enter it" "ermission denied" "$(dev_run "cd $D")"
    assert_contains "nor follow a link into it" "ermission denied" "$(dev_run "ln -s $D/in/f /tmp/into.$$; cat /tmp/into.$$; rm /tmp/into.$$")"
    assert_not_contains "root can" "denied" "$(dev_run "sudo cat $D/in/f")"
    dev_run "sudo chmod 711 $D" >/dev/null
    assert_contains "one they may search but not read opens by name" "may f=0 r=0 w=13 x=13 now=13 then=1 dir=20" \
        "$(dev_run "$MAY $D/in/f")"
    assert_contains "and is not listed" "ermission denied" "$(dev_run "ls $D")"
    dev_run "sudo rm -r $D" >/dev/null

    # getgroups() agrees with id's groups, the same list by another road.
    want=$(dev_run 'id' | sed -n 's/.*groups=//p' | tr ',' '\n' | sed 's/(.*//' | sort -n | tr '\n' ' ')
    got=$(printf '%s\n' "$out" | sed -n 's/^caps: groups [0-9]* (count [0-9]*)://p' | tr ' ' '\n' | sed '/^$/d' |
          sort -n | tr '\n' ' ')
    assert_eq "getgroups() lists the groups id does" "$want" "$got"

    # setuid and friends, by Linux's rules: a user may only name what they hold. /etc/shadow is root's alone.
    SETID="/home/$ESPIX_USER/testapp setid /etc/shadow"
    uid=$(dev_run 'id -u')
    gid=$(dev_run 'id -g')
    out=$(dev_run "$SETID")
    assert_contains "setuid(0) is refused to a user" "setuid(0) rc -1 errno 1" "$out"
    assert_contains "a user may setuid to their own uid" "setuid(self) rc 0 errno 0" "$out"
    assert_contains "setgid(0) is refused to a user" "setgid(0) rc -1 errno 1" "$out"
    assert_contains "setgroups is root's" "setgroups rc -1 errno 1" "$out"
    assert_contains "an app's thread is held to its process's permissions" \
        "thread uid $uid open errno 13" "$out"

    # Root becomes the user, as a daemon's drop_privileges() does; it holds for good, for threads and children.
    out=$(dev_run "sudo $SETID $ESPIX_USER")
    assert_contains "setgroups refuses more than NGROUPS_MAX" "setgroups(too many) rc -1 errno 22" "$out"
    assert_contains "initgroups succeeds for root" "initgroups rc 0 errno 0" "$out"
    got=$(printf '%s\n' "$out" | sed -n 's/^setid: groups [0-9]*://p' | tr ' ' '\n' | sed '/^$/d' |
          sort -n | tr '\n' ' ')
    assert_eq "initgroups gives the groups id lists" "$want" "$got"
    assert_contains "root's setgid and setuid take" "now uid $uid euid $uid gid $gid egid $gid" "$out"
    assert_contains "a uid root gave up is gone" "setuid(0) after rc -1 errno 1" "$out"
    assert_contains "the dropped process cannot read root's file" "setid: open errno 13" "$out"
    assert_contains "nor can its thread" "thread uid $uid open errno 13" "$out"
    assert_contains "its child runs as the user" "uid=$uid gid=$gid euid=$uid egid=$gid" "$out"
fi
