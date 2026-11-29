#!/bin/sh
# schdrv -- the Linux drivers this machine has installed, and what they need.
#
#     schdrv [list]           installed drivers, and this machine's devices
#     schdrv detect [-a]      the drivers this machine's devices match (-a: add them)
#     schdrv add DRIVER...    add to /etc/schos/drivers and download its firmware
#     schdrv del DRIVER...    take out of it, and its firmware with it
#     schdrv sync             make the machine match /etc/schos/drivers
#     schdrv firmware DRIVER  the firmware files a driver can ask for
#
# /etc/schos/drivers is a list like apk's world file. The drivers are built
# into LKL; what installing one means is getting its firmware, which comes
# from Alpine's linux-firmware-* packages through apk, all of it under the
# virtual package .schos-drivers. Alpine splits linux-firmware by folder:
# rtl_nic/... is linux-firmware-rtl_nic, and loose files are
# linux-firmware-other. After a change, the lkl-drivers job is told to look
# again (SIGHUP), so a card whose firmware just arrived comes up.
set -u

LIST=/etc/schos/drivers
LIB=/usr/lib/lkl
ALIASES=$LIB/modules.alias
FIRMWARE=$LIB/modules.firmware
VIRTUAL=.schos-drivers

say()  { printf '\033[1m%s\033[0m\n' "$*"; }
fail() { printf '\033[1;31mschdrv: %s\033[0m\n' "$*" >&2; exit 1; }

[ -f "$ALIASES" ] || fail "no $ALIASES: this image was built without LKL"

norm() { echo "$1" | tr '-' '_'; }

installed() {
    [ -f "$LIST" ] && sed -e 's/#.*//' -e 's/[[:space:]]//g' "$LIST" | grep -v '^$' | sort -u
}

known() {   # a driver built into this LKL
    d=$(norm "$1")
    grep -q " $d\$" "$ALIASES" || grep -q "^$d " "$FIRMWARE"
}

fw_files() { grep "^$(norm "$1") " "$FIRMWARE" 2>/dev/null | cut -d' ' -f2; }

# Alpine's package for a firmware path.
fw_package() {
    case "$1" in
    */*) echo "linux-firmware-${1%%/*}" ;;
    *)   echo "linux-firmware-other" ;;
    esac
}

packages_for() { for f in $(fw_files "$1"); do fw_package "$f"; done | sort -u; }

has_firmware() {   # at least one of a driver's files, compressed or not
    for f in $(fw_files "$1"); do
        for d in /lib/firmware /usr/lib/firmware; do
            for s in "" .zst .xz; do
                [ -f "$d/$f$s" ] && return 0
            done
        done
    done
    return 1
}

matched() {   # the drivers lkl-pci -a matched to this machine's devices
    lkl-pci -a 2>/dev/null | sed -n 's/^lkl-pci: [0-9a-f:.]* [0-9a-f:]* class [0-9a-f]*: \([A-Za-z0-9_]*\).*/\1/p' | sort -u
}

kick() {   # the lkl-drivers job (its pidfile): look again
    pid=$(cat /run/lkl-drivers.pid 2>/dev/null) || return 0
    [ "$(cat "/proc/$pid/comm" 2>/dev/null)" = lkl-pci ] || return 0
    kill -HUP "$pid" 2>/dev/null && say "lkl-drivers told to look again."
}

sync_list() {
    pkgs=
    for d in $(installed); do
        known "$d" || { echo "schdrv: $d is not a driver this LKL has; skipped" >&2; continue; }
        pkgs="$pkgs $(packages_for "$d")"
    done
    pkgs=$(echo $pkgs | tr ' ' '\n' | sort -u | tr '\n' ' ')
    if [ -n "${pkgs# }" ]; then
        say "Firmware packages: $pkgs"
        # shellcheck disable=SC2086
        apk add --virtual "$VIRTUAL" $pkgs || fail "apk could not install the firmware (is the network up?)"
    elif apk info -e "$VIRTUAL" >/dev/null 2>&1; then
        apk del "$VIRTUAL" || fail "apk could not remove the old firmware"
    else
        say "No driver in $LIST needs firmware; nothing to download."
    fi
    kick
}

need_root() { [ "$(id -u)" -eq 0 ] || fail "needs root: su -c 'schdrv $*'"; }

list() {
    say "Installed ($LIST):"
    inst=$(installed)
    [ -n "$inst" ] || echo "  (none)"
    for d in $inst; do
        if ! known "$d"; then state="not in this LKL"
        elif [ -z "$(fw_files "$d")" ]; then state="needs no firmware"
        elif has_firmware "$d"; then state="firmware: $(packages_for "$d" | tr '\n' ' ')"
        else state="firmware missing: schdrv sync"
        fi
        printf '  %-12s %s\n' "$d" "$state"
    done
    echo
    say "This machine's devices:"
    lkl-pci -a 2>/dev/null | sed -n 's/^lkl-pci: \([0-9a-f][0-9a-f]:\)/  \1/p'
}

detect() {
    add=0
    [ "${1:-}" = -a ] && add=1
    m=$(matched)
    [ -n "$m" ] || { echo "No device here has a Linux driver in this LKL."; return 0; }
    for d in $m; do
        if installed | grep -qx "$d"; then s="installed"
        elif [ -z "$(fw_files "$d")" ]; then s="needs no firmware"
        else s="not installed: schdrv add $d"
        fi
        printf '  %-12s %s\n' "$d" "$s"
    done
    if [ $add -eq 1 ]; then add $m; fi
}

add() {
    need_root add "$@"
    mkdir -p "${LIST%/*}"
    [ -f "$LIST" ] || : > "$LIST"
    for d in "$@"; do
        d=$(norm "$d")
        known "$d" || fail "$d is not a driver in this LKL (see $ALIASES)"
        installed | grep -qx "$d" || echo "$d" >> "$LIST"
    done
    sync_list
}

del() {
    need_root del "$@"
    [ -f "$LIST" ] || return 0
    for d in "$@"; do
        d=$(norm "$d")
        sed -i "/^[[:space:]]*$d[[:space:]]*\(#.*\)\{0,1\}\$/d" "$LIST"
    done
    sync_list
}

case "${1:-list}" in
list)     list ;;
detect)   shift; detect "$@" ;;
add)      shift; [ $# -gt 0 ] || fail "add what? e.g. schdrv add r8169"; add "$@" ;;
del|rm|remove) shift; [ $# -gt 0 ] || fail "del what?"; del "$@" ;;
sync)     need_root sync; sync_list ;;
firmware) shift; fw_files "${1:?which driver?}" ;;
-h|--help|help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//' ;;
*)        fail "unknown command '$1' (schdrv help)" ;;
esac
