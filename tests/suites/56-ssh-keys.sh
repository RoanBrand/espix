# Logging in with a key: ~/.ssh/authorized_keys, what is refused, and sshd_config.
#
# RESOURCES: exclusive -- it switches password logins off for a moment, and every suite uses them.
# It moves the account's own authorized_keys and sshd_config aside, and puts them back. The
# suite's own session is open all along, whatever it does to the settings.

SK=$(mktemp -d "${TMPDIR:-/tmp}/espix-keys.XXXXXX")
HOME_D="/home/$ESPIX_USER"
AUTH="$HOME_D/.ssh/authorized_keys"
CONF=/etc/ssh/sshd_config

for t in ed25519 ecdsa rsa; do
    ssh-keygen -q -t $t -N '' -C "suite-$t" -f "$SK/$t"
done
ssh-keygen -q -t ed25519 -N '' -C stranger -f "$SK/stranger"

key_login() {       # <key> [command]: by that key and nothing else
    SSH_AUTH_SOCK='' espix_timeout 20 ssh $DEV_SSH_OPTS -o LogLevel=ERROR -o BatchMode=yes -o IdentitiesOnly=yes \
        -o ControlMaster=no -o ControlPath=none -i "$SK/$1" "$ESPIX_USER@$ESPIX_HOST" "${2:-whoami}" 2>&1 | tr -d '\r'
}
put_keys() {        # <line>...: the account's authorized_keys, 0600
    printf '%s\n' "$@" > "$SK/auth"
    dev_push "$SK/auth" "$AUTH" >/dev/null
    dev_run "chmod 600 $AUTH" >/dev/null 2>&1
}
put_conf() {        # <line>
    dev_run "echo $1 > /tmp/sk-conf" >/dev/null 2>&1
    dev_run "sudo cp /tmp/sk-conf $CONF" >/dev/null 2>&1
}

dev_run "mkdir -p $HOME_D/.ssh" >/dev/null 2>&1
dev_status "ls $AUTH.keep" || dev_run "mv $AUTH $AUTH.keep" >/dev/null 2>&1
dev_status "ls $CONF.keep" || dev_run "sudo mv $CONF $CONF.keep" >/dev/null 2>&1

assert_contains "with no authorized_keys no key logs in" "Permission denied" "$(key_login ed25519)"

put_keys "# a comment" "" "$(cat "$SK/ed25519.pub")" "$(cat "$SK/ecdsa.pub")" "$(cat "$SK/rsa.pub")"
for t in ed25519 ecdsa rsa; do
    assert_eq "an $t key logs in" "$ESPIX_USER" "$(key_login $t)"
done
assert_contains "one that is not listed does not" "Permission denied" "$(key_login stranger)"
echo "put $SK/auth /tmp/sk-sftp" > "$SK/batch"
SSH_AUTH_SOCK='' espix_timeout 20 sftp $DEV_SSH_OPTS -q -o BatchMode=yes -o IdentitiesOnly=yes -i "$SK/ed25519" \
    -b "$SK/batch" "$ESPIX_USER@$ESPIX_HOST" >/dev/null 2>&1
assert_eq "sftp takes a key too" 0 "$?"

"${ESPIX_PYTHON:-python3}" "$ESPIX_ROOT/tests/lib/bad_agent.py" "$SK/agent" "$SK/ed25519.pub" >/dev/null 2>&1 &
agent=$!
sleep 0.5
forged=$(SSH_AUTH_SOCK="$SK/agent" espix_timeout 20 ssh $DEV_SSH_OPTS -o LogLevel=ERROR -o BatchMode=yes -F /dev/null \
    "$ESPIX_USER@$ESPIX_HOST" whoami 2>&1)
kill "$agent" 2>/dev/null; wait "$agent" 2>/dev/null
assert_contains "a listed key with a wrong signature does not" "Permission denied" "$forged"
assert_contains "and is noticed" "bad signature from a key of $ESPIX_USER's" "$(dev_run dmesg)"

put_keys "restrict,command=\"true\" $(cat "$SK/ed25519.pub")"
assert_contains "a key with options is not used" "Permission denied" "$(key_login ed25519)"
assert_contains "and the log says why" "options are not supported" "$(dev_run dmesg)"

put_keys "$(cat "$SK/ed25519.pub")"
dev_run "chmod 666 $AUTH" >/dev/null 2>&1
assert_contains "nor one in a file others can write" "Permission denied" "$(key_login ed25519)"
dev_run "chmod 600 $AUTH" >/dev/null 2>&1
dev_run "chmod 777 $HOME_D/.ssh" >/dev/null 2>&1
assert_contains "or in a directory they can" "Permission denied" "$(key_login ed25519)"
dev_run "chmod 700 $HOME_D/.ssh" >/dev/null 2>&1
assert_eq "put right, it is used again" "$ESPIX_USER" "$(key_login ed25519)"

put_conf "PasswordAuthentication no"
assert_contains "PasswordAuthentication no leaves only keys" "Permission denied (publickey)" "$(key_login stranger)"
assert_eq "which still work" "$ESPIX_USER" "$(key_login ed25519)"
dev_run "sudo rm $CONF" >/dev/null 2>&1
assert_contains "without it a password does again" "(publickey,password)" "$(key_login stranger)"

# New session keys while data flows, as PuTTY asks for every hour and OpenSSH after its RekeyLimit.
head -c 300000 /dev/urandom > "$SK/rekey"
printf 'put %s /tmp/sk-sftp\nget /tmp/sk-sftp %s\n' "$SK/rekey" "$SK/rekey.back" > "$SK/batch"
SSH_AUTH_SOCK='' espix_timeout 60 sftp $DEV_SSH_OPTS -v -o RekeyLimit=32K -o BatchMode=yes -o IdentitiesOnly=yes \
    -i "$SK/ed25519" -b "$SK/batch" "$ESPIX_USER@$ESPIX_HOST" >"$SK/rekey.log" 2>&1
assert_eq "a transfer outlives its session keys" "$(cksum < "$SK/rekey")" "$(cksum < "$SK/rekey.back")"
n=$(grep -c "SSH2_MSG_NEWKEYS received" "$SK/rekey.log")
if [ "$n" -gt 10 ]; then
    espix_pass "which were replaced on the way"
else
    espix_fail "which were replaced on the way" "$n key exchanges"
fi
assert_contains "a command's output too" "rekeyed" "$(SSH_AUTH_SOCK='' espix_timeout 30 ssh $DEV_SSH_OPTS \
    -o LogLevel=ERROR -o RekeyLimit=1K -o BatchMode=yes -o IdentitiesOnly=yes -i "$SK/ed25519" \
    "$ESPIX_USER@$ESPIX_HOST" 'dmesg; ls -l /lib; echo rekeyed' 2>&1 | tail -1)"

# One at a time: without PSRAM a board has three connections, and this session is one.
hostkeys=$(for t in ecdsa ed25519; do ssh-keyscan -T 10 -t $t "$ESPIX_HOST" 2>/dev/null; done | awk '!/^#/ {print $2}' | tr '\n' ' ')
assert_eq "the host has an ed25519 key, and the ecdsa one it had" "ecdsa-sha2-nistp256 ssh-ed25519 " "$hostkeys"

dev_run "sudo mv $CONF.keep $CONF" >/dev/null 2>&1
dev_run "rm $AUTH" >/dev/null 2>&1
dev_run "mv $AUTH.keep $AUTH" >/dev/null 2>&1
dev_run "rm /tmp/sk-conf" >/dev/null 2>&1
dev_run "rm /tmp/sk-sftp" >/dev/null 2>&1
rm -rf "$SK"
