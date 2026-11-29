#!/bin/sh
# gpu-probe: run Linux's amdgpu, in LKL, on this machine's AMD GPU.
#
#     gpu-probe                 with one AMD GPU, use it
#     gpu-probe 03:00.0         that one
#     gpu-probe -s 120 ...      keep Linux running that many seconds (default 60)
#
# Sits in a folder with lkl-pci and, optionally, firmware/ (laid out as
# /lib/firmware is; without it, SchOS's own /lib/firmware): the one this script is in, $GPU_BUNDLE, or the first such
# folder on a mounted disk. The log goes into logs/ beside it, synced every two
# seconds -- once the driver takes the screen, the log on the stick may be all
# that is left to read. docs/plan/gpu.md.
set -u
say()  { printf '\033[1m%s\033[0m\n' "$*"; }
fail() { printf '\033[1;31mgpu-probe: %s\033[0m\n' "$*" >&2; exit 1; }

secs=60
case "${1:-}" in
-h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
-s) secs=${2:?}; shift 2 ;;
esac
[ "$(id -u)" -eq 0 ] || fail "needs root, to claim the GPU: su -c 'gpu-probe $*'"

is_bundle() { [ -f "$1/lkl-pci" ]; }
bundle=
here=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
for d in "${GPU_BUNDLE:-}" "$here" "$PWD" /Volumes/*/ /Volumes/*/*/; do
    [ -n "$d" ] && is_bundle "$d" && { bundle=$(cd "$d" && pwd); break; }
done
[ -n "$bundle" ] || fail "no lkl-pci found. Plug in the stick with it (it mounts under /Volumes by itself), or set GPU_BUNDLE=/path/to/it"
lkl=$bundle/lkl-pci
chmod +x "$lkl" 2>/dev/null

devs=$("$lkl" -l 2>&1) || fail "cannot list PCI devices: $devs"
gpus=$(echo "$devs" | grep ' class 03')
say "GPUs:"
echo "$gpus" | sed 's/^/  /'
addr=${1:-}
if [ -z "$addr" ]; then
    amd=$(echo "$gpus" | grep ' 1002:')
    [ "$(echo "$amd" | grep -c .)" -eq 1 ] ||
        { echo; echo "Say which one: gpu-probe <address>, e.g. gpu-probe ${gpus%% *}"; exit 2; }
    addr=${amd%% *}
fi
addr=${addr#0000:}
line=$(echo "$gpus" | grep "^$addr ") || fail "no GPU at $addr (see the list above)"

mkdir -p "$bundle/logs"
log="$bundle/logs/$(date +%Y%m%d-%H%M%S)-$(echo "$addr" | tr ':' '-').log"
{
    echo "gpu-probe (LKL) $(date)"
    echo "bundle $bundle"
    echo "gpu    $line"
    uname -a 2>/dev/null
    echo
} > "$log"

flags="-m 1024 -t $secs -V"
# The stick's firmware is looked in first, then SchOS's /lib/firmware
# (apk add linux-firmware-amdgpu).
[ -d "$bundle/firmware" ] && flags="$flags -F $bundle/firmware"
case "$line" in
*boot-display*)
    # The kernel hands the screen over only when nothing has it mapped: a
    # desktop running (XPrism) holds it, and the claim fails with EBUSY.
    holders=
    for p in /proc/[0-9]*; do
        [ "${p#/proc/}" = "$$" ] && continue
        held=0
        for f in "$p"/fd/*; do
            case "$(readlink "$f" 2>/dev/null)" in /dev/fb*|/dev/dri/*) held=1; break ;; esac
        done
        [ $held -eq 0 ] && grep -q '/dev/fb' "$p/maps" 2>/dev/null && held=1
        [ $held -eq 1 ] && holders="$holders ${p#/proc/}:$(cat "$p/comm" 2>/dev/null)"
    done
    if [ -n "$holders" ]; then
        echo "screen held by:$holders" >> "$log"
        fail "the screen is in use by:$holders
Close the desktop first, then run gpu-probe from a text console (Ctrl+Alt+F2)."
    fi
    flags="$flags -b"
    echo
    say "This GPU drives the screen you are looking at."
    echo "When amdgpu takes it, the screen can go black or freeze until a reboot."
    echo "Everything is logged to the stick as it happens:"
    echo "  $log"
    echo "Ctrl+C now to stop; starting in 5 seconds."
    sleep 5
    ;;
esac

say "Starting Linux with amdgpu (Ctrl+C stops it)..."
echo "lkl-pci $flags $addr" >> "$log"
# shellcheck disable=SC2086
"$lkl" $flags "$addr" >> "$log" 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null' INT TERM
( while kill -0 "$pid" 2>/dev/null; do sync; sleep 2; done ) &
tail -n +1 -f "$log" &
tp=$!
wait "$pid"
rc=$?
sleep 1
kill "$tp" 2>/dev/null
sync
echo
say "lkl-pci stopped (status $rc). Log: $log"
