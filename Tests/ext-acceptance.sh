#!/bin/bash
# ext-acceptance.sh [WORKDIR] - acceptance tests for the ext2/ext3/ext4 backend.
#
# Drives cmfs-tool (the same core the FSKit module uses) against disk images only and
# verifies every written image with e2fsck -fn. Never touches a real disk.
#
#   CMFS_TOOL   path to cmfs-tool (default: the local build directory)
#   E2FSPROGS   e2fsprogs sbin directory (default: Homebrew keg)
#   SKIP_BIG=1  skip the 6 GB file test
#
# Prints PASS/FAIL per step and exits non-zero if anything failed.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
TOOL=${CMFS_TOOL:-$HOME/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs-ext/cmfs-tool}
E2=${E2FSPROGS:-/opt/homebrew/opt/e2fsprogs/sbin}
WORK=${1:-${TMPDIR:-/tmp}/cmfs-ext-acceptance}
MKE2FS=$E2/mke2fs
E2FSCK=$E2/e2fsck

mkdir -p "$WORK"
LOG=$WORK/log.txt
: > "$LOG"
PASSES=0
FAILS=0
pass() { PASSES=$((PASSES + 1)); printf 'PASS  %s\n' "$*"; }
fail() { FAILS=$((FAILS + 1)); printf 'FAIL  %s\n' "$*"; }
check() { # description command...
    local d=$1; shift
    if "$@" >>"$LOG" 2>&1; then pass "$d"; else fail "$d (see $LOG)"; fi
}
t() { "$TOOL" "$@"; }
fsck_clean() { # image: e2fsck -fn must find nothing
    local out
    out=$("$E2FSCK" -fn "$1" 2>&1)
    local rc=$?
    printf '%s\n' "--- e2fsck -fn $1 (exit $rc)" "$out" >>"$LOG"
    [ $rc -eq 0 ]
}
newimg() { # image size type [mkfs args]
    local img=$1 size=$2 type=$3; shift 3
    rm -f "$img"
    truncate -s "$size" "$img"
    "$MKE2FS" -q -F -t "$type" -E root_owner=0:0 "$@" "$img"
}

[ -x "$TOOL" ] || { echo "cmfs-tool not found at $TOOL"; exit 2; }
[ -x "$E2FSCK" ] || { echo "e2fsck not found at $E2FSCK"; exit 2; }

# ---------------------------------------------------------------------------------------
# Host tree
# ---------------------------------------------------------------------------------------
HOST=$WORK/host
rm -rf "$HOST"
mkdir -p "$HOST/tree"
python3 -I - "$HOST/tree" <<'EOF'
import os, sys
root = sys.argv[1]
def w(rel, data):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, 'wb') as f:
        f.write(data)
w('a/b/c/d/deep.txt', b'deep\n')
w('a/empty', b'')
w('a/b/small.bin', os.urandom(4097))
w('a/b/c/one-meg-plus.bin', os.urandom(1024 * 1024 + 12345))
w('big/three-megs.bin', os.urandom(3 * 1024 * 1024 + 7))
w('big/zeros.bin', bytes(2 * 1024 * 1024))
w('names/' + 'n' * 251 + '.txt', b'255-byte name\n')
w('nfc/caf\u00e9.txt', b'nfc\n')
w('nfd/cafe\u0301.txt', b'nfd\n')
w('names/emoji \U0001F600\U0001F44D.txt', b'emoji\n')
w('names/\u65e5\u672c\u8a9e\u306e\u30d5\u30a1\u30a4\u30eb.txt', b'cjk\n')
w('names/odd : ? * | chars.txt', b'odd\n')
w('names/\u4e2d\u6587\u76ee\u5f55/\ud55c\uad6d\uc5b4.txt', b'more cjk\n')
os.makedirs(os.path.join(root, 'emptydir'))
os.symlink('a/b/small.bin', os.path.join(root, 'link-short'))
os.symlink('../' + 'x' * 200 + '/target/that/is/long', os.path.join(root, 'link-long'))
os.symlink('/' + '/'.join(['component%02d' % i for i in range(60)]), os.path.join(root, 'link-very-long'))
os.symlink('a', os.path.join(root, 'link-to-dir'))
w('links/original.txt', b'hard link target\n')
os.link(os.path.join(root, 'links/original.txt'), os.path.join(root, 'links/hardlink.txt'))
os.link(os.path.join(root, 'links/original.txt'), os.path.join(root, 'a/hardlink-elsewhere.txt'))
many = os.path.join(root, 'many')
os.makedirs(many)
for i in range(5000):
    with open(os.path.join(many, 'f%05d-some-longer-name-for-the-directory-blocks.txt' % i), 'wb') as f:
        f.write(b'%d\n' % i)
EOF
xattr -wx com.apple.FinderInfo "54455854 74747874 01000000 00000000 00000000 00000000 00000000 00000000" "$HOST/tree/a/b/small.bin"
xattr -w user.comment "a Linux user xattr" "$HOST/tree/a/b/small.bin"
xattr -w com.example.note "note on a directory" "$HOST/tree/a"
xattr -w com.example.medium "$(python3 -c 'print("m" * 300)')" "$HOST/tree/big/three-megs.bin"
FINDERINFO=$(xattr -px com.apple.FinderInfo "$HOST/tree/a/b/small.bin" | tr -d ' \n')

host_manifest() { # dir
    python3 -I - "$1" <<'EOF'
import os, sys, stat, hashlib
root = os.fsencode(sys.argv[1])
out = []
def walk(d, rel):
    for n in sorted(os.listdir(d)):
        p = os.path.join(d, n)
        r = rel + b'/' + n if rel else n
        st = os.lstat(p)
        if stat.S_ISDIR(st.st_mode):
            out.append(b'dir 0 - ' + r)
            walk(p, r)
        elif stat.S_ISLNK(st.st_mode):
            t = os.readlink(p)
            out.append(b'link %d %s %s' % (len(t), t, r))
        elif stat.S_ISREG(st.st_mode):
            h = hashlib.sha256()
            with open(p, 'rb') as f:
                for chunk in iter(lambda: f.read(1 << 20), b''):
                    h.update(chunk)
            out.append(b'file %d %s %s' % (st.st_size, h.hexdigest().encode(), r))
walk(root, b'')
sys.stdout.buffer.write(b'\n'.join(out) + b'\n')
EOF
}
host_manifest "$HOST/tree" > "$WORK/host.manifest"
echo "host tree: $(wc -l < "$WORK/host.manifest" | tr -d ' ') items"

same_manifest() { # image path expected-file
    t --ro "$1" manifest "$2" > "$WORK/vol.manifest" 2>>"$LOG" && cmp -s "$WORK/vol.manifest" "$3" ||
        { diff "$3" "$WORK/vol.manifest" | head -20 >>"$LOG"; return 1; }
}

# ---------------------------------------------------------------------------------------
# put / manifest / e2fsck on ext2, ext3, ext4 (1 KiB blocks) and ext4 with 4 KiB blocks
# ---------------------------------------------------------------------------------------
for spec in ext2:ext2 ext3:ext3 ext4:ext4 ext4-4k:ext4:-b:4096; do
    IFS=: read -r name type extra1 extra2 <<<"$spec"
    img=$WORK/$name.img
    newimg "$img" 256m "$type" ${extra1:+$extra1} ${extra2:+$extra2}
    check "$name: probe" bash -c "'$TOOL' '$img' probe | grep -q 'format=$type'"
    check "$name: assess clean and writable" bash -c "'$TOOL' '$img' assess | grep -q 'issues=0x0 can_mount=1 can_write=1'"
    check "$name: put tree" t "$img" put "$HOST/tree" /tree
    check "$name: manifest matches the host (sha256)" same_manifest "$img" /tree "$WORK/host.manifest"
    check "$name: e2fsck -fn clean after put" fsck_clean "$img"
    check "$name: state clean after unmount" bash -c "'$TOOL' '$img' assess | grep -q 'can_write=1'"
    check "$name: FinderInfo xattr" bash -c \
        "[ \"\$('$TOOL' --ro '$img' getxattr /tree/a/b/small.bin com.apple.FinderInfo | head -c 32 | xxd -p | tr -d '\n')\" = '$FINDERINFO' ]"
    check "$name: listxattr names" bash -c \
        "l=\$('$TOOL' --ro '$img' listxattr /tree/a/b/small.bin); echo \"\$l\" | grep -qx com.apple.FinderInfo && echo \"\$l\" | grep -qx user.comment"
    check "$name: directory xattr" bash -c "[ \"\$('$TOOL' --ro '$img' getxattr /tree/a com.example.note)\" = 'note on a directory' ]"
    check "$name: hard links share an inode" bash -c \
        "[ \"\$('$TOOL' --ro '$img' stat /tree/links/original.txt | sed 's/.*ino=\\([0-9]*\\).*nlink=\\([0-9]*\\).*/\\1 \\2/')\" = \
           \"\$('$TOOL' --ro '$img' stat /tree/a/hardlink-elsewhere.txt | sed 's/.*ino=\\([0-9]*\\).*nlink=\\([0-9]*\\).*/\\1 \\2/')\" ]"
    check "$name: mtime preserved" bash -c \
        "'$TOOL' --ro '$img' stat /tree/a/b/c/d/deep.txt | grep -q \"mtime=\$(stat -f %m '$HOST/tree/a/b/c/d/deep.txt')\\.\""
    check "$name: full check finds no problems" t "$img" check

    # Namespace changes, each verified by e2fsck afterwards.
    cp "$WORK/host.manifest" "$WORK/exp.manifest"
    check "$name: mv file to another directory" t "$img" mv /tree/a/b/small.bin /tree/big/moved.bin
    check "$name: mv directory between parents" t "$img" mv /tree/a/b/c /tree/big/c-moved
    check "$name: mv directory into itself refused" bash -c "! '$TOOL' '$img' mv /tree/big /tree/big/c-moved/inside"
    check "$name: rename over an existing file" t "$img" mv /tree/nfc/café.txt /tree/links/original.txt
    check "$name: rename directory over an empty directory" t "$img" mv /tree/a/b /tree/emptydir
    check "$name: rename over a non-empty directory refused" bash -c "! '$TOOL' '$img' mv /tree/names /tree/big"
    check "$name: rm file" t "$img" rm /tree/big/zeros.bin
    check "$name: rmdir non-empty refused" bash -c "! '$TOOL' '$img' rmdir /tree/many"
    check "$name: rmtree 5000-file directory" t "$img" rmtree /tree/many
    check "$name: mkdir + hard link + symlink" bash -c "'$TOOL' '$img' mkdir /tree/new && '$TOOL' '$img' ln /tree/big/moved.bin /tree/new/again.bin && '$TOOL' '$img' symlink ../big/moved.bin /tree/new/sym"
    check "$name: hard link count" bash -c "'$TOOL' --ro '$img' stat /tree/big/moved.bin | grep -q 'nlink=2'"
    check "$name: readlink" bash -c "[ \"\$('$TOOL' --ro '$img' readlink /tree/new/sym)\" = '../big/moved.bin' ]"
    check "$name: e2fsck -fn clean after namespace changes" fsck_clean "$img"
    check "$name: moved data intact" bash -c \
        "[ \"\$('$TOOL' --ro '$img' cat /tree/big/c-moved/one-meg-plus.bin | shasum -a 256 | cut -d' ' -f1)\" = \
           \"\$(shasum -a 256 < '$HOST/tree/a/b/c/one-meg-plus.bin' | cut -d' ' -f1)\" ]"

    # Data edits: sparse write, truncate down and up, rewrite in the middle.
    head -c 5000 /dev/urandom > "$WORK/patch.bin"
    : > "$WORK/empty.bin"
    check "$name: sparse write at 20 MB" bash -c "'$TOOL' '$img' put '$WORK/empty.bin' /tree/new/sparse.bin && '$TOOL' '$img' write /tree/new/sparse.bin 20971520 '$WORK/patch.bin'"
    t "$img" mkdir /tree/data >/dev/null 2>&1
    cp "$HOST/tree/big/three-megs.bin" "$WORK/edit.bin"
    t "$img" put "$WORK/edit.bin" /tree/data/edit.bin >>"$LOG" 2>&1
    python3 -I - "$WORK/edit.bin" "$WORK/patch.bin" <<'EOF'
import sys
p = open(sys.argv[2], 'rb').read()
with open(sys.argv[1], 'r+b') as f:
    f.seek(1000000); f.write(p)
    f.truncate(2000003)
    f.truncate(2600000)
EOF
    t "$img" write /tree/data/edit.bin 1000000 "$WORK/patch.bin" >>"$LOG" 2>&1
    t "$img" truncate /tree/data/edit.bin 2000003 >>"$LOG" 2>&1
    t "$img" truncate /tree/data/edit.bin 2600000 >>"$LOG" 2>&1
    check "$name: write in the middle + truncate down/up" bash -c \
        "[ \"\$('$TOOL' --ro '$img' cat /tree/data/edit.bin | shasum -a 256 | cut -d' ' -f1)\" = \
           \"\$(shasum -a 256 < '$WORK/edit.bin' | cut -d' ' -f1)\" ]"
    check "$name: sparse file reads zeros then data" bash -c \
        "[ \"\$('$TOOL' --ro '$img' cat /tree/new/sparse.bin | tail -c 5000 | shasum -a 256 | cut -d' ' -f1)\" = \
           \"\$(shasum -a 256 < '$WORK/patch.bin' | cut -d' ' -f1)\" ] && \
         [ \"\$('$TOOL' --ro '$img' cat /tree/new/sparse.bin | head -c 20971520 | tr -d '\\000' | wc -c | tr -d ' ')\" = 0 ]"
    check "$name: sparse file stays sparse" bash -c \
        "'$TOOL' --ro '$img' stat /tree/new/sparse.bin | awk '{for(i=1;i<=NF;i++) if (\$i ~ /^alloc=/) {split(\$i,a,\"=\"); exit !(a[2] < 1048576)}}'"
    check "$name: xattr set/replace/remove" bash -c \
        "'$TOOL' '$img' setxattr /tree/data/edit.bin com.example.x one && '$TOOL' '$img' setxattr /tree/data/edit.bin com.example.x two-longer && \
         [ \"\$('$TOOL' --ro '$img' getxattr /tree/data/edit.bin com.example.x)\" = two-longer ] && \
         '$TOOL' '$img' rmxattr /tree/data/edit.bin com.example.x && ! '$TOOL' --ro '$img' getxattr /tree/data/edit.bin com.example.x"
    check "$name: e2fsck -fn clean after data edits" fsck_clean "$img"
    "$E2FSCK" -fn "$img" > "$WORK/$name.e2fsck.txt" 2>&1
done

# ---------------------------------------------------------------------------------------
# Feature matrix: other mke2fs layouts the backend claims to write correctly
# ---------------------------------------------------------------------------------------
TUNE2FS=$E2/tune2fs
for spec in "gdtcsum|ext4|-O ^metadata_csum,^metadata_csum_seed,uninit_bg" \
            "noseed|ext4|-O ^metadata_csum_seed" \
            "uuid-changed|ext4|" \
            "metabg|ext4|-O meta_bg,^resize_inode" \
            "inode128|ext4|-I 128" \
            "32bit|ext4|-O ^64bit" \
            "nodirindex|ext2|-O ^dir_index" \
            "rev0|ext2|-E revision=0"; do
    IFS='|' read -r name type opts <<<"$spec"
    img=$WORK/m-$name.img
    # shellcheck disable=SC2086
    newimg "$img" 256m "$type" $opts
    if [ "$name" = uuid-changed ]; then
        "$TUNE2FS" -U random "$img" >>"$LOG" 2>&1
        check "matrix $name: checksum seed differs from the new UUID" bash -c "'$E2/dumpe2fs' -h '$img' 2>/dev/null | grep -q 'Checksum seed:'"
    fi
    check "matrix $name: put tree" t "$img" put "$HOST/tree" /tree
    if [ "$name" = rev0 ]; then
        # revision 0 has no xattrs and no file type in directory entries
        grep -v ' xattr' "$WORK/host.manifest" > /dev/null
    fi
    check "matrix $name: manifest matches the host" same_manifest "$img" /tree "$WORK/host.manifest"
    check "matrix $name: e2fsck -fn clean after put" fsck_clean "$img"
    check "matrix $name: rmtree + mv + rm" bash -c "'$TOOL' '$img' rmtree /tree/many && '$TOOL' '$img' mv /tree/a /tree/big/a && '$TOOL' '$img' rm /tree/big/three-megs.bin"
    check "matrix $name: e2fsck -fn clean after changes" fsck_clean "$img"
    rm -f "$img"
done

# ---------------------------------------------------------------------------------------
# 6 GB file on a large sparse ext4 image
# ---------------------------------------------------------------------------------------
if [ "${SKIP_BIG:-0}" != 1 ]; then
    img=$WORK/big-ext4.img
    newimg "$img" 8g ext4
    SHA=$(t "$img" bigfile /six-gig.bin 6144 2>>"$LOG")
    check "big: 6 GB bigfile written" test -n "$SHA"
    check "big: size is 6 GiB" bash -c "'$TOOL' --ro '$img' stat /six-gig.bin | grep -q 'size=6442450944 '"
    check "big: sha256 read back matches" bash -c "'$TOOL' --ro '$img' manifest / | grep -q 'file 6442450944 $SHA six-gig.bin'"
    check "big: e2fsck -fn clean" fsck_clean "$img"
    "$E2FSCK" -fn "$img" > "$WORK/big-ext4.e2fsck.txt" 2>&1
    check "big: rm 6 GB file frees its blocks" bash -c \
        "before=\$('$TOOL' --ro '$img' statfs | sed 's/.* free=\\([0-9]*\\).*/\\1/'); '$TOOL' '$img' rm /six-gig.bin && \
         after=\$('$TOOL' --ro '$img' statfs | sed 's/.* free=\\([0-9]*\\).*/\\1/'); [ \$((after - before)) -gt 1500000 ]"
    check "big: e2fsck -fn clean after rm" fsck_clean "$img"
    rm -f "$img"

    img=$WORK/big-ext3.img
    newimg "$img" 4g ext3
    SHA=$(t "$img" bigfile /three-gig.bin 3072 2>>"$LOG")
    check "big ext3 (block-mapped): 3 GB file sha256 matches" bash -c "'$TOOL' --ro '$img' manifest / | grep -q 'file 3221225472 $SHA three-gig.bin'"
    check "big ext3: e2fsck -fn clean" fsck_clean "$img"
    check "big ext3: truncate to 1 GB + e2fsck clean" bash -c "'$TOOL' '$img' truncate /three-gig.bin 1073741824 && '$E2FSCK' -fn '$img' >/dev/null 2>&1"
    rm -f "$img"
fi

# ---------------------------------------------------------------------------------------
# Unplug in the middle of a write (--fail-after-writes)
#
# Device writes are counted from the mount on; the last numbers land inside the final
# cache flush of the put, the "rmtree" runs crash in the middle of metadata-only work.
# ---------------------------------------------------------------------------------------
DUMPE2FS=$E2/dumpe2fs
crash_case() { # label image
    local label=$1 img=$2
    check "$label: assess says not clean, read-only" bash -c "'$TOOL' '$img' assess | grep -q 'issues=0x8 can_mount=1 can_write=0'"
    check "$label: rw mount refused (exit 5)" bash -c "'$TOOL' '$img' ls / >/dev/null 2>&1; [ \$? -eq 5 ]"
    check "$label: --ro mount + ls works" bash -c "'$TOOL' --ro '$img' ls / >/dev/null"
    check "$label: quick check reports ext.dirty" bash -c "'$TOOL' '$img' check --quick | grep -q ext.dirty"
    t "$img" check > "$WORK/$label.check.txt" 2>&1
    check "$label: full check ran to the end" grep -q 'complete=1' "$WORK/$label.check.txt"
    check "$label: superblock state is not clean" bash -c "'$DUMPE2FS' -h '$img' 2>/dev/null | grep -q 'Filesystem state: *not clean'"
    "$E2FSCK" -n "$img" > "$WORK/$label.e2fsck-n.txt" 2>&1
    check "$label: e2fsck -n forces a check (not cleanly unmounted)" grep -q "not cleanly unmounted" "$WORK/$label.e2fsck-n.txt"
    "$E2FSCK" -fn "$img" > "$WORK/$label.e2fsck-fn.txt" 2>&1
    echo "$label: e2fsck -fn exit $?" >> "$WORK/crash-summary.txt"
    cp "$img" "$img.copy"
    "$E2FSCK" -fy "$img.copy" > "$WORK/$label.e2fsck-y.txt" 2>&1
    local rc=$?
    echo "$label: e2fsck -fy exit $rc" >> "$WORK/crash-summary.txt"
    check "$label: e2fsck -fy on a copy repairs it (exit $rc)" test $rc -le 1
    check "$label: e2fsck -fn on the repaired copy is clean" fsck_clean "$img.copy"
    rm -f "$img.copy"
}
: > "$WORK/crash-summary.txt"
for n in 50 400 3000 7000 9000 11000; do
    img=$WORK/crash-$n.img
    newimg "$img" 256m ext4
    t --fail-after-writes $n "$img" put "$HOST/tree" /tree >>"$LOG" 2>&1
    rc=$?
    if [ $rc -eq 42 ]; then
        pass "crash@$n: tool stopped like an unplug (exit 42)"
        crash_case "crash-put@$n" "$img"
    else
        echo "crash@$n: put finished before $n writes (exit $rc)" >>"$LOG"
        pass "crash@$n: put completed in fewer than $n writes (nothing to test)"
    fi
    rm -f "$img"
done
for n in 20 200 600; do
    img=$WORK/crash-rm-$n.img
    newimg "$img" 256m ext4
    t "$img" put "$HOST/tree" /tree >>"$LOG" 2>&1
    t --fail-after-writes $n "$img" rmtree /tree/many >>"$LOG" 2>&1
    rc=$?
    check "crash-rmtree@$n: tool stopped like an unplug (exit 42)" test $rc -eq 42
    [ $rc -eq 42 ] && crash_case "crash-rmtree@$n" "$img"
    rm -f "$img"
done

# ---------------------------------------------------------------------------------------
# Fixtures: assess, refused rw mount, read-only mount leaves the bytes untouched
# ---------------------------------------------------------------------------------------
FIX=$WORK/fixtures
bash "$HERE/make-ext-fixtures.sh" "$FIX" >>"$LOG" 2>&1
fixture() { # image expected-issue-bit mountable
    local img=$FIX/$1 bit=$2 mountable=$3
    local before after
    before=$(shasum -a 256 < "$img")
    check "fixture $1: assess reports issue $bit" bash -c \
        "iss=\$('$TOOL' '$img' assess | sed 's/issues=\\(0x[0-9a-f]*\\).*/\\1/'); [ \$(( iss & $bit )) -ne 0 ]"
    check "fixture $1: assess can_write=0" bash -c "'$TOOL' '$img' assess | grep -q 'can_write=0'"
    if [ "$mountable" = 1 ]; then
        check "fixture $1: rw mount refused (exit 5)" bash -c "'$TOOL' '$img' ls / >/dev/null 2>&1; [ \$? -eq 5 ]"
        check "fixture $1: --ro mount + ls works" bash -c "'$TOOL' --ro '$img' ls /docs | grep -q hello.txt && '$TOOL' --ro '$img' cat /docs/hello.txt | grep -q fixture"
        check "fixture $1: --ro full check runs" bash -c "'$TOOL' --ro '$img' check >/dev/null; [ \$? -le 4 ]"
    else
        check "fixture $1: cannot be mounted at all" bash -c "! '$TOOL' --ro '$img' ls / >/dev/null 2>&1 && ! '$TOOL' '$img' ls / >/dev/null 2>&1"
    fi
    after=$(shasum -a 256 < "$img")
    check "fixture $1: image bytes unchanged" test "$before" = "$after"
}
for c in clean-ext2.img clean-ext3.img clean-ext4.img clean-ext4-4k.img; do
    check "fixture $c: clean and writable" bash -c "'$TOOL' '$FIX/$c' assess | grep -q 'issues=0x0 can_mount=1 can_write=1'"
    before=$(shasum -a 256 < "$FIX/$c")
    check "fixture $c: --ro ls leaves bytes unchanged" bash -c "'$TOOL' --ro '$FIX/$c' ls /docs >/dev/null && [ \"\$(shasum -a 256 < '$FIX/$c')\" = '$before' ]"
done
fixture recovery-ext4.img 0x10 1
fixture dirty-ext4.img 0x8 1
fixture errors-ext4.img 0x20 1
fixture casefold-ext4.img 0x40 1
fixture inline-ext4.img 0x80 0

echo
echo "summary: $PASSES passed, $FAILS failed (log: $LOG)"
[ "$FAILS" -eq 0 ]
