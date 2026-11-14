#!/bin/bash
# ntfs-acceptance.sh [WORKDIR] [BUILDDIR]
#
# End-to-end test of the NTFS backend through cmfs-tool, on image files only (never a disk).
#   WORKDIR   scratch space for images and host trees (default: $TMPDIR/cmfs-ntfs-work);
#             needs about 1 GB of real space, the 8 GB big-file image is sparse
#   BUILDDIR  holds cmfs-tool, mkntfs, ntfsfix, ntfs-fixture
#             (default: ~/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs-ntfs)
# Set SKIP_BIG=1 to skip the 6 GB file.
#
# Prints PASS/FAIL per step and exits non-zero if any step failed.
set -uo pipefail

WORK=${1:-${TMPDIR:-/tmp}/cmfs-ntfs-work}
BUILD=${2:-$HOME/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs-ntfs}
HERE=$(cd "$(dirname "$0")" && pwd)
T=$BUILD/cmfs-tool
MKNTFS=$BUILD/mkntfs
NTFSFIX=$BUILD/ntfsfix
for t in "$T" "$MKNTFS" "$NTFSFIX" "$BUILD/ntfs-fixture"; do
  [ -x "$t" ] || { echo "ntfs-acceptance: missing $t" >&2; exit 2; }
done
mkdir -p "$WORK"
cd "$WORK" || exit 2
LOG=$WORK/acceptance.log
: > "$LOG"

PASSES=0
FAILS=0
pass() { PASSES=$((PASSES + 1)); printf 'PASS  %s\n' "$1"; }
fail() { FAILS=$((FAILS + 1)); printf 'FAIL  %s\n' "$1"; [ -n "${2:-}" ] && printf '      %s\n' "$2"; }
# step NAME CMD...: PASS when CMD exits 0 (output goes to the log)
step() { local n=$1; shift; if "$@" >>"$LOG" 2>&1; then pass "$n"; else fail "$n" "see $LOG"; fi; }
# expect_rc NAME RC CMD...: PASS when CMD exits with RC
expect_rc() {
  local n=$1 want=$2; shift 2
  "$@" >>"$LOG" 2>&1
  local got=$?
  if [ "$got" = "$want" ]; then pass "$n"; else fail "$n" "exit $got, wanted $want"; fi
}

newimg() { # file size
  rm -f "$1"
  mkfile -n "$2" "$1"
  "$MKNTFS" -F -f -Q -L Accept "$1" >/dev/null 2>&1
}

# Host manifest in exactly cmfs-tool's format: per directory, names sorted bytewise,
# "dir 0 - rel", "link LEN TARGET rel", "file SIZE SHA256 rel".
host_manifest() {
  python3 -I - "$1" <<'EOF'
import hashlib, os, sys
root = os.fsencode(sys.argv[1])
out = sys.stdout.buffer
def walk(d, rel):
    for n in sorted(os.listdir(d)):
        p = os.path.join(d, n)
        r = rel + b"/" + n if rel else n
        if os.path.islink(p):
            t = os.readlink(p)
            out.write(b"link %d %s %s\n" % (len(t), t, r))
        elif os.path.isdir(p):
            out.write(b"dir 0 - %s\n" % r)
            walk(p, r)
        else:
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            out.write(b"file %d %s %s\n" % (os.path.getsize(p), h.hexdigest().encode(), r))
walk(root, b"")
EOF
}

compare_manifest() { # name image volpath hostdir
  "$T" --ro "$2" manifest "$3" > "$WORK/vol.manifest" 2>>"$LOG"
  local rc=$?
  host_manifest "$4" > "$WORK/host.manifest"
  if [ $rc -eq 0 ] && cmp -s "$WORK/vol.manifest" "$WORK/host.manifest"; then
    pass "$1 ($(wc -l < "$WORK/host.manifest" | tr -d ' ') items, every sha256 equal)"
  else
    fail "$1" "manifests differ: diff $WORK/host.manifest $WORK/vol.manifest"
    diff "$WORK/host.manifest" "$WORK/vol.manifest" | head -20 >>"$LOG"
  fi
}

ntfsfix_ok() { # name image
  local out
  out=$("$NTFSFIX" -n "$2" 2>&1)
  local rc=$?
  echo "$out" >>"$LOG"
  if [ $rc -eq 0 ] && echo "$out" | grep -q "processed successfully"; then pass "$1"; else fail "$1" "$(echo "$out" | tail -1)"; fi
}

check_clean() { # name image
  local out
  out=$("$T" "$2" check 2>&1)
  local rc=$?
  echo "$out" >>"$LOG"
  local sum
  sum=$(echo "$out" | grep '^summary')
  if [ $rc -eq 0 ] && echo "$sum" | grep -q 'problems=0 warnings=0 complete=1'; then pass "$1: $sum"; else fail "$1" "$sum"; fi
}

assess_is() { # name image want_issue_bits(hex)
  # cmfs-tool runs assess on a read-only device, so the device-read-only bit (0x200) and
  # can_write=0 are always reported; compare the volume's own issue bits. Bits 0 also
  # require that a read-write mount works.
  local out
  out=$("$T" "$2" assess 2>&1)
  echo "$out" >>"$LOG"
  local issues
  issues=$(echo "$out" | sed -n 's/.*issues=\(0x[0-9a-f]*\).*/\1/p')
  if [ -n "$issues" ] && [ $(( issues & ~0x200 )) -eq $(( $3 )) ]; then
    if [ $(( $3 )) -eq 0 ] && ! "$T" "$2" statfs >>"$LOG" 2>&1; then
      fail "$1" "issues 0 but the read-write mount failed"
    else
      pass "$1 (issues=$(printf '0x%x' $(( issues & ~0x200 ))) $(echo "$out" | sed -n 's/.*\(detail=.*\)/\1/p' | sed 's/ *The device is write-protected\.//'))"
    fi
  else
    fail "$1" "$out"
  fi
}

echo "== NTFS acceptance ($(date '+%Y-%m-%d %H:%M'))"
echo "   work: $WORK"

# ---------------------------------------------------------------------------------------
# 1. Host tree
# ---------------------------------------------------------------------------------------
HT=$WORK/host/tree
rm -rf "$WORK/host"
mkdir -p "$HT"
python3 -I - "$HT" <<'EOF' >>"$LOG" 2>&1
import os, random, sys
r = random.Random(20261113)
T = sys.argv[1]
def w(rel, data):
    p = os.path.join(T, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data)
def rnd(n):
    return bytes(r.getrandbits(8) for _ in range(n)) if n < 70000 else os.urandom(n)
w("docs/readme.txt", b"Crossmount NTFS acceptance\n" * 40)
w("docs/empty.txt", b"")
os.makedirs(os.path.join(T, "emptydir"))
for i, n in enumerate([1, 511, 4095, 4096, 4097, 65537]):
    w("bin/rand-%d.bin" % i, rnd(n))
w("big/one-mb.bin", os.urandom(1048576 + 123))
w("big/three-and-a-half.bin", os.urandom(3 * 1048576 + 524288))
w("deep/l1/l2/l3/l4/l5/l6/leaf.txt", b"leaf\n")
names = [
    "a" * 255,                                  # 255 UTF-16 units
    "日" * 85,                              # 85 units, 255 UTF-8 bytes
    "café-nfc.txt",                        # NFC
    "café-nfd.txt",                       # NFD
    "\U0001F600\U0001F4C1 emoji.txt",
    "日本語のファイル.txt",
    "한국어",
    "colon:name", "q?mark", "star*", "pipe|", 'quote"', "lt<gt>", "back\\slash", "ctrl\x01char",
    "trailing.", "trailing ", "MiXeD Case.TXT",
]
for n in names:
    w(os.path.join("names", n), (n + "\n").encode())
os.makedirs(os.path.join(T, "links"))
os.symlink("../docs/readme.txt", os.path.join(T, "links/rel"))
os.symlink("/etc/hosts", os.path.join(T, "links/abs"))
os.symlink("nowhere/at/all", os.path.join(T, "links/dangling"))
os.symlink("../deep", os.path.join(T, "links/dirlink"))
w("hard/h1", b"hard linked content\n" * 100)
os.link(os.path.join(T, "hard/h1"), os.path.join(T, "hard/h2"))
os.link(os.path.join(T, "hard/h1"), os.path.join(T, "hard/h3"))
w("xattrs/fi.txt", b"has xattrs\n")
os.makedirs(os.path.join(T, "xattrs/xdir"))
for i in range(5000):
    w("many/file-%05d.txt" % i, b"small file %d\n" % i)
for n in ["caseTest.txt", "x.txt", "y.txt", "rmfile.txt"]:
    w(n, (n * 3).encode())
os.makedirs(os.path.join(T, "e1"))
os.makedirs(os.path.join(T, "e2"))
EOF
FI=$HT/xattrs/fi.txt
xattr -wx com.apple.FinderInfo 54455854747478740000000000000000000000000000000000000000000000ff "$FI"
xattr -w user.foo bar "$FI"
xattr -w com.apple.quarantine "0083;6553e2a1;Safari;" "$FI"
RF_HEX=$(python3 -I -c 'import os,sys; sys.stdout.write(bytes((i*7)&255 for i in range(60000)).hex())')
xattr -wx com.apple.ResourceFork "$RF_HEX" "$FI"
xattr -w user.dirattr "on a directory" "$HT/xattrs/xdir"
step "host tree built ($(find "$HT" | wc -l | tr -d ' ') items)" test -f "$HT/many/file-04999.txt"

# ---------------------------------------------------------------------------------------
# 2. put, unmount, manifest, ntfsfix, check
# ---------------------------------------------------------------------------------------
IMG=$WORK/accept.img
newimg "$IMG" 512m
step "put tree into a clean image" "$T" "$IMG" put "$HT" /tree
assess_is "volume clean after unmount" "$IMG" 0x0
compare_manifest "manifest after put" "$IMG" /tree "$HT"

# xattrs
xa_ok=1
"$T" --ro "$IMG" listxattr /tree/xattrs/fi.txt > "$WORK/xa.list" 2>>"$LOG" || xa_ok=0
for n in com.apple.FinderInfo user.foo com.apple.quarantine com.apple.ResourceFork; do
  grep -qx "$n" "$WORK/xa.list" || xa_ok=0
done
for n in com.apple.FinderInfo com.apple.ResourceFork user.foo com.apple.quarantine; do
  want=$(xattr -px "$n" "$FI" | tr -d ' \n' | tr 'A-F' 'a-f')
  got=$("$T" --ro "$IMG" getxattr /tree/xattrs/fi.txt "$n" 2>>"$LOG" | python3 -I -c 'import sys; d=sys.stdin.buffer.read(); sys.stdout.write(d[:-1].hex())')
  [ "$want" = "$got" ] || { xa_ok=0; echo "xattr $n differs" >>"$LOG"; }
done
"$T" --ro "$IMG" getxattr /tree/xattrs/xdir user.dirattr 2>>"$LOG" | grep -qx "on a directory" || xa_ok=0
[ $xa_ok = 1 ] && pass "xattrs (FinderInfo, 60000-byte ResourceFork, quarantine, user.*, on a directory)" \
               || fail "xattrs" "see $LOG"
step "remove an xattr" "$T" "$IMG" rmxattr /tree/xattrs/fi.txt user.foo
if "$T" --ro "$IMG" listxattr /tree/xattrs/fi.txt 2>>"$LOG" | grep -qx user.foo; then fail "xattr gone after remove"; else pass "xattr gone after remove"; fi
expect_rc "getxattr of a missing xattr fails" 1 "$T" --ro "$IMG" getxattr /tree/xattrs/fi.txt user.missing

# names and lookups
expect_rc "case-insensitive lookup (/TREE/NAMES/mixed case.txt)" 0 "$T" --ro "$IMG" stat "/TREE/NAMES/mixed case.txt"
st=$("$T" --ro "$IMG" stat /tree/hard/h1 2>>"$LOG")
echo "$st" | grep -q 'nlink=3' && pass "hard links share one inode (nlink=3)" || fail "hard links" "$st"
expect_rc "reserved name CON refused" 1 "$T" "$IMG" mkdir /tree/CON
expect_rc "reserved name lpt1.txt refused" 1 "$T" "$IMG" mkdir /tree/lpt1.txt
expect_rc "reserved name Aux.dat refused" 1 "$T" "$IMG" mkdir /tree/Aux.dat
LONG256=$(printf 'b%.0s' $(seq 1 256))
expect_rc "256-unit name refused" 1 "$T" "$IMG" mkdir "/tree/$LONG256"
expect_rc "creating a name that differs only in case fails (EEXIST)" 1 "$T" "$IMG" mkdir /tree/DOCS
rl=$("$T" --ro "$IMG" readlink /tree/links/rel 2>>"$LOG")
[ "$rl" = "../docs/readme.txt" ] && pass "readlink" || fail "readlink" "$rl"
# The volume must still be clean after the refused operations above.
assess_is "refused operations leave the volume clean" "$IMG" 0x0

# holes and truncate
printf 'HEAD' > "$WORK/head.bin"
printf 'TAIL' > "$WORK/tail.bin"
step "create sparse.bin" "$T" "$IMG" put "$WORK/head.bin" /tree/sparse.bin
step "write 4 bytes at 10 MiB (past EOF)" "$T" "$IMG" write /tree/sparse.bin 10485760 "$WORK/tail.bin"
want=$(python3 -I -c 'import hashlib; print(hashlib.sha256(b"HEAD"+bytes(10485760-4)+b"TAIL").hexdigest())')
got=$("$T" --ro "$IMG" cat /tree/sparse.bin | shasum -a 256 | cut -d' ' -f1)
[ "$want" = "$got" ] && pass "gap past EOF reads as zeros" || fail "gap past EOF reads as zeros" "$got"
step "truncate down to 2" "$T" "$IMG" truncate /tree/sparse.bin 2
step "truncate up to 9000" "$T" "$IMG" truncate /tree/sparse.bin 9000
want=$(python3 -I -c 'import hashlib; print(hashlib.sha256(b"HE"+bytes(8998)).hexdigest())')
got=$("$T" --ro "$IMG" cat /tree/sparse.bin | shasum -a 256 | cut -d' ' -f1)
[ "$want" = "$got" ] && pass "truncate down then up" || fail "truncate down then up" "$got"
step "remove sparse.bin" "$T" "$IMG" rm /tree/sparse.bin

ntfsfix_ok "ntfsfix -n after put" "$IMG"
# The same on a device with 4096-byte sectors (the core does read-modify-write for NTFS's
# 512-byte and 1 KiB MFT-record writes).
IMG4K=$WORK/accept-4k.img
newimg "$IMG4K" 64m
step "put docs, bin and names with 4096-byte device sectors" bash -c "'$T' --sector 4096 '$IMG4K' mkdir /t && for d in docs bin names; do '$T' --sector 4096 '$IMG4K' put '$HT/'\$d /t/\$d || exit 1; done"
"$T" --ro --sector 4096 "$IMG4K" manifest /t > "$WORK/vol4k.manifest" 2>>"$LOG"
mkdir -p "$WORK/host4k/t" && rm -rf "$WORK/host4k/t"/* && for d in docs bin names; do cp -R "$HT/$d" "$WORK/host4k/t/"; done
host_manifest "$WORK/host4k/t" > "$WORK/host4k.manifest"
cmp -s "$WORK/vol4k.manifest" "$WORK/host4k.manifest" && pass "manifest with 4096-byte sectors" || fail "manifest with 4096-byte sectors" "diff $WORK/host4k.manifest $WORK/vol4k.manifest"
ntfsfix_ok "ntfsfix -n on the 4096-byte-sector image" "$IMG4K"
check_clean "full check after put" "$IMG"

# ---------------------------------------------------------------------------------------
# 3. Simulated unplug during put (before the host tree changes)
# ---------------------------------------------------------------------------------------
UP=$WORK/unplug.img
newimg "$UP" 512m
"$T" --fail-after-writes 4000 "$UP" put "$HT" /tree >>"$LOG" 2>&1
rc=$?
[ $rc = 42 ] && pass "put stopped by a simulated unplug after 4000 device writes" || fail "simulated unplug" "exit $rc"
assess_is "after unplug: dirty, not writable" "$UP" 0x8
expect_rc "after unplug: read-write mount refused" 5 "$T" "$UP" ls /
expect_rc "after unplug: read-only ls works" 0 "$T" --ro "$UP" ls /tree
UNPLUG_CHECK=$("$T" "$UP" check 2>&1)
echo "$UNPLUG_CHECK" >>"$LOG"
UNPLUG_FIX=$("$NTFSFIX" -n "$UP" 2>&1)
echo "$UNPLUG_FIX" >>"$LOG"
echo "      check:   $(echo "$UNPLUG_CHECK" | grep -E '^(problem|warning)' | awk '{print $2}' | sort | uniq -c | tr -s ' ' | tr '\n' ';') $(echo "$UNPLUG_CHECK" | grep '^summary')"
echo "      ntfsfix: $(echo "$UNPLUG_FIX" | tail -1)"
echo "$UNPLUG_CHECK" | grep -q 'complete=1' && pass "after unplug: full check runs to the end" || fail "after unplug: check"

# ---------------------------------------------------------------------------------------
# 4. rename / delete / rmtree, same on the host, compare again
# ---------------------------------------------------------------------------------------
hostop() { python3 -I - "$HT" "$@" <<'EOF'
import os, shutil, sys
T, op, a = sys.argv[1], sys.argv[2], sys.argv[3]
p = lambda x: os.path.join(T, x)
if op == "mv": os.rename(p(a), p(sys.argv[4]))
elif op == "rm": os.unlink(p(a))
elif op == "rmtree": shutil.rmtree(p(a))
EOF
}
both() { # name op args... (volume paths are /tree/<args>)
  local n=$1 op=$2; shift 2
  local vargs=()
  for x in "$@"; do vargs+=("/tree/$x"); done
  if "$T" "$IMG" "$op" "${vargs[@]}" >>"$LOG" 2>&1 && hostop "$op" "$@"; then pass "$n"; else fail "$n" "see $LOG"; fi
}
both "move a file to another directory" mv docs/readme.txt bin/readme-moved.txt
both "move a directory to another parent" mv deep/l1 l1-moved
both "rename over an existing file" mv x.txt y.txt
both "case-only rename" mv caseTest.txt CASETEST.txt
both "rename an empty directory over an empty directory" mv e1 e2
both "rename a name with SFM characters" mv "names/colon:name" "names/now?quoted\"|"
both "delete a file" rm rmfile.txt
both "delete one hard link" rm hard/h2
both "rmtree a 5000-file directory" rmtree many
expect_rc "rmdir of a non-empty directory fails" 1 "$T" "$IMG" rmdir /tree/bin
expect_rc "move a directory into itself fails" 1 "$T" "$IMG" mv /tree/big /tree/big/inside
expect_rc "rename a directory over a non-empty one fails" 1 "$T" "$IMG" mv /tree/e2 /tree/names
compare_manifest "manifest after renames and deletes" "$IMG" /tree "$HT"
ls_case=$("$T" --ro "$IMG" ls /tree 2>>"$LOG" | awk '{print $4}' | grep -i '^casetest.txt$')
[ "$ls_case" = "CASETEST.txt" ] && pass "case-only rename stored the new case" || fail "case-only rename stored the new case" "$ls_case"
st=$("$T" --ro "$IMG" stat /tree/hard/h1 2>>"$LOG")
echo "$st" | grep -q 'nlink=2' && pass "nlink=2 after deleting one link" || fail "nlink after delete" "$st"
ntfsfix_ok "ntfsfix -n after renames" "$IMG"
check_clean "full check after renames" "$IMG"

# ---------------------------------------------------------------------------------------
# 5. Compressed and encrypted files, Windows links (fixtures)
# ---------------------------------------------------------------------------------------
FX=$WORK/fixtures
bash "$HERE/make-ntfs-fixtures.sh" "$FX" "$BUILD" >>"$LOG" 2>&1 || fail "make fixtures" "see $LOG"
want=$(python3 -I -c '
import hashlib
n=300000; b=bytearray(n)
for i in range(0,n,23):
    l=b"compressed line %06d\n"%(i//23); k=min(23,n-i); b[i:i+k]=l[:k]
print(hashlib.sha256(b).hexdigest())')
got=$("$T" --ro "$FX/special.img" cat /special/compressed.txt 2>>"$LOG" | shasum -a 256 | cut -d' ' -f1)
[ "$want" = "$got" ] && pass "compressed file reads correctly" || fail "compressed file reads correctly" "$got"
cp "$FX/special.img" "$WORK/special-rw.img"
printf 'x' > "$WORK/x1.bin"
out=$("$T" "$WORK/special-rw.img" write /special/compressed.txt 0 "$WORK/x1.bin" 2>&1)
echo "$out" | grep -q "not supported" && pass "write to a compressed file refused (EOPNOTSUPP)" || fail "write to compressed" "$out"
out=$("$T" --ro "$FX/special.img" cat /special/encrypted.bin 2>&1 >/dev/null)
echo "$out" | grep -q "Permission denied" && pass "reading an EFS file refused (EACCES)" || fail "read EFS" "$out"
assess_is "refused write left the volume clean" "$WORK/special-rw.img" 0x0
# Windows symlinks and junctions (made like mklink does)
for l in "relsym ../target-dir/file.txt" "abssym ../target-dir/file.txt" "junction ../target-dir"; do
  set -- $l
  got=$("$T" --ro "$FX/reparse.img" readlink "/links-win/$1" 2>>"$LOG")
  [ "$got" = "$2" ] && pass "Windows $1 reads as a symlink to $2" || fail "Windows $1" "$got"
done
"$T" --ro "$FX/reparse.img" ls /links-win 2>>"$LOG" | grep -q '^link .* junction$' && pass "junction listed as a symlink" || fail "junction type"
out=$("$T" --ro "$FX/reparse.img" cat /links-win/dedup.bin 2>&1 >/dev/null)
echo "$out" | grep -q "not supported" && pass "deduplicated file refused instead of reading zeros" || fail "dedup read" "$out"
cp "$FX/reparse.img" "$WORK/reparse-rw.img"
step "delete a junction and a Windows symlink" bash -c "'$T' '$WORK/reparse-rw.img' rm /links-win/junction && '$T' '$WORK/reparse-rw.img' rm /links-win/relsym"
ntfsfix_ok "ntfsfix -n after deleting reparse points" "$WORK/reparse-rw.img"
check_clean "full check after deleting reparse points" "$WORK/reparse-rw.img"

# ---------------------------------------------------------------------------------------
# 6. Fixtures: not writable, rw mount refused, read-only works
# ---------------------------------------------------------------------------------------
assess_is "fixture clean: writable" "$FX/clean.img" 0x0
for f in "dirty 0x8" "hibernated 0x1" "fast-startup 0x2" "unclean-log 0x4" "cached-log 0x4"; do
  set -- $f
  assess_is "fixture $1: assess" "$FX/$1.img" "$2"
  expect_rc "fixture $1: read-write mount refused (exit 5)" 5 "$T" "$FX/$1.img" ls /
  expect_rc "fixture $1: read-only mount and ls work" 0 "$T" --ro "$FX/$1.img" ls /
  q=$("$T" "$FX/$1.img" check --quick 2>&1 | grep -E '^(warning|problem)' | awk '{print $2}' | tr '\n' ' ')
  echo "$q" | grep -q "ntfs.$1\|ntfs.unclean-log" && pass "fixture $1: quick check reports $q" || fail "fixture $1: quick check" "$q"
done
sha_before=$(shasum -a 256 "$FX/hibernated.img" | cut -d' ' -f1)
"$T" "$FX/hibernated.img" assess >/dev/null 2>&1; "$T" --ro "$FX/hibernated.img" ls / >/dev/null 2>&1
"$T" "$FX/hibernated.img" ls / >/dev/null 2>&1; "$T" "$FX/hibernated.img" check >/dev/null 2>&1
sha_after=$(shasum -a 256 "$FX/hibernated.img" | cut -d' ' -f1)
[ "$sha_before" = "$sha_after" ] && pass "assess, check, refused and read-only mounts never change the image" || fail "image changed"

# ---------------------------------------------------------------------------------------
# 7. 6 GB file
# ---------------------------------------------------------------------------------------
if [ "${SKIP_BIG:-0}" != 1 ]; then
  BIG=$WORK/big.img
  newimg "$BIG" 8g
  want=$("$T" "$BIG" bigfile /big.bin 6144 2>>"$LOG")
  [ -n "$want" ] && pass "bigfile 6144 MB written" || fail "bigfile"
  man=$("$T" --ro "$BIG" manifest / 2>>"$LOG")
  echo "$man" | grep -q "^file 6442450944 $want big.bin$" && pass "manifest sha256 of the 6 GB file matches" || fail "6 GB manifest" "$man"
  got=$("$T" --ro "$BIG" cat /big.bin | shasum -a 256 | cut -d' ' -f1)
  [ "$want" = "$got" ] && pass "cat | shasum of the 6 GB file matches" || fail "6 GB cat" "$got"
  ntfsfix_ok "ntfsfix -n on the 6 GB image" "$BIG"
  check_clean "full check on the 6 GB image" "$BIG"
  rm -f "$BIG"
fi

echo "== $PASSES passed, $FAILS failed"
[ $FAILS -eq 0 ]
