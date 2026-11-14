#!/bin/bash
# make-ext-fixtures.sh OUTDIR - ext2/3/4 disk images for the ext backend tests.
#
# Every image is a 256 MB sparse file made with e2fsprogs' mke2fs (1.47) and holds a
# small tree (made with mke2fs -d) so a read-only "ls" has something to show.
#
#   clean-ext2.img      mke2fs -t ext2            clean, writable
#   clean-ext3.img      mke2fs -t ext3            clean, writable (journal never used)
#   clean-ext4.img      mke2fs -t ext4            clean, writable; current defaults:
#                       metadata_csum, metadata_csum_seed, 64bit, flex_bg, orphan_file...
#   clean-ext4-4k.img   mke2fs -t ext4 -b 4096    same with 4 KiB blocks
#   recovery-ext4.img   ext4 with the needs_recovery flag set (debugfs "feature
#                       needs_recovery"), as after Linux crashed or the disk was pulled:
#                       journal replay needed -> read-only only
#   dirty-ext4.img      s_state 0 (debugfs "ssv state 0"): not cleanly unmounted -> read-only
#   errors-ext4.img     s_state 2 (debugfs "ssv state 2"): errors recorded (and not clean)
#                       -> read-only
#   casefold-ext4.img   mke2fs -O casefold: readable, not writable (its htree hashes are
#                       case-folded, which lwext4 cannot produce) -> read-only features
#   inline-ext4.img     mke2fs -O inline_data: small files and directories live inside
#                       the inode, which lwext4 cannot read -> cannot be mounted at all
#
# Requires e2fsprogs (Homebrew keg: /opt/homebrew/opt/e2fsprogs).
set -euo pipefail

OUT=${1:?usage: make-ext-fixtures.sh OUTDIR}
E2=${E2FSPROGS:-/opt/homebrew/opt/e2fsprogs/sbin}
MKE2FS=$E2/mke2fs
DEBUGFS=$E2/debugfs
mkdir -p "$OUT"

SEED=$(mktemp -d "$OUT/seed.XXXXXX")
trap 'rm -rf "$SEED"' EXIT
mkdir -p "$SEED/docs/sub"
printf 'hello from a fixture\n' > "$SEED/docs/hello.txt"
head -c 200000 /dev/urandom > "$SEED/docs/sub/random.bin"
ln -s docs/hello.txt "$SEED/link"
# mke2fs -d copies these; keep them owned by root on the image.

mk() { # name mkfs-args...
    local img="$OUT/$1"; shift
    rm -f "$img"
    truncate -s 256m "$img"
    "$MKE2FS" -q -F -E root_owner=0:0 -d "$SEED" "$@" "$img"
}

mk clean-ext2.img -t ext2 -L clean-ext2
mk clean-ext3.img -t ext3 -L clean-ext3
mk clean-ext4.img -t ext4 -L clean-ext4
mk clean-ext4-4k.img -t ext4 -b 4096 -L clean-ext4-4k

mk recovery-ext4.img -t ext4 -L recovery
"$DEBUGFS" -w -R "feature needs_recovery" "$OUT/recovery-ext4.img" >/dev/null 2>&1

mk dirty-ext4.img -t ext4 -L dirty
"$DEBUGFS" -w -R "ssv state 0" "$OUT/dirty-ext4.img" >/dev/null 2>&1

mk errors-ext4.img -t ext4 -L errors
"$DEBUGFS" -w -R "ssv state 2" "$OUT/errors-ext4.img" >/dev/null 2>&1

mk casefold-ext4.img -t ext4 -O casefold -L casefold

mk inline-ext4.img -t ext4 -O inline_data -L inline

echo "fixtures in $OUT:"
ls -1 "$OUT"/*.img
