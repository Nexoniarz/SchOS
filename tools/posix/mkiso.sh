#!/bin/sh
# Build a bootable SchOS ISO.
#
#   tools/posix/mkiso.sh [output.iso]
#
# The FAT boot image contains the loader and the live kernel with its SCFF
# ramdisk. The El Torito catalog and the GPT EFI partition point at that same
# image. Chainloaders opening the ISO filesystem get an EFI executable and a
# small extent file that locates the kernel inside the FAT image.

set -e

# Run from anywhere: resolve the repo root from this script's own location
# rather than trusting the caller's working directory. Everything below is
# relative to it, and running from tools/posix/ used to fail with "missing
# build/kernel/kernel -- run make first" on a tree that was perfectly built.
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$script_dir/../.." && pwd)
# An output path given on the command line means where the *caller* is, not
# where the repo is, so it is made absolute before the cd below moves the goal
# posts under it. Without an argument the disc lands at the repo root, which is
# where `make iso` has always put it.
invoked_from=$(pwd)
OUT=${1:-schos.iso}
case $OUT in
    /*) ;;
    *)  OUT=$invoked_from/$OUT ;;
esac
cd "$repo"

BUILD=${BUILD:-build}
STAGING="$BUILD/iso"

KERNEL="$BUILD/kernel/kernel"
EFIAPP="$BUILD/uefi/BOOTX64.EFI"

[ -f "$KERNEL" ] || { echo "mkiso: missing $KERNEL -- run make first" >&2; exit 1; }
[ -f "$EFIAPP" ] || { echo "mkiso: missing $EFIAPP -- run 'make uefi' first" >&2; exit 1; }

for tool in mformat mmd mcopy mshowfat; do
    command -v "$tool" >/dev/null || { echo "mkiso: needs $tool (mtools)" >&2; exit 1; }
done

rm -rf "$STAGING"
mkdir -p "$STAGING/boot" "$STAGING/EFI/BOOT"
cp "$EFIAPP" "$STAGING/EFI/BOOT/BOOTX64.EFI"

# Sized from what actually goes in plus slack, rather than fixed: a hardcoded
# size is a thing that breaks quietly the first time the kernel grows.
EFI_IMG="$STAGING/boot/efiboot.img"
payload_kb=$(( ( $(wc -c < "$EFIAPP") + $(wc -c < "$KERNEL") + 1023 ) / 1024 ))
img_kb=$(( ( (payload_kb + 512 + 31) / 32 ) * 32 ))
# FAT16, chosen by cluster count: a firmware decides FAT12/16/32 from the
# number of clusters alone, as the spec says to, and FAT12 is the type older
# firmware is least likely to read on a removable disk. So at least 8 MB, and
# the smallest power-of-two cluster that keeps the count under FAT16's 65525.
[ "$img_kb" -lt 8192 ] && img_kb=8192
spc=1
while [ $(( img_kb * 2 / spc )) -gt 65000 ]; do spc=$(( spc * 2 )); done

# Explicit geometry lets mformat size a hard disk image instead of using
# one of its preset floppy capacities.
dd if=/dev/zero of="$EFI_IMG" bs=1024 count="$img_kb" status=none
mformat -i "$EFI_IMG" -h 64 -s 32 -c "$spc" -T $((img_kb * 2)) ::
mmd   -i "$EFI_IMG" ::/EFI ::/EFI/BOOT ::/schos
mcopy -i "$EFI_IMG" "$EFIAPP" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$EFI_IMG" "$KERNEL" ::/schos/kernel
"${PYTHON:-python3}" tools/python/iso_kernel_extent.py "$EFI_IMG" "$KERNEL" \
    "$STAGING/boot/kernel.extent"

if command -v xorriso >/dev/null 2>&1; then
    # Mark the existing El Torito image as an EFI partition without appending
    # it again. mkisofs can still build the optical and chainloader layout.
    set -- xorriso -as mkisofs -efi-boot-part --efi-boot-image
    usb_boot=1
elif command -v mkisofs >/dev/null 2>&1; then
    set -- mkisofs
    usb_boot=0
else
    echo "mkiso: need xorriso or mkisofs on PATH" >&2
    echo "       Windows: scoop install cdrtools" >&2
    echo "       Debian/Ubuntu: apt install xorriso" >&2
    exit 1
fi

"$@" \
    -quiet \
    -V SCHOS \
    -A "SchOS" \
    -R -J -joliet-long \
    -cache-inodes \
    -e boot/efiboot.img \
    -no-emul-boot \
    -o "$OUT" \
    "$STAGING"

echo "==> $OUT ($(wc -c < "$OUT") bytes)"
echo "    UEFI: make qemu-iso QEMU_ISO=\"$OUT\""
if [ "$usb_boot" -eq 1 ]; then
    echo "    USB:  dd if=$OUT of=/dev/sdX bs=4M"
else
    echo "    USB:  rebuild with xorriso to include an EFI system partition"
fi
