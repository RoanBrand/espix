#!/bin/zsh
# Power cuts across ext4test's workload, each image recovered two ways:
#   A  e2fsck -fy replays the journal, as Linux would; any fix beyond the superblock's
#      free counts fails, and e2fsck -fn must then be clean.
#   B  espix's mount (ext4_recover, then the journal) replays it; e2fsck -fn must be clean.
# Needs e2fsprogs (brew install e2fsprogs) and tools/ext4-host/build.sh first.
#   JCSUM=1   a journal with Linux's checksums and 64-bit tags, as after Linux mounts it
#   CUTS="…"  the write counts to cut after; QUIET=1 prints failures only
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
else
	cuts=(3 10 30 100 300 1000 3000)
	for i in {1..24}; do cuts+=($(( total * i / 25 ))); done
fi
pending=0
for k in $cuts; do
	cp base.img c.img
	perl -e 'alarm shift; exec @ARGV' 30 ./ext4test c.img work $k > /dev/null 2>&1
	debugfs -R logdump c.img 2>/dev/null | grep -q 'descriptor block' && pending=$((pending + 1)) && tx=tx || tx=--
	cp c.img a.img; cp c.img b.img
	e2fsck -fy a.img > a.log 2>&1
	extra=$(grep -v -E "$allowed" a.log | head -5)
	e2fsck -fn a.img > a2.log 2>&1; ra=$?
	perl -e 'alarm shift; exec @ARGV' 30 ./ext4test b.img mount > b.log 2>&1; rm=$?
	e2fsck -fn b.img > b2.log 2>&1; rb=$?
	bextra=$(grep -v -E "$allowed" b2.log | head -5)
	verdict=ok
	if [ -n "$extra" ] || [ $ra -ne 0 ] || [ $rm -ne 0 ] || [ $rb -ne 0 ] || [ -n "$bextra" ]; then
		verdict=FAIL; fails=$((fails + 1))
	fi
	[ -n "$QUIET" ] && [ $verdict = ok ] || printf 'cut %6d %s  A: fsck-after-replay %d  B: mount %d fsck %d  %s\n' $k $tx $ra $rm $rb $verdict
	[ -n "$extra" ] && echo "$extra" | sed 's/^/    A: /'
	[ -n "$bextra" ] && echo "$bextra" | sed 's/^/    B: /'
	[ $rm -ne 0 ] && tail -2 b.log | sed 's/^/    B: /'
done
echo "sweep: ${#cuts} cuts, $pending with transactions to replay, $fails failed"
