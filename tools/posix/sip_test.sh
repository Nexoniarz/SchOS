#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# .sip round trip (make sip-check): package a tree, verify it, extract it and
# build a SchFS volume from it, and expect both to be the tree again. Then
# damage a copy and expect verify to say so.
#
#   tools/posix/sip_test.sh <sip> <mkschfs> <schfs_fsck>

set -u
SIP=${1:?usage: sip_test.sh <sip> <mkschfs> <schfs_fsck>}
MKSCHFS=${2:?}
FSCK=${3:?}

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
pass() { echo "  [ok] $1"; }
fail() { echo "  FAIL: $1"; fails=$((fails + 1)); }

T="$WORK/tree"
mkdir -p "$T/etc" "$T/bin" "$T/usr/share/doc" "$T/empty"
printf 'root:x:0:\nwheel:x:10:root\n' > "$T/etc/group"
cp "$T/etc/group" "$T/etc/group-"                 # identical: one blob, two files
head -c 300000 /dev/urandom > "$T/bin/tool"
ln "$T/bin/tool" "$T/bin/tool-alias"               # a hard link
chmod 4755 "$T/bin/tool"
ln -s ../bin/tool "$T/usr/share/doc/link"
: > "$T/usr/share/doc/empty-file"
seq 1 100000 > "$T/usr/share/doc/numbers"
mkfifo "$T/fifo" 2>/dev/null || true

echo "sip round trip"
if "$SIP" create "$WORK/t.sip" --level 3 --image Test "$T" --keep-owners --version 1 > "$WORK/out" 2>&1; then
    pass "created ($(sed -n 's/^sip: [^,]*, //p' "$WORK/out"))"
else
    fail "create"; cat "$WORK/out"; exit 1
fi
"$SIP" verify "$WORK/t.sip" > "$WORK/out" 2>&1 && pass "verify" || { fail "verify"; cat "$WORK/out"; }
grep -q "blobs  *3 " <<EOF && pass "identical content stored once" || fail "dedup (expected 3 blobs)"
$("$SIP" info "$WORK/t.sip")
EOF

# The same through sip extract, onto this machine's filesystem...
"$SIP" extract "$WORK/t.sip" "$WORK/x" > /dev/null 2>&1 || fail "extract"
if diff -r --no-dereference "$T" "$WORK/x" 2>&1 | grep -v -i fifo | grep -q .; then
    fail "extracted tree differs"; diff -r --no-dereference "$T" "$WORK/x" | head
else
    pass "extracted tree is the source tree"
fi
[ "$(stat -c %i "$WORK/x/bin/tool")" = "$(stat -c %i "$WORK/x/bin/tool-alias")" ] &&
    pass "hard link kept" || fail "hard link lost"
[ "$(stat -c %a "$WORK/x/bin/tool")" = "4755" ] && pass "setuid kept" || fail "mode lost"

# ...and through mkschfs --sip, onto SchFS.
"$MKSCHFS" "$WORK/v.img" --size 4096 --sip "$WORK/t.sip" > "$WORK/out" 2>&1 || { fail "mkschfs --sip"; cat "$WORK/out"; }
"$FSCK" "$WORK/v.img" --check > "$WORK/out" 2>&1 && pass "the volume checks clean" || { fail "fsck"; cat "$WORK/out"; }
"$FSCK" "$WORK/v.img" --extract "$WORK/y" > /dev/null 2>&1
if diff -r --no-dereference "$T" "$WORK/y" 2>&1 | grep -v -i fifo | grep -q .; then
    fail "the volume differs from the tree"; diff -r --no-dereference "$T" "$WORK/y" | head
else
    pass "the volume holds the source tree"
fi
[ "$("$FSCK" "$WORK/v.img" --stat /bin/tool | sed -n 's/^nlink: *//p')" = 2 ] &&
    pass "hard link kept on SchFS" || fail "hard link lost on SchFS"
[ "$("$FSCK" "$WORK/v.img" --stat /etc/group- | sed -n 's/^nlink: *//p')" = 1 ] &&
    pass "identical files stay separate files" || fail "identical files were merged"

# Damage: a byte of blob data, then a byte of the header. Each is *flipped*
# (every bit inverted), never overwritten with a fixed value: a fixed 'X'
# could equal what was there -- byte 40 is part of the file size -- and then
# nothing was damaged and the test failed for no reason.
flip() {
    b=$(od -An -tu1 -j "$2" -N1 "$1" | tr -d ' ')
    printf "\\$(printf '%03o' $((255 - b)))" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}
cp "$WORK/t.sip" "$WORK/bad.sip"
flip "$WORK/bad.sip" 1000
"$SIP" verify "$WORK/bad.sip" > /dev/null 2>&1 && fail "damaged blob not noticed" || pass "damaged blob noticed"
"$MKSCHFS" "$WORK/v2.img" --size 4096 --sip "$WORK/bad.sip" > /dev/null 2>&1 &&
    fail "mkschfs applied a damaged package" || pass "mkschfs refuses a damaged package"
cp "$WORK/t.sip" "$WORK/bad2.sip"
flip "$WORK/bad2.sip" 40
"$SIP" info "$WORK/bad2.sip" > /dev/null 2>&1 && fail "damaged header not noticed" || pass "damaged header noticed"

if [ $fails -ne 0 ]; then
    echo "$fails sip case(s) FAILED"
    exit 1
fi
echo "sip round trip passed"
