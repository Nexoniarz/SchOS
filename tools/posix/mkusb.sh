#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build a live USB disk image with one FAT32 EFI system partition. The kernel
# must contain the live ramdisk, just as it does on the ISO.

set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: mkusb.sh BOOTX64.EFI live-kernel output.img" >&2
    exit 2
fi
loader=$1
kernel=$2
out=$3

for tool in sfdisk mformat mmd mcopy; do
    command -v "$tool" >/dev/null || { echo "mkusb: needs $tool" >&2; exit 1; }
done
for file in "$loader" "$kernel"; do
    [ -f "$file" ] && [ -s "$file" ] || { echo "mkusb: missing or empty $file" >&2; exit 1; }
done
if [ -e "$out" ] && [ ! -f "$out" ]; then
    echo "mkusb: output must be a regular image file" >&2
    exit 1
fi

# Start the only partition on a 1 MiB boundary. Leave space for the FATs,
# directories and future files, and keep small payloads above FAT32's floor.
payload=$(( $(wc -c < "$loader") + $(wc -c < "$kernel") ))
mib=$(( (payload + 1048575) / 1048576 + 32 ))
if [ "$mib" -lt 64 ]; then
    mib=64
fi
start=2048
sectors=$((mib * 2048))
tmp=$(mktemp "$out.XXXXXX")
trap 'rm -f "$tmp"' 0
trap 'exit 1' HUP INT TERM

dd if=/dev/zero of="$tmp" bs=512 count=0 seek=$((start + sectors)) 2>/dev/null
sfdisk --quiet --label dos "$tmp" <<EOF
start=$start, size=$sectors, type=ef
EOF

fat=$tmp@@$((start * 512))
mformat -i "$fat" -F -h 255 -s 63 -H "$start" -T "$sectors" -v SCHOS ::
mmd -i "$fat" ::/EFI ::/EFI/BOOT ::/schos
mcopy -i "$fat" "$loader" ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$fat" "$kernel" ::/schos/kernel
chmod 0644 "$tmp"
mv -f "$tmp" "$out"
echo "mkusb: $out ($mib MiB FAT32 EFI system partition)"
