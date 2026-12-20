#!/bin/sh
# Build ext4test on a PC against espix's lwext4 tree (external/esp_lwext4), with ASan and UBSan.
#   BCACHE=n  lwext4's block cache in blocks (espix: 8)
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
L=$root/external/esp_lwext4
[ -d "$L/lwext4/src" ] || python3 "$root/tools/patch-lwext4.py"
out=$root/build-ext4host
mkdir -p "$out"
srcs=""
for f in ext4 ext4_balloc ext4_bcache ext4_bitmap ext4_block_group ext4_blockdev ext4_crc32 ext4_debug \
         ext4_dir ext4_dir_idx ext4_fs ext4_hash ext4_ialloc ext4_inode ext4_journal ext4_mbr ext4_mkfs \
         ext4_super ext4_trans; do
    srcs="$srcs $L/lwext4/src/$f.c"
done
cc -O1 -g -fsanitize=address,undefined -w ${BCACHE:+-DCONFIG_BLOCK_DEV_CACHE_SIZE=$BCACHE} -I"$here" -I"$L/lwext4/include" -I"$L/lwext4/blockdev/linux" \
   -I"$L/port" -o "$out/ext4test" "$here/ext4test.c" "$L/lwext4/blockdev/linux/file_dev.c" \
   "$L/port/lwext4_extent.c" "$L/port/lwext4_xattr_stub.c" $srcs
echo "built $out/ext4test"
