#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build an image with something in every kind of record, then let schfs_fuzz
# damage it ITERATIONS times. See tools/schfs_fuzz.c.
#
#   tools/posix/schfs_fuzz.sh <mkschfs> <schfs_fsck> <schfs_fuzz> [ITERATIONS] [SEED]
set -e
MKSCHFS=$1 FSCK=$2 FUZZ=$3 N=${4:-400} SEED=${5:-1}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
T="$WORK/tree"
mkdir -p "$T/d1/d2/d3" "$T/many"
printf 'small\n' > "$T/s"
head -c 70000 /dev/urandom > "$T/d1/mid"
head -c 400000 /dev/urandom > "$T/d1/d2/big"
ln "$T/s" "$T/d1/hard"
ln -s ../s "$T/d1/sym"
i=0; while [ $i -lt 150 ]; do printf '%d\n' $i > "$T/many/f$i"; i=$((i + 1)); done
"$MKSCHFS" "$WORK/base.img" --sysroot "$T" --size 2048 --snapshot old >/dev/null
mkdir -p "$WORK/keep"
echo "SchFS mount fuzzer: $N damaged images, seed $SEED"
if ! ASAN_OPTIONS=detect_leaks=0 "$FUZZ" "$WORK/base.img" "$N" "$SEED" --fsck "$FSCK" --keep "$WORK/keep"; then
    mkdir -p build/fuzz-failures
    cp "$WORK"/keep/*.img build/fuzz-failures/ 2>/dev/null || true
    echo "failing images kept in build/fuzz-failures/"
    exit 1
fi
