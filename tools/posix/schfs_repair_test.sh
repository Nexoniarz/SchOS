#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# SchFS repair test: break an image in one precise way, and expect
#
#   1. --check to notice,
#   2. --repair to say it fixed something (exit 1),
#   3. --check to pass afterwards, and
#   4. every file the damage did not touch to read back byte for byte.
#
#   tools/posix/schfs_repair_test.sh <mkschfs> <schfs_fsck> <schfs_damage>
#
# Each case is a damage schfs_damage can do: the kind a bug leaves (a record
# that says something untrue) and the kind a disk does (a garbled block).

set -u
MKSCHFS=${1:?usage: schfs_repair_test.sh <mkschfs> <schfs_fsck> <schfs_damage>}
FSCK=${2:?}
DAMAGE=${3:?}

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
pass() { echo "  [ok] $1"; }
fail() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# A tree with enough in it to fill several leaves.
T="$WORK/tree"
mkdir -p "$T/dir/sub/deep" "$T/many"
printf 'alpha\n' > "$T/a.txt"
head -c 20000 /dev/urandom > "$T/dir/b.bin"
printf 'charlie\n' > "$T/dir/sub/c"
printf 'delta\n' > "$T/dir/sub/deep/d"
head -c 1200000 /dev/urandom > "$T/e"
head -c 100000 /dev/urandom > "$T/f"
ln "$T/a.txt" "$T/link"
ln -s a.txt "$T/sym"
i=0
while [ $i -lt 400 ]; do printf 'file %d\n' $i > "$T/many/n$i"; i=$((i + 1)); done

BASE="$WORK/base.img"
"$MKSCHFS" "$BASE" --sysroot "$T" --size 4096 --label repair >/dev/null || { echo "mkschfs failed"; exit 1; }
"$FSCK" "$BASE" --check >/dev/null 2>&1 || { echo "the base image does not check clean"; exit 1; }

# same IMG PATH... -- these paths read back as they are in the source tree
same() {
    img=$1; shift
    for p in "$@"; do
        "$FSCK" "$img" --cat "$p" > "$WORK/out" 2>/dev/null && cmp -s "$WORK/out" "$T$p" || return 1
    done
    return 0
}

# case NAME 'DAMAGE ARGS' 'PATHS THAT MUST SURVIVE' [EXTRA CHECK]
case_() {
    name=$1 dmg=$2 keep=$3 extra=${4:-}
    img="$WORK/$name.img"
    cp "$BASE" "$img"
    # shellcheck disable=SC2086
    if ! "$DAMAGE" "$img" $dmg >/dev/null 2>"$WORK/err"; then
        fail "$name: could not inflict the damage ($(cat "$WORK/err"))"
        return
    fi
    if "$FSCK" "$img" --check >/dev/null 2>&1; then
        fail "$name: --check did not notice"
        return
    fi
    "$FSCK" "$img" --repair > "$WORK/rep" 2>&1
    r=$?
    if [ $r -ne 1 ]; then
        fail "$name: --repair exited $r, not 1"
        sed 's/^/        /' "$WORK/rep"
        return
    fi
    if ! "$FSCK" "$img" --check > "$WORK/chk" 2>&1; then
        fail "$name: --check still fails after the repair"
        sed 's/^/        /' "$WORK/rep" "$WORK/chk"
        return
    fi
    # shellcheck disable=SC2086
    if ! same "$img" $keep; then
        fail "$name: a file the damage did not touch changed"
        return
    fi
    if [ -n "$extra" ] && ! eval "$extra"; then
        fail "$name: $extra"
        sed 's/^/        /' "$WORK/rep"
        return
    fi
    "$FSCK" "$img" --repair -q >/dev/null 2>&1
    if [ $? -ne 0 ]; then
        fail "$name: a second --repair still found something"
        return
    fi
    pass "$name"
}

echo "SchFS repair test"
KEEP="/a.txt /dir/b.bin /dir/sub/deep/d /e /f /many/n7 /many/n399"

case_ wrong-nlink     "nlink /a.txt 7"          "$KEEP" \
      '"$FSCK" "$img" --stat /a.txt | grep -q "nlink: 2"'
case_ lost-inode      "drop-inode /dir/sub/c"   "$KEEP" \
      '! "$FSCK" "$img" --stat /dir/sub/c >/dev/null 2>&1'
case_ lost-index      "drop-index /dir/sub/c"   "$KEEP /dir/sub/c" \
      '"$FSCK" "$img" --ls /dir/sub | grep -q " c$"'
case_ unnamed         "unname /dir/sub/c"       "$KEEP" \
      '"$FSCK" "$img" --ls /lost+found | grep -q "#" && "$FSCK" "$img" --cat "/lost+found/$("$FSCK" "$img" --ls /lost+found | awk "/#/{print \$NF; exit}")" | cmp -s - "$T/dir/sub/c"'
case_ unnamed-dir     "unname /dir/sub"         "/a.txt /e /f /many/n7" \
      '"$FSCK" "$img" --tree | grep -q "lost+found/#[0-9]*/deep/d"'
case_ no-csum         "drop-csum /e"            "$KEEP"
case_ crosslink       "crosslink /e /f"         "/a.txt /dir/b.bin /e /many/n7"
case_ dir-loop        "loop /dir /dir/sub/deep" "$KEEP"
case_ next-oid        "next-oid"                "$KEEP"

# Disk damage: a garbled leaf in the live tree. There is no older whole tree
# worth rolling back to, so the newest is salvaged; what lay in that leaf is
# lost, and everything else must survive.
img="$WORK/leaf.img"
cp "$BASE" "$img"
leaf=$("$DAMAGE" "$img" leaf /many/n200)
"$DAMAGE" "$img" flip "$leaf"
if "$FSCK" "$img" --check >/dev/null 2>&1; then
    fail "garbled-leaf: --check did not notice"
else
    "$FSCK" "$img" --repair > "$WORK/rep" 2>&1
    r=$?
    if [ $r -ne 1 ] && [ $r -ne 4 ]; then
        fail "garbled-leaf: --repair exited $r"; sed 's/^/        /' "$WORK/rep"
    elif ! "$FSCK" "$img" --check > "$WORK/chk" 2>&1; then
        fail "garbled-leaf: --check still fails after the repair"
        sed 's/^/        /' "$WORK/rep" "$WORK/chk"
    elif ! same "$img" /a.txt /e /f; then
        fail "garbled-leaf: files outside the leaf were lost"
        sed 's/^/        /' "$WORK/rep"
    else
        kept=$("$FSCK" "$img" --ls /many | grep -c ' n[0-9]')
        if [ "$kept" -lt 300 ]; then
            fail "garbled-leaf: only $kept of 400 names survived"
        else
            pass "garbled-leaf: salvaged, $kept of 400 names in /many kept"
        fi
    fi
fi

# A garbled uberblock alone is a crash, not damage: the ring steps over it
# and there is nothing to repair beyond committing that.
img="$WORK/uber.img"
cp "$BASE" "$img"
newest=$("$FSCK" "$img" --info | sed -n 's/.*newest is slot *\([0-9]*\).*/\1/p')
"$DAMAGE" "$img" flip $((1 + newest))
"$FSCK" "$img" --repair >/dev/null 2>&1
if "$FSCK" "$img" --check >/dev/null 2>&1; then
    pass "garbled-uberblock: the ring stepped over it"
else
    fail "garbled-uberblock: does not check after repair"
fi

if [ $fails -ne 0 ]; then
    echo "$fails repair case(s) FAILED"
    exit 1
fi
echo "repair test passed"
