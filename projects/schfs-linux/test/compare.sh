#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The same tests, on ext4, btrfs, xfs and SchFS, side by side.
#
#   compare.sh OUTDIR DEV1 DEV2 DEV3 DEV4
#
# Each device is formatted with one filesystem and mounted at /mnt/<fs>. Run
# as root in a disposable machine: it formats the devices it is given. Results
# land in OUTDIR as report.md (the tables) and logs/ (everything said).
#
# Four kinds of test:
#   semantics   what POSIX and Linux promise, each a yes/no per filesystem
#   integrity   fsx and fsstress, then each filesystem's own checker
#   performance sequential and random I/O, and many small files
#   space       what a known dataset costs on disk
#
# SchFS runs through FUSE and the other three in the kernel, so performance
# compares a userspace filesystem with kernel ones; the gap is mostly FUSE's
# round trips, and the report says so.

set -u
OUT=$1; shift
DEVS=("$@")
# ONLY="schfs" (or any subset) runs just those, for iterating on one.
read -ra FSS <<< "${ONLY:-ext4 btrfs xfs schfs}"
mkdir -p "$OUT/logs"
LOG="$OUT/logs"
XFSTESTS=${XFSTESTS:?set XFSTESTS to the xfstests lib directory}
FSX=$XFSTESTS/ltp/fsx
FSSTRESS=$XFSTESTS/ltp/fsstress

declare -A RES     # RES[test|fs] = cell text
TESTS=()           # row order
SECTION=()         # row -> section heading

row() { local t=$1; shift; if [[ ! " ${TESTS[*]} " =~ " $t " ]]; then TESTS+=("$t"); SECTION+=("$CUR_SECTION"); fi; }
set_res() { row "$1"; RES["$1|$2"]=$3; }

mkfs_one() {
    local fs=$1 dev=$2
    wipefs -aq "$dev"
    case $fs in
    ext4)  mkfs.ext4 -q -F "$dev" ;;
    btrfs) mkfs.btrfs -q -f "$dev" ;;
    xfs)   mkfs.xfs -q -f "$dev" ;;
    schfs) mkfs.schfs -L test "$dev" >/dev/null ;;
    esac
}

mount_one() {
    local fs=$1 dev=$2 mnt=/mnt/$fs
    mkdir -p "$mnt"
    case $fs in
    schfs) schfs "$dev" "$mnt" -o allow_other ;;
    *)     mount -t "$fs" "$dev" "$mnt" ;;
    esac
}

umount_one() {
    local fs=$1
    umount "/mnt/$fs"
    # The daemon commits on the way out; wait for it rather than for umount.
    if [ "$fs" = schfs ]; then
        for _ in $(seq 600); do pgrep -x schfs >/dev/null || break; sleep 0.1; done
    fi
}

check_one() {
    local fs=$1 dev=$2
    case $fs in
    ext4)  e2fsck -fn "$dev" ;;
    btrfs) btrfs check --readonly "$dev" ;;
    xfs)   xfs_repair -n "$dev" ;;
    schfs) schfs_fsck "$dev" --check ;;
    esac
}

# ---------------------------------------------------------------------------
# Semantics: each check prints nothing and exits 0 for "yes".
# ---------------------------------------------------------------------------

t_ns_times() { touch a; local s; s=$(stat -c %y a); [[ $s =~ \.[0-9]{9} ]] && [[ ! $s =~ \.000000000 ]]; }
t_mtime_on_write() { echo 1 > b; local m1; m1=$(stat -c %Y.%y b); sleep 0.05; echo 2 >> b; [ "$(stat -c %Y.%y b)" != "$m1" ]; }
t_ctime_on_chmod() { echo 1 > c; local c1; c1=$(stat -c %z c); sleep 0.05; chmod 600 c; [ "$(stat -c %z c)" != "$c1" ]; }
t_dir_mtime_on_create() { mkdir d; local m; m=$(stat -c %y d); sleep 0.05; touch d/x; [ "$(stat -c %y d)" != "$m" ]; }
t_birth_time() { touch e; [ "$(stat -c %W e)" != 0 ] && [ "$(stat -c %W e)" != "-" ]; }
t_name_255() { local n; n=$(printf 'n%.0s' $(seq 255)); touch "$n" && [ -e "$n" ]; }
t_name_256_refused() { local n; n=$(printf 'n%.0s' $(seq 256)); ! touch "$n" 2>/dev/null; }
t_deep_path() { local p=.; for i in $(seq 200); do p=$p/dddddddddddddddddd; done; mkdir -p "$p" && touch "$p/f" && [ -e "$p/f" ]; }
t_hardlinks() { echo x > h1; ln h1 h2; [ "$(stat -c %h h1)" = 2 ] && rm h1 && [ "$(cat h2)" = x ]; }
t_rename_replace() { echo a > r1; echo b > r2; mv r1 r2; [ "$(cat r2)" = a ] && [ ! -e r1 ]; }
# Link counts are not compared: btrfs reports 1 for every directory.
t_rename_dir_across() { mkdir -p p1/c p2; touch p1/c/f; mv p1/c p2/; [ -e p2/c/f ] && [ ! -e p1/c ] && [ "$(cd p2/c/.. && pwd -P)" = "$(cd p2 && pwd -P)" ]; }
t_rename_noreplace() { echo a > n1; echo b > n2; ! mv --no-clobber --update=none-fail n1 n2 2>/dev/null || [ "$(cat n2)" = b ]; [ "$(cat n2)" = b ]; }
t_rename_exchange() { echo a > x1; echo b > x2; mv --exchange x1 x2 && [ "$(cat x1)" = b ] && [ "$(cat x2)" = a ]; }
t_unlink_open() { echo data > u; exec 9<u; rm u; local s; s=$(cat <&9); exec 9<&-; [ "$s" = data ]; }
t_sparse() { truncate -s 0 sp; dd if=/dev/zero of=sp bs=1 count=1 seek=1G conv=notrunc status=none; [ "$(stat -c %s sp)" = 1073741825 ] && [ "$(du -k sp | cut -f1)" -lt 1024 ]; }
t_huge_size() { truncate -s 4T big4t && [ "$(stat -c %s big4t)" = 4398046511104 ]; }
t_xattr_small() { touch xa; setfattr -n user.k -v v xa && [ "$(getfattr --only-values -n user.k xa)" = v ]; }
# Through Python: a 64 KiB value as setfattr's hex argument is longer than one
# command-line argument may be.
t_xattr_64k() { touch xb; python3 -c 'import os; v=os.urandom(65536); os.setxattr("xb", "user.big", v); assert os.getxattr("xb", "user.big") == v'; }
t_xattr_many() { touch xc; for i in $(seq 1000); do setfattr -n user.a$i -v $i xc || return 1; done; [ "$(getfattr -d xc | grep -c '^user.a')" = 1000 ]; }
t_xattr_trusted() { touch xd; setfattr -n trusted.t -v 1 xd && [ "$(getfattr --only-values -n trusted.t xd)" = 1 ]; }
t_acl_store() { touch ac; setfacl -m u:nobody:r ac && getfacl -c ac | grep -q '^user:nobody:r--'; }
t_acl_enforce() { echo s > ae; chmod 600 ae; setfacl -m u:nobody:r ae; chmod 711 .; runuser -u nobody -- cat ae >/dev/null 2>&1; }
t_chattr_immutable() { touch ci; chattr +i ci || return 1; local ok=1; echo x >> ci 2>/dev/null && ok=0; rm ci 2>/dev/null && ok=0; chattr -i ci; [ $ok = 1 ]; }
t_chattr_append() { echo a > ca; chattr +a ca || return 1; local ok=1; echo b >> ca || ok=0; echo c > ca 2>/dev/null && ok=0; chattr -a ca; [ $ok = 1 ] && [ "$(cat ca)" = "$(printf 'a\nb')" ]; }
t_fallocate() { fallocate -l 10M fa && [ "$(stat -c %s fa)" = 10485760 ]; }
t_mknod() { mkfifo ff && mknod cd c 1 3 && mknod bd b 7 1048575 && [ -p ff ] && [ -c cd ] && [ -b bd ] && [ "$(stat -c %T bd)" = fffff ]; }
t_symlink_long() { local t; t=$(printf 't%.0s' $(seq 4000)); ln -s "$t" sl && [ "$(readlink sl)" = "$t" ]; }
t_10k_entries() { mkdir big; (cd big && seq 10000 | xargs touch); [ "$(ls -f big | wc -l)" = 10002 ]; }
t_readdir_resume() { mkdir rd; (cd rd && seq 3000 | xargs touch); python3 - rd <<'PY'
import os, sys
d = sys.argv[1]
seen = []
with os.scandir(d) as it:
    for i, e in enumerate(it):
        seen.append(e.name)
        if i == 1000:
            for n in ("new1", "new2"): open(os.path.join(d, n), "w").close()
            os.unlink(os.path.join(d, seen[0]))
missing = set(str(i) for i in range(1, 3001)) - set(seen)
sys.exit(1 if missing or len(seen) != len(set(seen)) else 0)
PY
}
t_reflink() { head -c 1M /dev/urandom > rl1; cp --reflink=always rl1 rl2 2>/dev/null && cmp -s rl1 rl2; }
t_o_tmpfile() { python3 -c 'import os; fd=os.open(".", os.O_TMPFILE|os.O_RDWR, 0o600); os.write(fd, b"x"); os.close(fd)'; }

SEM_TESTS=(
  "nanosecond timestamps:t_ns_times"
  "mtime moves on write:t_mtime_on_write"
  "ctime moves on chmod:t_ctime_on_chmod"
  "directory mtime moves on create:t_dir_mtime_on_create"
  "birth time (statx):t_birth_time"
  "255-byte name:t_name_255"
  "256-byte name refused:t_name_256_refused"
  "3800-byte path:t_deep_path"
  "hard links:t_hardlinks"
  "rename over a file:t_rename_replace"
  "rename a directory across parents:t_rename_dir_across"
  "rename, no-replace:t_rename_noreplace"
  "rename, exchange:t_rename_exchange"
  "read after unlink while open:t_unlink_open"
  "sparse file (1 GiB hole):t_sparse"
  "4 TiB file size:t_huge_size"
  "xattr:t_xattr_small"
  "64 KiB xattr value:t_xattr_64k"
  "1000 xattrs on one file:t_xattr_many"
  "trusted.* xattr:t_xattr_trusted"
  "POSIX ACL stored:t_acl_store"
  "POSIX ACL enforced:t_acl_enforce"
  "chattr +i enforced:t_chattr_immutable"
  "chattr +a enforced:t_chattr_append"
  "fallocate:t_fallocate"
  "FIFO and device nodes (20-bit minor):t_mknod"
  "4000-byte symlink target:t_symlink_long"
  "10000 entries in one directory:t_10k_entries"
  "readdir while the directory changes:t_readdir_resume"
  "reflink copy:t_reflink"
  "O_TMPFILE:t_o_tmpfile"
)

run_semantics() {
    local fs=$1
    CUR_SECTION="Semantics"
    local dir=/mnt/$fs/sem
    mkdir -p "$dir"; chmod 755 /mnt/$fs "$dir"
    for entry in "${SEM_TESTS[@]}"; do
        local name=${entry%%:*} fn=${entry##*:}
        local sub=$dir/${fn#t_}
        mkdir -p "$sub"
        if (cd "$sub" && "$fn") >>"$LOG/sem-$fs.log" 2>&1; then
            set_res "$name" "$fs" "yes"
        else
            set_res "$name" "$fs" "**no**"
        fi
    done
}

# ---------------------------------------------------------------------------
# Integrity
# ---------------------------------------------------------------------------

run_integrity() {
    local fs=$1 dev=$2
    CUR_SECTION="Integrity"
    local dir=/mnt/$fs/int
    mkdir -p "$dir"
    if timeout 1800 "$FSX" -q -N 100000 -l 8000000 -S 42 "$dir/fsx" >"$LOG/fsx-$fs.log" 2>&1; then
        set_res "fsx, 100000 operations, checked" "$fs" "pass"
    else
        set_res "fsx, 100000 operations, checked" "$fs" "**FAIL**"
    fi
    if timeout 1800 "$FSSTRESS" -d "$dir/stress" -n 20000 -p 4 -s 7 >"$LOG/fsstress-$fs.log" 2>&1; then
        set_res "fsstress, 4 × 20000 operations" "$fs" "pass"
    else
        set_res "fsstress, 4 × 20000 operations" "$fs" "**FAIL**"
    fi
    umount_one "$fs"
    if check_one "$fs" "$dev" >"$LOG/fsck-$fs.log" 2>&1; then
        set_res "own checker clean afterwards" "$fs" "clean"
    else
        set_res "own checker clean afterwards" "$fs" "**errors**"
    fi
    mount_one "$fs" "$dev"
}

# ---------------------------------------------------------------------------
# Performance and space
# ---------------------------------------------------------------------------

secs() { local s=$1 e=$2; awk -v s="$s" -v e="$e" 'BEGIN{printf "%.2f", e-s}'; }
now() { date +%s.%N; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }

run_perf() {
    local fs=$1
    CUR_SECTION="Performance"
    local dir=/mnt/$fs/perf
    mkdir -p "$dir"; drop
    local t0 t1
    t0=$(now); dd if=/dev/zero of="$dir/seq" bs=1M count=1024 conv=fsync status=none; t1=$(now)
    set_res "sequential write 1 GiB, MB/s" "$fs" "$(awk -v t="$(secs "$t0" "$t1")" 'BEGIN{printf "%.0f", 1024/t}')"
    drop
    t0=$(now); dd if="$dir/seq" of=/dev/null bs=1M status=none; t1=$(now)
    set_res "sequential read 1 GiB, MB/s" "$fs" "$(awk -v t="$(secs "$t0" "$t1")" 'BEGIN{printf "%.0f", 1024/t}')"
    rm -f "$dir/seq"

    fio --name=rw --directory="$dir" --size=256M --bs=4k --rw=randwrite \
        --ioengine=psync --runtime=20 --time_based --end_fsync=1 \
        --output-format=terse --terse-version=3 >"$LOG/fio-w-$fs.txt" 2>&1
    set_res "random 4 KiB write, IOPS" "$fs" "$(awk -F';' '{print $49}' "$LOG/fio-w-$fs.txt" | head -1)"
    drop
    fio --name=rw --directory="$dir" --size=256M --bs=4k --rw=randread \
        --ioengine=psync --runtime=20 --time_based \
        --output-format=terse --terse-version=3 >"$LOG/fio-r-$fs.txt" 2>&1
    set_res "random 4 KiB read, IOPS" "$fs" "$(awk -F';' '{print $8}' "$LOG/fio-r-$fs.txt" | head -1)"
    rm -f "$dir"/rw.*

    mkdir -p "$dir/many"; drop
    # One process creating them all, so the time is the filesystem's and not
    # the cost of starting 10000 programs.
    t0=$(now)
    python3 -c '
import os, sys
root = sys.argv[1]
data = bytes(1024)
for d in range(20):
    os.mkdir(f"{root}/{d}")
    for f in range(500):
        with open(f"{root}/{d}/{f}", "wb") as fh:
            fh.write(data)
' "$dir/many"
    sync; t1=$(now)
    set_res "create 10000 × 1 KiB files, s" "$fs" "$(secs "$t0" "$t1")"
    drop
    t0=$(now); find "$dir/many" -type f -exec stat -c %s {} + >/dev/null; t1=$(now)
    set_res "stat 10000 files (cold), s" "$fs" "$(secs "$t0" "$t1")"
    t0=$(now); rm -rf "$dir/many"; sync; t1=$(now)
    set_res "delete 10000 files, s" "$fs" "$(secs "$t0" "$t1")"

    CUR_SECTION="Space"
    local before after
    sync; before=$(df -k --output=used "/mnt/$fs" | tail -1)
    cp -a "$DATASET" "$dir/data"; sync
    after=$(df -k --output=used "/mnt/$fs" | tail -1)
    set_res "dataset ($(du -sh --apparent-size "$DATASET" | cut -f1) apparent) costs, MiB" "$fs" "$(( (after - before) / 1024 ))"
    if diff -r "$DATASET" "$dir/data" >/dev/null 2>&1; then
        set_res "dataset copied back identical" "$fs" "yes"
    else
        set_res "dataset copied back identical" "$fs" "**no**"
    fi
    rm -rf "$dir/data"
}

# ---------------------------------------------------------------------------
# xfstests, generic quick group, TEST_DEV only
# ---------------------------------------------------------------------------

run_xfstests() {
    local fs=$1
    [ -n "${NO_XFSTESTS:-}" ] && return
    CUR_SECTION="xfstests (generic/quick)"
    local tdev=${XT_DEVS%% *} sdev=${XT_DEVS##* }
    mkfs_one "$fs" "$tdev" >/dev/null 2>&1
    # xfstests formats the scratch device itself for a kernel filesystem; for
    # a FUSE one it cannot, so it gets an empty SchFS to start from.
    mkfs_one "$fs" "$sdev" >/dev/null 2>&1
    local cfg=/tmp/xfstests-$fs.cfg
    mkdir -p /mnt/xt-test /mnt/xt-scratch
    {
        echo "export TEST_DEV=$tdev"
        echo "export TEST_DIR=/mnt/xt-test"
        echo "export SCRATCH_DEV=$sdev"
        echo "export SCRATCH_MNT=/mnt/xt-scratch"
        if [ "$fs" = schfs ]; then
            echo "export FSTYP=fuse"
            echo "export FUSE_SUBTYP=.schfs"
            # nosubtype: xfstests checks that df calls it "fuse".
            # dev,suid: a FUSE mount is nodev,nosuid unless told, which is
            # mount policy rather than the filesystem, and tests of set-id
            # bits and device nodes need them.
            echo "export FUSE_MOUNT_OPTIONS='-o allow_other,nosubtype,dev,suid'"
            echo "export TEST_FS_MOUNT_OPTS='-o allow_other,nosubtype,dev,suid'"
        else
            echo "export FSTYP=$fs"
        fi
    } > "$cfg"
    mkdir -p "/tmp/xt-$fs"
    # XT_STACKS=SECONDS: after that long, dump every blocked task's stack to
    # the console, which is how a test that hangs says where.
    if [ -n "${XT_STACKS:-}" ]; then
        ( sleep "$XT_STACKS"; echo 1 > /proc/sys/kernel/sysrq; echo w > /proc/sysrq-trigger
          ps -eo pid,ppid,stat,wchan:32,args | grep -vE "\\[|ps -eo|systemd|dhcpcd|agetty|backdoor" |
              while IFS= read -r l; do echo "xt-ps: $l" > /dev/kmsg; done
          for p in $(pgrep -f xfs_io); do cat /proc/$p/stack | sed "s/^/xt-stack $p: /" > /dev/kmsg; done ) &
    fi
    ( cd "/tmp/xt-$fs" && HOST_OPTIONS=$cfg timeout "${XFSTESTS_TIMEOUT:-7200}" \
        xfstests-check ${XT_TESTS:--g generic/quick} ) >"$LOG/xfstests-$fs.log" 2>&1
    local ran notrun failed
    ran=$(grep -E '^Ran:' "$LOG/xfstests-$fs.log" | tail -1 | wc -w)
    notrun=$(grep -E '^Not run:' "$LOG/xfstests-$fs.log" | tail -1 | wc -w)
    failed=$(grep -E '^Failures:' "$LOG/xfstests-$fs.log" | tail -1 | wc -w)
    ran=$((ran ? ran - 1 : 0)); notrun=$((notrun ? notrun - 2 : 0)); failed=$((failed ? failed - 1 : 0))
    set_res "tests run" "$fs" "$ran"
    set_res "passed" "$fs" "$((ran - failed))"
    set_res "failed" "$fs" "$failed"
    set_res "not run (feature or setup missing)" "$fs" "$notrun"
    grep -E '^Failures:' "$LOG/xfstests-$fs.log" | tail -1 | cut -d' ' -f2- > "$LOG/xfstests-failures-$fs.txt"
    cp -r "/tmp/xt-$fs/results" "$LOG/xfstests-results-$fs" 2>/dev/null
    umount /mnt/xt-test /mnt/xt-scratch 2>/dev/null
}

# ---------------------------------------------------------------------------

DATASET=${DATASET:?set DATASET to a directory tree to copy}
for i in "${!FSS[@]}"; do
    fs=${FSS[$i]} dev=${DEVS[$i]}
    echo "== $fs on $dev" >&2
    # XT_ONLY=1: xfstests alone, for iterating on what it finds.
    if [ -z "${XT_ONLY:-}" ]; then
        mkfs_one "$fs" "$dev" >"$LOG/mkfs-$fs.log" 2>&1
        mount_one "$fs" "$dev" || { echo "cannot mount $fs" >&2; continue; }
        run_semantics "$fs"
        run_integrity "$fs" "$dev"
        run_perf "$fs"
        umount_one "$fs"
    fi
    run_xfstests "$fs"
done

{
    echo "# SchFS next to ext4, btrfs and XFS"
    echo
    echo "Kernel $(uname -r). SchFS through FUSE (libfuse $(pkg-config --modversion fuse3 2>/dev/null || echo 3)); ext4, btrfs and XFS in the kernel."
    echo
    prev=""
    for i in "${!TESTS[@]}"; do
        t=${TESTS[$i]} s=${SECTION[$i]}
        if [ "$s" != "$prev" ]; then
            echo; echo "## $s"; echo
            printf '| |'; for fs in "${FSS[@]}"; do printf ' %s |' "$fs"; done; echo
            printf '|---|'; for fs in "${FSS[@]}"; do printf -- '---|'; done; echo
            prev=$s
        fi
        printf '| %s |' "$t"
        for fs in "${FSS[@]}"; do printf ' %s |' "${RES["$t|$fs"]:--}"; done
        echo
    done
    echo
    for fs in "${FSS[@]}"; do
        [ -s "$LOG/xfstests-failures-$fs.txt" ] && echo "xfstests failures on $fs: $(cat "$LOG/xfstests-failures-$fs.txt")" && echo
    done
} > "$OUT/report.md"
cat "$OUT/report.md"
