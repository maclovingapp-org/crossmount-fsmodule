#!/bin/bash
# make-ntfs-fixtures.sh OUTDIR [BUILDDIR]
#
# Makes the NTFS fixture images the tests use. Image files only: this never touches a disk.
# BUILDDIR holds mkntfs and ntfs-fixture (built by cmake/ntfsprogs.cmake); default
# ~/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs-ntfs.
#
#   clean.img         64 MB, mkntfs -F -f -Q, label "Clean". Nothing else.
#   dirty.img         clean.img with the volume dirty flag set in $Volume
#                     (ntfs-fixture dirty, i.e. ntfs_volume_write_flags | VOLUME_IS_DIRTY).
#   hibernated.img    clean.img plus a 64 KiB hiberfil.sys at the root whose header starts
#                     with "HIBR" (ntfs-fixture hibernated): Windows hibernated.
#   fast-startup.img  hiberfil.sys with "HIBR" and the Hiberboot bit set (byte 0x464 bit 0,
#                     LengthSelf 0x4d8), plus a version 2.0 $LogFile restart page: what a
#                     Windows 8+ Fast Startup shutdown leaves on the system volume.
#   unclean-log.img   a version 1.1 $LogFile restart page with an active log client and
#                     the "clean" flag clear: the disk was pulled out while Windows used it.
#   cached-log.img    a version 2.0 restart page without hiberfil.sys: a data volume of a
#                     Windows that shut down with Fast Startup (ntfs-3g: "metadata kept in
#                     Windows cache").
#   special.img       clean.img plus /special/compressed.txt (NTFS-compressed) and
#                     /special/encrypted.bin (EFS attribute set).
#   reparse.img       clean.img plus what Windows' mklink makes: /links-win/relsym (relative
#                     symlink), abssym (absolute \??\C:\ symlink), junction (directory
#                     junction), dedup.bin (data-deduplication reparse point), all pointing
#                     at /target-dir/file.txt.
#
# The restart pages and the hiberfil.sys headers are built by Tests/ntfs-fixture.c with
# libntfs-3g's own structures and update-sequence fixups, so libntfs-3g parses them as real.
set -euo pipefail

OUT=${1:?usage: make-ntfs-fixtures.sh OUTDIR [BUILDDIR]}
BUILD=${2:-$HOME/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs-ntfs}
MKNTFS=$BUILD/mkntfs
FIX=$BUILD/ntfs-fixture
for t in "$MKNTFS" "$FIX"; do
  [ -x "$t" ] || { echo "make-ntfs-fixtures: $t is missing; build the mkntfs and ntfs-fixture targets" >&2; exit 1; }
done
mkdir -p "$OUT"

make_clean() { # name label
  rm -f "$OUT/$1"
  mkfile -n 64m "$OUT/$1"
  "$MKNTFS" -F -f -Q -L "$2" "$OUT/$1" >/dev/null 2>&1
}

make_clean clean.img Clean
for state in dirty hibernated unclean-log cached-log special reparse; do
  cp "$OUT/clean.img" "$OUT/$state.img"
  "$FIX" "$OUT/$state.img" "$state"
done
cp "$OUT/clean.img" "$OUT/fast-startup.img"
"$FIX" "$OUT/fast-startup.img" fast-startup
"$FIX" "$OUT/fast-startup.img" cached-log

echo "make-ntfs-fixtures: wrote clean dirty hibernated fast-startup unclean-log cached-log special reparse to $OUT"
