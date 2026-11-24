#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Stage a Linux DRM module set in load order from an existing, indexed kernel.

set -eu

if [ "$#" -ne 5 ]; then
    echo "usage: $0 OUT LINUX_ROOT RELEASE VMLINUX_BTF MODULE" >&2
    exit 2
fi

out=$1
root=$2
release=$3
btf=$4
gpu=$5
case "$gpu" in
    amdgpu|nouveau|virtio_gpu) ;;
    *) echo "ldls-stage-gpu: unsupported driver name $gpu" >&2; exit 2 ;;
esac
case "$release" in
    ''|*[!a-zA-Z0-9.+_-]*) echo "ldls-stage-gpu: invalid kernel release" >&2; exit 2 ;;
esac
if [ ! -s "$btf" ]; then
    echo "ldls-stage-gpu: supply the matching raw vmlinux BTF" >&2
    exit 1
fi
case "$(od -An -N2 -tx1 "$btf" | tr -d ' \n')" in
    9feb) ;;
    *) echo "ldls-stage-gpu: $btf is not little-endian raw BTF" >&2; exit 1 ;;
esac

mkdir -p "$out"
tmp=$(mktemp -d "$out/.gpu-modules.XXXXXX")
trap 'rm -r "$tmp"' EXIT
if ! modprobe -C /dev/null -d "$root" -S "$release" --show-depends "$gpu" > "$tmp/dependencies"; then
    echo "ldls-stage-gpu: use a Linux module tree indexed by depmod" >&2
    exit 1
fi

mkdir "$tmp/set"
ordered=
while read -r kind path extra; do
    case "$kind" in
        insmod) ;;
        builtin) continue ;;
        *) echo "ldls-stage-gpu: unsupported modprobe action $kind" >&2; exit 1 ;;
    esac
    [ -f "$path" ] || exit 1
    if [ -n "$extra" ]; then
        echo "ldls-stage-gpu: module options are unsupported in this bundle" >&2
        exit 1
    fi
    vermagic=$(modinfo -F vermagic "$path")
    if [ "${vermagic%% *}" != "$release" ]; then
        echo "ldls-stage-gpu: $path has a different kernel release" >&2
        exit 1
    fi
    name=${path##*/}
    case "$name" in
        *.ko)     cp "$path" "$tmp/set/$name" ;;
        *.ko.xz)  name=${name%.xz}; xz -dc "$path" > "$tmp/set/$name" ;;
        *.ko.zst) name=${name%.zst}; zstd -qdc "$path" > "$tmp/set/$name" ;;
        *.ko.gz)  name=${name%.gz}; gzip -dc "$path" > "$tmp/set/$name" ;;
        *) echo "ldls-stage-gpu: unsupported module file $path" >&2; exit 1 ;;
    esac
    ordered=${ordered:+$ordered,}$name
done < "$tmp/dependencies"

module=$(printf '%s\n' "$gpu" | tr _ -)
if [ ! -f "$tmp/set/drm.ko" ] ||
   { [ ! -f "$tmp/set/$module.ko" ] && [ ! -f "$tmp/set/$gpu.ko" ]; }; then
    echo "ldls-stage-gpu: the driver and DRM core must be loadable modules" >&2
    exit 1
fi

cp "$btf" "$tmp/set/btf"
printf '%s\n' "$ordered" > "$tmp/set/modules.list"
dest="$out/$release-$gpu"
mkdir -p "$dest"
for file in "$tmp/set/"*.ko "$tmp/set/btf"; do
    mv "$file" "$dest/"
done
mv "$tmp/set/modules.list" "$dest/"
printf 'ldls-stage-gpu: %s\n' "$dest"
