#!/bin/zsh
# Power cuts across ext4test's workload, each image recovered two ways:
#   A  e2fsck -fy replays the journal, as Linux would; any fix beyond the superblock's
#      free counts fails, and e2fsck -fn must then be clean.
#   B  espix's mount (ext4_recover, then the journal) replays it; e2fsck -fn must be clean.
# Both must then hold every step that finished before the cut, and none after it.
# Needs e2fsprogs (brew install e2fsprogs) and tools/ext4-host/build.sh first.
#   JCSUM=1   a journal with Linux's checksums and 64-bit tags, as after Linux mounts it
#   CUTS="…"  the write counts to cut after; NCUTS=n  n random ones; QUIET=1 prints failures only
#   EXT4_WB=1 lwext4's write-back cache held for the whole mount
#   EXT4_EIO=1 a pull, not a cut: I/O after it fails, and the workload must end
#             by an error, never by an assert, a crash or a hang
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../../build-ext4host" || exit 1
export PATH=/opt/homebrew/opt/e2fsprogs/sbin:$PATH
mkopts=${MKOPTS:-}
rm -f base.img
mke2fs -q -F -t ext4 ${=mkopts} base.img 64M
if [ -n "$JCSUM" ]; then
	bs=$(dumpe2fs -h base.img 2>/dev/null | awk '/^Block size/ {print $3}')
	python3 "$here/jcsum.py" base.img $(( $(debugfs -R 'bmap <8> 0' base.img 2>/dev/null) * bs ))
fi
cp base.img full.img
total=$(./ext4test full.img work | awk '/^writes/ {print $2}')
echo "full run: $total writes"

allowed='^(Pass |e2fsck |[a-z0-9.]+: recovering journal|Free (blocks|inodes) count wrong \(|Fix\? (yes|no)|$|.*FILE SYSTEM WAS MODIFIED|[a-z0-9.]+: [0-9]+/[0-9]+ files|Inode [0-9]+ extent tree .*could be narrower|Optimize\? (yes|no))'
fails=0
if [ -n "$CUTS" ]; then
	cuts=(${=CUTS})
elif [ -n "$NCUTS" ]; then
	cuts=()
	for i in {1..$NCUTS}; do cuts+=($(( (RANDOM * 32768 + RANDOM) % total + 1 ))); done
else
	cuts=(3 10 30 100 300 1000 3000)
	for i in {1..24}; do cuts+=($(( total * i / 25 ))); done
fi
pending=0
for k in $cuts; do
	cp base.img c.img
	perl -e 'alarm shift; exec @ARGV' 30 ./ext4test c.img work $k > w.log 2>&1; rw=$?
	dur=$(awk '/^durable/ {d = $2} END {print d + 0}' w.log)
	debugfs -R logdump c.img 2>/dev/null | grep -q 'descriptor block' && pending=$((pending + 1)) && tx=tx || tx=--
	cp c.img a.img; cp c.img b.img
	e2fsck -fy a.img > a.log 2>&1
	extra=$(grep -v -E "$allowed" a.log | head -5)
	e2fsck -fn a.img > a2.log 2>&1; ra=$?
	./ext4test a.img verify-cut $dur > av.log 2>&1; va=$?
	perl -e 'alarm shift; exec @ARGV' 30 ./ext4test b.img mount > b.log 2>&1; rm=$?
	e2fsck -fn b.img > b2.log 2>&1; rb=$?
	./ext4test b.img verify-cut $dur > bv.log 2>&1; vb=$?
	bextra=$(grep -v -E "$allowed" b2.log | head -5)
	verdict=ok
	if [ -n "$extra" ] || [ $ra -ne 0 ] || [ $rm -ne 0 ] || [ $rb -ne 0 ] || [ -n "$bextra" ] ||
	   [ $va -ne 0 ] || [ $vb -ne 0 ] || { [ -n "$EXT4_EIO" ] && [ $rw -gt 1 ]; }; then
		verdict=FAIL; fails=$((fails + 1))
	fi
	[ -n "$QUIET" ] && [ $verdict = ok ] || printf 'cut %6d %s  work %3d steps %3s  A: fsck-after-replay %d data %d  B: mount %d fsck %d data %d  %s\n' $k $tx $rw $dur $ra $va $rm $rb $vb $verdict
	[ -n "$extra" ] && echo "$extra" | sed 's/^/    A: /'
	[ -n "$bextra" ] && echo "$bextra" | sed 's/^/    B: /'
	[ $rm -ne 0 ] && tail -2 b.log | sed 's/^/    B: /'
	[ -n "$EXT4_EIO" ] && [ $rw -gt 1 ] && grep -v '^durable' w.log | tail -3 | sed 's/^/    work: /'
	[ $va -ne 0 ] && head -3 av.log | sed 's/^/    A data: /'
	[ $vb -ne 0 ] && head -3 bv.log | sed 's/^/    B data: /'
done
echo "sweep: ${#cuts} cuts, $pending with transactions to replay, $fails failed"
