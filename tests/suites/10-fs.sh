# Filesystem: the commands, the mode bits, and the refusals.
#
# RESOURCES: none for the paths it makes -- they carry the worker number, so two of
# these side by side cannot see each other's files. The ext section at the end needs
# a volume attached and root to mount it, and skips loudly when neither is there.

T=/tmp/espix-test-fs-$ESPIX_WORKER
# The full name, not the stem: the two assertions below look at a listing of
# /tmp, where another worker's espix-test-fs-2 is also sitting. Matching the
# stem would let this suite see its neighbour's directory and call it its own
# -- and worse, the "it is gone now" assertion would fail on a directory that
# is none of its business.
TNAME=espix-test-fs-$ESPIX_WORKER

dev_run "rm -r $T" >/dev/null 2>&1
dev_run "mkdir $T" >/dev/null
assert_contains "mkdir creates a directory" "$TNAME" "$(dev_run 'ls -l /tmp')"
assert_status "mkdir -p makes the parents" 0 dev_status "mkdir -p $T/p/q/r && ls $T/p/q/r"
assert_status "and does not mind one that is there" 0 dev_status "mkdir -p $T/p/q"
assert_contains "a taken name is taken, whoever may write there" "File exists" "$(dev_run 'mkdir / 2>&1')"
# The parents the operand names, as written: from inside $T, p/q/r is three and no more.
assert_contains "rmdir -p takes the parents the operand names" "st=0" \
    "$(dev_run "cd $T && rmdir -p p/q/r; echo st=\$?; cd /home/$ESPIX_USER")"
assert_status "and leaves the directory it was run in" 0 dev_status "ls $T"
assert_not_contains "having taken p" "p/" "$(dev_run "ls $T")"

dev_run "echo hello-espix > $T/a.txt" >/dev/null
assert_eq "a file round-trips through the shell" "hello-espix" "$(dev_run "cat $T/a.txt")"
sums=$(dev_run "cat /lib/libc.so > /dev/shm/cat-$ESPIX_WORKER; sha256sum /lib/libc.so /dev/shm/cat-$ESPIX_WORKER; rm /dev/shm/cat-$ESPIX_WORKER")
assert_eq "cat copies a binary file as it is" 1 "$(awk '{print $1}' <<<"$sums" | sort -u | grep -c .)"

ls_out=$(dev_run "ls -l $T")
assert_contains "ls -l shows the file"        "a.txt"      "$ls_out"
assert_contains "ls -a lists . and .." "$(printf '.\n..')" "$(dev_run "ls -a $T")"
assert_contains "ls lists every operand, a directory under its name" "/etc:" "$(dev_run "ls $T /etc")"
assert_contains "a new file is 0644 by rule"  "-rw-r--r--" "$ls_out"
assert_contains "a new file is owned by its creator" "$ESPIX_USER" "$ls_out"

dev_run "chmod 600 $T/a.txt" >/dev/null
assert_contains "chmod is visible in ls -l" "-rw-------" "$(dev_run "ls -l $T/a.txt")"

dev_run "chmod 644 $T/a.txt" >/dev/null
assert_contains "chmod back to the rule's answer" "-rw-r--r--" "$(dev_run "ls -l $T/a.txt")"

# A new file has the mode its creator asked for, through the umask (022), as open(2) gives it:
# cp asks for the source's, so a private file stays private and a program stays runnable.
dev_run "chmod 600 $T/a.txt" >/dev/null
dev_run "cp $T/a.txt $T/private.txt" >/dev/null
assert_contains "cp of a 0600 file makes a 0600 file" "-rw-------" "$(dev_run "ls -l $T/private.txt")"
dev_run "chmod 644 $T/a.txt" >/dev/null
if dev_testapp_present; then
    dev_run "cp /home/$ESPIX_USER/testapp $T/prog" >/dev/null
    assert_contains "and of a program, a program that runs" "rc=4" "$(dev_run "$T/prog exit 4; echo rc=\$?")"
    dev_run "rm $T/prog" >/dev/null
fi
dev_run "rm $T/private.txt" >/dev/null

# Permissions are enforced, not decorative -- this is what the prompt sigil
# now depends on being true.
assert_contains "an ordinary account cannot read /etc/shadow" "denied" \
    "$(dev_run 'cat /etc/shadow')"
assert_contains "an ordinary account cannot read the wifi PSK" "denied" \
    "$(dev_run 'cat /etc/wifi.conf')"
assert_contains "an ordinary account cannot read the SSH host key" "denied" \
    "$(dev_run 'cat /etc/ssh/host_ecdsa_key')"
# /etc/hostname is 0644 and derived from the MAC, so assert on the shape
# rather than a literal -- the point is that a world-readable file is readable,
# not what this particular board is called.
assert_contains "world-readable files are still readable" "$ESPIX_TARGET-" \
    "$(dev_run 'cat /etc/hostname')"

# A folder as the target: into it, by the same name.
dev_run "mkdir $T/into; cp $T/a.txt $T/into; cp $T/a.txt $T/moved; mv $T/moved $T/into/" >/dev/null
assert_eq "cp and mv put a file into a folder" "a.txt moved" "$(dev_run "ls $T/into" | tr '\n' ' ' | sed 's/ $//')"
dev_run "rm -r $T/into" >/dev/null

# From one file system to another.
shm="/dev/shm/mv-$ESPIX_WORKER"
mv_out=$(dev_run "cp $T/a.txt $shm; chmod 600 $shm; mv $shm $T/back; ls -l $T/back; cat $T/back; ls $shm; rm $T/back")
assert_contains "mv to another file system keeps the contents" "hello-espix" "$mv_out"
assert_contains "and the permissions" "-rw-------" "$mv_out"
assert_contains "and the original is gone" "$shm: no such file" "$mv_out"

dev_run "mv $T/a.txt $T/b.txt" >/dev/null
b_out=$(dev_run "ls -l $T")
assert_contains "mv renames"          "b.txt" "$b_out"
assert_not_contains "the old name is gone" "a.txt" "$b_out"

dev_run "cp $T/b.txt $T/c.txt" >/dev/null
assert_eq "cp copies the contents" "hello-espix" "$(dev_run "cat $T/c.txt")"

# Opens of one file share it, and its name can change or go while they last.
if dev_testapp_present; then
    assert_eq "open files behave as Linux's do" "openfile ok" "$(dev_run "$DEV_TESTAPP openfile $T 2>&1")"
fi

dev_run "rm -r $T" >/dev/null
assert_not_contains "rm -r removes the tree" "$TNAME" "$(dev_run 'ls /tmp')"

# ---------------------------------------------------------------------------
# /dev: a directory espix answers for itself.
#
# It is not on littlefs, its entries come from the device table, and nothing
# under it is a name anyone may create or remove. An older image's /dev may
# still hold files; none of them may show up here.
# ---------------------------------------------------------------------------

dev_out=$(dev_run 'ls /dev')
assert_contains     "ls /dev lists the null device"    "null"    "$dev_out"
assert_contains     "ls /dev lists an OTA slot device" "ota0" "$dev_out"
assert_not_contains "ls /dev hides anything else"      "keep"    "$dev_out"
# ESP-IDF's own UART VFS is a separate mount at a longer prefix; /dev lists
# only what espix owns.
assert_not_contains "ls /dev does not list the UART VFS" "uart" "$dev_out"

assert_contains "/ is still a directory listing with dev in it" "dev" \
    "$(dev_run 'ls /')"

dev_l=$(dev_run 'ls -l /dev')
assert_contains "null is a character device"  "c"           "$dev_l"
assert_contains "null is world-writable"      "crw-rw-rw-"  "$dev_l"
assert_contains "an OTA slot is read-only"     "-r--r--r--"  "$dev_l"

assert_eq "cat /dev/null is empty" "" "$(dev_run 'cat /dev/null')"

# A non-root shell must be able to redirect into the sink -- which is why the
# permission check has to read the device's declared mode, not the rule's 0644.
assert_status "an ordinary account may write /dev/null" 0 dev_status \
    'echo swallowed > /dev/null'

# Nothing in /dev is editable, in either direction.
assert_status "touch /dev/x is refused"     1 dev_status 'touch /dev/x'
assert_status "mkdir /dev/x is refused"     1 dev_status 'mkdir /dev/x'
assert_status "rm /dev/null is refused"     1 dev_status 'rm /dev/null'
assert_status "rm -r /dev is refused"       1 dev_status 'rm -r /dev'
assert_status "chmod on a device is refused" 1 dev_status 'chmod 600 /dev/null'

# And /dev is still there afterwards, in its own right.
assert_contains "/dev survives the attempts" "null" "$(dev_run 'ls /dev')"

# --------------------------------------------------------------- sizes ---
#
# `df` is the only place a size is visible without a USB device attached, so it
# is where the formatter can be checked on a board with nothing plugged in.
#
# The unit table reaches 'T' because it stopped at 'G' for a while and printed a
# 3.1TB volume as "3214G" -- the same value `lsblk` and `ls` report through the
# same function, so one command covers all of them. A rootfs is far too small to
# reach T here; what this asserts is the shape below it, which is what a wrong
# bound breaks first.
df_h=$(dev_run 'df -h')
assert_contains "df -h renames the size column" "Size"        "$df_h"
assert_not_contains "df -h does not claim 1K blocks" "1K-blocks" "$df_h"
assert_contains "df -h names the root filesystem" "littlefs"    "$df_h"

# A rootfs is 12M, so no assertion here can reach the unit that was missing --
# the T boundary is where the bug was, and the numbers either side of it are not
# reachable from a board with a small volume on it. What this pair does cover is
# that the command still runs and lays its table out with the new widths; the
# boundary values are checked against a real 3.1TB disk by the USB suite, and
# against the formatter directly wherever espix_cmd_size() is compiled for a host.
#
# The plain column is a 64-bit count -- 1K-blocks of a 3.1TB volume is over 2^32,
# and it used to be formatted through an `unsigned`.
df_plain=$(dev_run 'df')
assert_contains "df names the block column" "1K-blocks" "$df_plain"
assert_contains "df still names the root filesystem" "littlefs" "$df_plain"

# ------------------------------------------------------- silent truncation ---
#
# readdir answers NULL for "no more entries" *and* for an I/O error, and only
# sets errno for the second. Until this was fixed `ls` never looked, so a walk
# that failed part-way printed a short listing and a count -- on a 3.1TB exFAT
# volume it once said "13 entries" for a directory holding 19, which reads as a
# directory that holds 13 things.
#
# The failing half of that is asserted against the real volume by 75-usb.sh.
# What is asserted here is the half that guards the fix: errno is cleared before
# every readdir, and a stale value read after a *successful* walk would make an
# ordinary listing claim a failure. A clean directory must stay quiet.
ls_ok=$(dev_run 'ls -l /')
assert_not_contains "a clean listing reports no read error" "stopped after" "$ls_ok"
assert_not_contains "a clean listing reports no I/O error"  "Input/output error" "$ls_ok"
assert_contains     "and still prints its count"            "entries" "$ls_ok"
assert_not_contains "the synthetic /dev listing is quiet too" "stopped after" \
    "$(dev_run 'ls -l /dev')"

# What the kernel keeps of a name (names.c) follows every change to it.
if dev_testapp_present; then
    assert_contains "stat() follows every change on the rootfs" "every one followed" \
        "$(dev_run "$DEV_TESTAPP names /tmp 150 $RANDOM")"
    assert_contains "file locks between two processes are as Linux's" "locks: 41 of 41" "$(dev_run "$DEV_TESTAPP locks /tmp/locks-$ESPIX_WORKER")"
    assert_contains "a file two processes map shared is one" "mapped: 31 of 31" "$(dev_run "$DEV_TESTAPP mapped /tmp/mapped-$ESPIX_WORKER")"
    links=/tmp/links-$ESPIX_WORKER
    dev_run "rm -r $links; mkdir $links" >/dev/null 2>&1
    assert_contains "symbolic links are Linux's" "links: 38 of 38" "$(dev_run "$DEV_TESTAPP links $links")"
    dev_run "rm -r $links" >/dev/null 2>&1
    assert_contains "files in memory are as Linux's" "shm: 47 of 47" "$(dev_run "$DEV_TESTAPP shm")"
    assert_contains "and are mapped shared" "mapped: 31 of 31" "$(dev_run "$DEV_TESTAPP mapped /dev/shm/mapped-$ESPIX_WORKER")"
    dev_run "mkdir /dev/shm/links" >/dev/null 2>&1
    assert_contains "and have links" "links: 38 of 38" "$(dev_run "$DEV_TESTAPP links /dev/shm/links")"
    dev_run "rm -r /dev/shm/links; mkdir /dev/shm/links" >/dev/null 2>&1
    assert_contains "and more names than one" "hardlinks: 37 of 37" "$(dev_run "$DEV_TESTAPP hardlinks /dev/shm/links")"
    dev_run "rm -r /dev/shm/links; mkdir /dev/shm/links $links" >/dev/null 2>&1
    assert_contains "named pipes are Linux's" "fifo: 34 of 34" "$(dev_run "$DEV_TESTAPP fifo $links")"
    assert_contains "and in memory" "fifo: 34 of 34" "$(dev_run "$DEV_TESTAPP fifo /dev/shm/links")"
    dev_run "rm -r /dev/shm/links $links" >/dev/null 2>&1
fi

# ------------------------------------------------------- links, in the shell ---
links=/tmp/lnsh-$ESPIX_WORKER
dev_run "rm -r $links; mkdir $links; mkdir $links/keep; echo kept > $links/keep/file; mkdir $links/go" >/dev/null 2>&1
dev_run "ln -s ../keep $links/go/dir; ln -s ../keep/file $links/go/file" >/dev/null 2>&1
assert_contains "ls -l says where a link leads" "dir -> ../keep" "$(dev_run "ls -l $links/go")"
assert_eq "cat goes through two of them" "kept" "$(dev_run "cat $links/go/dir/file")"
assert_eq "readlink -f gives the file itself" "$links/keep/file" "$(dev_run "readlink -f $links/go/dir/file")"
assert_not_contains "find does not walk through one" "go/dir/file" "$(dev_run "find $links/go")"
assert_eq "cd to a link is to the directory" "$links/keep" "$(dev_run "cd $links/go/dir; pwd; cd" | head -1)"
dev_run "echo old > $links/go/old" >/dev/null 2>&1
assert_status "ln without -s is refused on LittleFS" 1 dev_status "ln -f $links/keep/file $links/go/old"
assert_eq "and what it was to replace is still there" "old" "$(dev_run "cat $links/go/old")"
dev_run "rm -r $links/go" >/dev/null 2>&1
assert_eq "rm -r takes the links and leaves what they lead to" "kept" "$(dev_run "cat $links/keep/file")"
assert_status "and the directory of links is gone" 1 dev_status "ls $links/go"
dev_run "rm -r $links" >/dev/null 2>&1

# ------------------------------------------------------- a stick's volume ---
#
# Both truncates, which nothing else in the suite calls (cp reaches truncation by
# opening with O_TRUNC, which is the open path), on whatever volume the stick
# has: FAT first, then exFAT, then ext. Mounted for the session's user, so the
# file is its to write; and left as it was found, the file removed, the mount
# undone and one of /etc/fstab's put back. Skips loudly with no stick.
if ! vol=$(dev_stick_part vfat exfat ext4 ext3 ext2); then
    espix_skip "no FAT, exFAT or ext volume attached -- needs a stick on the OTG port"
elif ! dev_testapp_present; then
    espix_skip "test app not built -- run 'make test-app'"
else
    vol_part=${vol% *} vol_type=${vol#* }
    vol_mnt=/mnt/espix-vol-$ESPIX_WORKER
    vol_file=$vol_mnt/espix-trunc-$ESPIX_WORKER.txt
    dev_run "sudo mkdir -p $vol_mnt" >/dev/null 2>&1
    dev_part_borrow "$vol_part"
    case "$vol_type" in *fat) vol_checks=29 ;; *) vol_checks=35 ;; esac
    assert_eq "mount() and umount() answer as Linux's do on $vol_type" "mounts: $vol_checks of $vol_checks as Linux" \
        "$(dev_run "sudo $DEV_TESTAPP mounts /dev/$vol_part $vol_mnt $vol_type 2>&1")"
    mount_out=$(dev_run "sudo mount -o uid=$(dev_run 'id -u'),gid=$(dev_run 'id -g') $vol_part $vol_mnt 2>&1")
    if [ -n "$mount_out" ]; then
        espix_skip "could not mount $vol_part ($vol_type): $mount_out"
    else
        # An ext volume keeps its own owners, so the file is made the session's there.
        dev_run "sudo touch $vol_file; sudo chown $ESPIX_USER $vol_file" >/dev/null 2>&1
        trunc_out=$(dev_run "$DEV_TESTAPP truncate $vol_file 2000 2>&1")
        assert_contains "truncate() reaches a file on $vol_type" "truncate $vol_file 2000 ok" "$trunc_out"
        assert_contains "and ftruncate() takes it to half" "ftruncate $vol_file 1000 ok" "$trunc_out"
        assert_eq "open files behave as Linux's do on $vol_type" "openfile ok" \
            "$(dev_run "$DEV_TESTAPP openfile $vol_mnt 2>&1")"
        assert_contains "the volume reports what they left" "1000" "$(dev_run "ls -l $vol_file")"
        assert_eq "a file overwritten with less keeps nothing of the old one on $vol_type" "short" \
            "$(dev_run "echo a-long-line-to-overwrite > $vol_file; echo short > $vol_file; cat $vol_file")"
        dev_run "sudo mkdir $vol_mnt/espix-names; sudo chown $ESPIX_USER $vol_mnt/espix-names" >/dev/null 2>&1
        assert_contains "stat() follows every change on $vol_type" "every one followed" \
            "$(dev_run "$DEV_TESTAPP names $vol_mnt/espix-names 60 $RANDOM")"
        assert_contains "and its files take locks" "locks: 41 of 41" "$(dev_run "$DEV_TESTAPP locks $vol_mnt/espix-names/locks")"
        assert_contains "and are mapped shared" "mapped: 31 of 31" "$(dev_run "$DEV_TESTAPP mapped $vol_mnt/espix-names/mapped")"
        case "$vol_type" in ext*)
            dev_run "mkdir $vol_mnt/espix-names/links" >/dev/null 2>&1
            assert_contains "and its links are Linux's" "links: 38 of 38" "$(dev_run "$DEV_TESTAPP links $vol_mnt/espix-names/links")"
            dev_run "rm -r $vol_mnt/espix-names/links; mkdir $vol_mnt/espix-names/sock" >/dev/null 2>&1
            assert_contains "and its sockets" "unixsock: 128 of 128" "$(dev_run "$DEV_TESTAPP unixsock $vol_mnt/espix-names/sock")"
            dev_run "rm -r $vol_mnt/espix-names/sock" >/dev/null 2>&1 ;;
        esac
        dev_run "sudo rmdir $vol_mnt/espix-names" >/dev/null 2>&1
        dev_run "sudo rm $vol_file" >/dev/null 2>&1
        assert_status "and the file is gone again" 1 dev_status "ls $vol_file"
        case "$vol_type" in *fat)
            dev_run "sudo umount $vol_mnt; sudo mount $vol_part $vol_mnt" >/dev/null 2>&1
            assert_contains "a volume root mounted is not everyone's to write" "ermission denied" "$(dev_run "touch $vol_file 2>&1")"
            dev_run "sudo umount $vol_mnt; sudo mount -o umask=0 $vol_part $vol_mnt" >/dev/null 2>&1
            assert_status "unless its umask says so" 0 dev_status "touch $vol_file && rm $vol_file" ;;
        esac
        # Counting its free space holds it: a volume that went away under that took the board with it.
        dfs="df; df; df; df; df; df; df; df; df; df; df; df"
        again="sudo umount $vol_mnt; sudo mount $vol_part $vol_mnt"
        dev_once "$dfs" >/dev/null 2>&1 & df_a=$!
        dev_once "$dfs" >/dev/null 2>&1 & df_b=$!
        dev_run "$again; $again; $again; $again" >/dev/null 2>&1
        wait "$df_a" "$df_b"
        assert_contains "df in two sessions, and the volume unmounted and mounted meanwhile" "$vol_mnt" "$(dev_run df)"
        dev_run "sudo umount $vol_mnt" >/dev/null 2>&1
    fi
    dev_part_return "$vol_part"
    dev_run "sudo rmdir $vol_mnt" >/dev/null 2>&1
fi

# ------------------------------------------------- ext: the inodes are the rules ---
#
# ext keeps modes and owners in its inodes, so espix reads them rather than its own
# rule: a volume's permissions are the volume's, which is how Linux treats a
# filesystem that carries its own. `lost+found` is what makes that decisive without
# creating anything on the volume -- mke2fs always makes it 0700 and root-owned,
# where the rule would have said 0755 for a directory and given it to the mount's
# owner. Mounted read-only, so nobody's ext volume is written; and with the owner
# options a metadata-less volume needs, which one that keeps its own must ignore.
if ! ext=$(dev_stick_part ext4 ext3 ext2); then
    espix_skip "no ext volume attached -- needs a stick with one on the OTG port"
else
    ext_part=${ext% *}
    ext_mnt=/mnt/espix-ext-$ESPIX_WORKER
    dev_run "sudo mkdir -p $ext_mnt" >/dev/null 2>&1
    mount_out=$(dev_run "sudo mount -o ro,uid=1000,gid=1000 $ext_part $ext_mnt 2>&1")
    if [ -n "$mount_out" ]; then
        espix_skip "could not mount $ext_part: $mount_out"
    else
        listing=$(dev_run "ls -l $ext_mnt 2>&1")
        assert_contains "an ext volume's modes come from its inodes, not the rule" \
                        "drwx------" "$listing"
        assert_contains "and its owner is the inode's, not whoever mounted it" \
                        "root root" "$listing"

        # 0700 root, so the rule's 0755 for a directory would have let this through.
        assert_contains "a directory the volume keeps private is refused to esp" \
                        "ermission denied" "$(dev_run "ls $ext_mnt/lost+found 2>&1")"
        dev_run "sudo umount $ext_mnt" >/dev/null 2>&1

        # Asked for neither ro nor rw: ext writes go through experimental code, so read-only.
        dev_run "sudo mount -o uid=1000,gid=1000 $ext_part $ext_mnt" >/dev/null 2>&1
        assert_contains "an ext volume mounted without ro or rw is read-only" \
                        "$ext_mnt type ext4 (ro)" "$(dev_run "mount")"
        dev_run "sudo umount $ext_mnt; sudo chown $ESPIX_USER $ext_mnt" >/dev/null 2>&1
        assert_contains "a user may mount at a directory of their own, without its set-id bits" \
                        "$ext_mnt type ext4 (ro,nosuid)" "$(dev_run "mount $ext_part $ext_mnt; mount")"
        assert_status "and unmount it" 0 dev_status "umount $ext_mnt"
    fi
    dev_run "sudo rmdir $ext_mnt" >/dev/null 2>&1
fi

# ---------------------------------------------------------------------------
# Text utilities. R-P2.3.
#
# File arguments only, because reading standard input is R-P2.4 and a pipe is
# R-P2.5. grep's exit status is the point as much as its output -- 0 when a line
# matched, 1 when none did -- so it is asserted with the status helper.
# ---------------------------------------------------------------------------

TF=/tmp/espix-text-$ESPIX_WORKER.txt
dev_run "rm $TF" >/dev/null 2>&1

dev_run "echo one > $TF; echo two >> $TF; echo three >> $TF" >/dev/null

assert_eq "wc counts lines, words and bytes" "3 3 14" \
    "$(dev_run "wc $TF" | awk '{print $1, $2, $3}')"
assert_eq "head prints the first lines" "$(printf 'one\ntwo')" \
    "$(dev_run "head -n 2 $TF")"
assert_eq "tail prints the last line" "three" "$(dev_run "tail -n 1 $TF")"
assert_eq "sort orders the lines" "$(printf 'one\nthree\ntwo')" \
    "$(dev_run "sort $TF")"
assert_contains "grep prints the matching line" "two" "$(dev_run "grep two $TF")"
assert_eq "grep -c counts the matching lines" "2" "$(dev_run "grep -c e $TF")"

# grep's status is what a conditional hangs off, so it is checked directly
# rather than through its output.
assert_status "grep exits 0 when it matches" 0 dev_status "grep two $TF"
assert_status "grep exits 1 when nothing matches" 1 dev_status "grep nope $TF"

assert_status "true exits 0"  0 dev_status "true"
assert_status "false exits 1" 1 dev_status "false"

assert_status "test -f is true for a file" 0 dev_status "test -f $TF"
assert_status "test -e is false for a missing file" 1 \
    dev_status "test -e /tmp/espix-nope-$ESPIX_WORKER"

# Standard input: the `<` target, or with none the session's own stream, as on
# Linux.
assert_eq "wc reads standard input through <" "3 3 14" \
    "$(dev_run "wc < $TF" | awk '{print $1, $2, $3}')"
assert_eq "grep reads standard input through <" "two" \
    "$(dev_run "grep two < $TF")"
assert_eq "sort reads standard input through <" "$(printf 'one\nthree\ntwo')" \
    "$(dev_run "sort < $TF")"
assert_eq "cat reads standard input through <" "$(printf 'one\ntwo\nthree')" \
    "$(dev_run "cat < $TF")"
assert_eq "with no file and no <, a builtin reads the session's stdin" "2" \
    "$(printf 'a\nb\n' | dev_ssh_raw "wc -l" 2>/dev/null | tr -d ' \r')"
assert_status "and an empty stdin ends it rather than blocking" 0 \
    dev_status "wc" </dev/null

# `|`: a pipeline. Every stage but the last runs on a task of its own with a
# copy of the session, and a StreamBuffer carries the bytes. R-P2.5. Builtins
# only for now -- an app's stdout is its session stream, which a pipe cannot
# reach without the descriptor plumbing -- and a program operand says so rather
# than running into the terminal.
assert_eq "a pipe feeds one command into the next" "two" \
    "$(dev_run "cat $TF | grep two")"
assert_eq "a three-stage pipeline works" "2" \
    "$(dev_run "cat $TF | grep e | wc -l" | awk '{print $1}')"
assert_eq "a pipe sorts what it is given" "$(printf 'two\nthree\none')" \
    "$(dev_run "cat $TF | sort -r")"
PPD=/tmp/espix-pipe-$ESPIX_WORKER
dev_run "rm -r $PPD" >/dev/null 2>&1
dev_run "mkdir $PPD; echo a > $PPD/a; echo b > $PPD/b; echo c > $PPD/c" >/dev/null
assert_eq "ls into wc counts the lines" "3" \
    "$(dev_run "ls $PPD | wc -l" | awk '{print $1}')"
# A reader that stops early. The file is larger than the pipe's 1 KB plus
# stdio's buffers, so the writer is still blocked on a full pipe when head
# returns -- which once left cat, and the whole line, waiting for good.
big_dir=$(espix_mktemp_dir)
seq 1 800 > "$big_dir/lines"
dev_push "$big_dir/lines" "$PPD/lines" >/dev/null
rm -rf "$big_dir"
assert_eq "a pipe ends when its reader stops early" "1" \
    "$(dev_run "cat $PPD/lines | head -n 1")"
assert_eq "and the session goes on" "ok" "$(dev_run "echo ok")"
assert_contains "a program stage is refused, not run into the terminal" \
    "pipes are for builtins" \
    "$(dev_run "echo x | /home/$ESPIX_USER/testapp argv" 2>&1)"
dev_run "rm -r $PPD" >/dev/null 2>&1

dev_run "rm $TF" >/dev/null 2>&1


# The rootfs image must not carry macOS metadata. .DS_Store is gitignored and
# never committed, but make-fs-image.sh packs the source directory verbatim, so
# one used to ride in and show up in the root listing.
assert_not_contains "the root carries no macOS metadata" ".DS_Store" \
    "$(dev_run 'ls -a /')"
assert_not_contains "and none under /home" ".DS_Store" "$(dev_run 'ls -a /home')"

# rm option handling: -r and -R recurse, -f ignores a missing path, flags
# combine in any order, -- ends them. R-P2.9.
rmroot=/tmp/rm-opt-$$
dev_run "mkdir $rmroot" >/dev/null 2>&1
dev_run "echo x > $rmroot/f" >/dev/null 2>&1
dev_run "rm -rf $rmroot" >/dev/null 2>&1
assert_status "rm -rf removes a tree" 1 dev_status "ls $rmroot"

assert_status "rm -f on a missing path is not an error" 0     dev_status 'rm -f /tmp/no-such-rm-target'
assert_status "rm on a missing path reports it" 1     dev_status 'rm /tmp/no-such-rm-target'
assert_status "rm -f with no operands succeeds" 0 dev_status 'rm -f'
assert_status "rm with no operands is a usage error" 1 dev_status 'rm'

dev_run "mkdir $rmroot" >/dev/null 2>&1
assert_status "rm -fr works" 0 dev_status "rm -fr $rmroot"
dev_run "mkdir $rmroot" >/dev/null 2>&1
assert_status "rm -Rf works" 0 dev_status "rm -Rf $rmroot"
dev_run "mkdir $rmroot" >/dev/null 2>&1
assert_status "rm -- accepts the path after it" 0 dev_status "rm -rf -- $rmroot"

assert_status "rm refuses an unknown option" 1 dev_status 'rm -q /tmp'
assert_status "rm -rf / is refused" 1 dev_status 'rm -rf /'
