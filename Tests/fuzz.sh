#!/bin/bash
# fuzz.sh WORKDIR [ROUNDS] [FIRST_SEED]
#
# Builds the core with AddressSanitizer, makes the fixture images and runs cmfs-fuzz on them, read-only and
# read-write. Image files only; they are damaged in memory, never on disk. ROUNDS (default 500) is per image and mode.
# Needs cmake and e2fsprogs. Reports are in WORKDIR/*.log; a failing seed can be repeated with
#   WORKDIR/build/cmfs-fuzz IMAGE SEED 1 [--rw]
set -euo pipefail
WORK=${1:?usage: fuzz.sh WORKDIR [ROUNDS] [FIRST_SEED]}
ROUNDS=${2:-500}
SEED=${3:-1}
HERE="$(cd "$(dirname "$0")" && pwd)"
B="$WORK/build"
mkdir -p "$WORK/ntfs" "$WORK/ext"
SAN="-fsanitize=address,undefined -fno-sanitize=alignment,shift,signed-integer-overflow -fno-omit-frame-pointer"
cmake -S "$HERE/.." -B "$B" -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_FLAGS="$SAN" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" >/dev/null
cmake --build "$B" -j "${JOBS:-4}" --target cmfs-fuzz cmfs-tool mkntfs ntfs-fixture >/dev/null
export ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
bash "$HERE/make-ntfs-fixtures.sh" "$WORK/ntfs" "$B" >/dev/null
bash "$HERE/make-ext-fixtures.sh" "$WORK/ext" >/dev/null 2>&1
"$B/cmfs-tool" "$WORK/ntfs/special.img" mkdir /many >/dev/null
"$B/cmfs-tool" "$WORK/ntfs/special.img" manyfiles /many 700 >/dev/null
FAIL=0
for image in "$WORK"/ntfs/{special,reparse}.img "$WORK"/ext/{clean-ext2,clean-ext4,clean-ext4-4k,casefold-ext4,inline-ext4}.img; do
  for mode in "" --rw; do
    name="$(basename "$image" .img)$mode"
    if "$B/cmfs-fuzz" "$image" "$SEED" "$ROUNDS" $mode > "$WORK/$name.log" 2>&1; then r=PASS; else r=FAIL; FAIL=1; fi
    echo "$r $name: $(tail -1 "$WORK/$name.log")"
  done
done
exit $FAIL
