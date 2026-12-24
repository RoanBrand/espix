# On the board, under BusyBox's shell: run.sh [first] [last]: each test here, 15 s at most; what fails, and a total.
cd "${0%/*}" || exit 1
first=${1:-1} last=${2:-999} i=0 ok=0 bad=0
for t in *; do
    [ "$t" = run.sh ] && continue
    i=$((i+1))
    [ $i -lt $first ] && continue
    [ $i -gt $last ] && break
    if timeout -s KILL 15 ./$t >/tmp/libc-test.out 2>&1 </dev/null; then
        ok=$((ok+1))
    else
        r=$?
        bad=$((bad+1))
        line=
        read -r line </tmp/libc-test.out
        echo "FAIL $t ($r) ${line##*/src/}"
    fi
done
rm -f /tmp/libc-test.out
echo "libc-test: $ok pass, $bad fail"
