# Packages: from a signed source in a folder, in and out again. What is in them is in data/pkg/make.sh.
#
# RESOURCES: none -- it puts /etc/pkg/sources back. Its package is t-pkg.

DATA="$(cd "$(dirname "${BASH_SOURCE[0]}")/../data/pkg" && pwd)"
W="/home/$ESPIX_USER/t-pkg-$ESPIX_WORKER"
SRC=/etc/pkg/sources
HAD=$(dev_run "test -e $SRC && echo yes" | tr -d '\r')
T=/usr/share/t-pkg

pkg() { dev_run "sudo pkg $*" 2>&1 | tr -d '\r'; }
from() {        # <one, two or wrong>: where the packages come from now, and only there
    dev_run "echo 'espix -' > $W/sources; echo 't-test $W/$1 $(tail -1 "$DATA/key.pub")' >> $W/sources; sudo cp $W/sources $SRC" >/dev/null
}

[ "$HAD" != yes ] || dev_run "sudo cp $SRC $SRC.t-saved" >/dev/null
batch=$(mktemp "${TMPDIR:-/tmp}/espix-pkg.XXXXXX")
{
    echo "mkdir $W"
    echo "put $DATA/evil.deb $W/evil.deb"
    for s in one two wrong; do
        printf 'mkdir %s\n' "$W/$s" "$W/$s/pool" "$W/$s/$ESPIX_TARGET"
        printf 'put %s %s\n' "$DATA/$s/Packages.gz" "$W/$s/$ESPIX_TARGET/Packages.gz" \
            "$DATA/$s/Packages.gz.minisig" "$W/$s/$ESPIX_TARGET/Packages.gz.minisig"
        for deb in "$DATA/$s/pool"/*.deb; do
            echo "put $deb $W/$s/pool/${deb##*/}"
        done
    done
} > "$batch"
dev_sftp "$batch" >/dev/null
rm -f "$batch"
dev_run "sudo mkdir -p /etc/pkg" >/dev/null 2>&1

# --- in -----------------------------------------------------------------------------------
from one
assert_eq "update reads a signed source" "1 package to choose from" "$(pkg update)"
assert_contains "search finds it" "t-pkg" "$(dev_run "pkg search test")"
assert_eq "an ordinary account installs nothing" "pkg: only root may do that: sudo pkg ..." \
    "$(dev_run "pkg install t-pkg" 2>&1 | tr -d '\r' | head -1)"
assert_eq "install" "installed t-pkg 1-1" "$(pkg install t-pkg)"
assert_eq "its files are there, and root's" "version 1 root root" \
    "$(dev_run "cat $T/link; ls -l $T/version" | tr -d '\r' | awk 'NR == 1 { v = $0 } NR == 2 { print v, $2, $3 }')"
assert_contains "list has it" "t-pkg                1-1" "$(dev_run "pkg list")"
assert_eq "files names what it brought" "/etc/t-pkg.conf $T/link $T/v1/file $T/version" \
    "$(dev_run "pkg files t-pkg" | tr -d '\r' | sort | tr '\n' ' ' | sed 's/ $//')"

# --- a newer one --------------------------------------------------------------------------
dev_run "echo 'setting = mine' > $W/conf; sudo cp $W/conf /etc/t-pkg.conf" >/dev/null
from wrong
assert_contains "a source signed by somebody else is refused" "signed with another key" "$(pkg update)"
assert_eq "and brings nothing" "nothing newer" "$(pkg upgrade t-pkg)"
from two
pkg update >/dev/null
assert_eq "upgrade keeps a changed setting" \
    "/etc/t-pkg.conf was changed here and stays; the new one is /etc/t-pkg.conf.new installed t-pkg 2-1, was 1-1" \
    "$(pkg upgrade t-pkg | tr '\n' ' ' | sed 's/ $//')"
assert_eq "as it was, with the new one beside it" "setting = mine setting = 2" \
    "$(dev_run "cat /etc/t-pkg.conf /etc/t-pkg.conf.new" | tr -d '\r' | tr '\n' ' ' | sed 's/ $//')"
assert_eq "the files are the new ones, and only those" "version 2 link v2 version" \
    "$(dev_run "cat $T/version; ls -1 $T" | tr -d '\r/' | tr '\n' ' ' | sed 's/ $//')"
from one
assert_contains "an older index than the last is refused" "older than the one that is here" "$(pkg update)"

# --- out ----------------------------------------------------------------------------------
assert_eq "remove" "t-pkg is gone" "$(pkg remove t-pkg)"
assert_eq "nothing of it stays but the changed setting" "/etc/t-pkg.conf" \
    "$(dev_run "ls -d $T /etc/t-pkg.conf /etc/t-pkg.conf.new" 2>/dev/null | tr -d '\r' | grep -v 'no such' | tr '\n' ' ' | sed 's/ $//')"

# --- what it will not do -----------------------------------------------------------------
dev_run "sudo mkdir $T; echo mine > $W/version; sudo cp $W/version $T/version" >/dev/null
assert_contains "a file that is no package's stays" "$T/version is there already" "$(pkg install $W/one/pool/t-pkg_1-1_all.deb)"
assert_eq "as it was" "mine" "$(dev_run "cat $T/version" | tr -d '\r')"
assert_contains "a path out of its folders is refused" "t-evil: it is" "$(pkg install $W/evil.deb)"
assert_eq "and nothing of that package is there" "" \
    "$(dev_run "ls -d /usr/share/t-evil /usr/share/t-evil.pkgnew /etc/t-evil" 2>/dev/null | tr -d '\r' | grep -v 'no such')"

dev_run "sudo rm -r $T; sudo rm /etc/t-pkg.conf; rm -r $W; sudo rm /var/lib/pkg/lists/t-test.gz; sudo rm /var/lib/pkg/lists/t-test.sig" >/dev/null 2>&1
if [ "$HAD" = yes ]; then
    dev_run "sudo mv $SRC.t-saved $SRC" >/dev/null
else
    dev_run "sudo rm $SRC" >/dev/null
fi
