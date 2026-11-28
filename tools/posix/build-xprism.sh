#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build an x86-64 musl payload in an Alpine root, including both driver modules.
set -eu

[ "$#" -eq 7 ] || {
    echo "usage: $0 APK_STATIC MINIROOTFS SOURCES BUILD_LOCK APK_CACHE OUTPUT JOBS" >&2
    exit 2
}
apk=$1 mini=$2 sources=$3 lock=$4 apk_cache=$5 output=$6 jobs=$7
outdir=$(dirname "$output")
mkdir -p "$outdir/sources"
work=$(mktemp -d "$outdir/work.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

case "$(uname -s):$(uname -m)" in
    Linux:x86_64) ;;
    *) echo "XPrism requires an x86-64 Linux build host or an existing XPRISM_PAYLOAD" >&2; exit 1 ;;
esac
command -v bwrap >/dev/null 2>&1 || {
    echo "XPrism requires bubblewrap to build in Alpine" >&2
    exit 1
}

while read -r name repo revision sha256; do
    case "$name" in ''|'#'*) continue ;; esac
    archive="$outdir/sources/$name-$revision.tar.gz"
    if [ ! -f "$archive" ]; then
        curl -fsSL "https://codeload.github.com/$repo/tar.gz/$revision" -o "$work/source.tar.gz"
        sh tools/posix/sha256check.sh "$sha256" "$work/source.tar.gz"
        mv "$work/source.tar.gz" "$archive"
    else
        sh tools/posix/sha256check.sh "$sha256" "$archive"
    fi
    mkdir "$work/$name"
    tar -xzf "$archive" --strip-components=1 -C "$work/$name"
done < "$sources"

mkdir "$work/alpine"
tar -xzf "$mini" -C "$work/alpine"
# Install only the build lock, using the mini root's Alpine signing keys.
set --
while read -r file sha256 repo; do
    case "$file" in ''|'#'*) continue ;; esac
    set -- "$@" "$apk_cache/$file"
done < "$lock"
"$apk" --root "$work/alpine" --repositories-file /dev/null \
    --no-network --no-scripts --no-chown --no-cache add "$@"

bwrap --bind "$work/alpine" / --dir /work \
    --bind "$work/xserver" /work/xserver --bind "$work/fbdev" /work/fbdev \
    --bind "$work/evdev" /work/evdev --dev /dev --proc /proc \
    --clearenv --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin --setenv HOME /tmp \
    --setenv JOBS "$jobs" --chdir /work /bin/sh -eu <<'BUILD'
meson setup obj xserver --prefix=/usr --sysconfdir=/etc --localstatedir=/var \
    --buildtype=release --wrap-mode=nodownload \
    -Dxorg=true -Dxvfb=false -Dtests=false -Ddocs=false -Ddevel-docs=false \
    -Dseatd_libseat=false -Dudev=true -Dudev_kms=false -Dsha1=libnettle \
    -Dxkb_dir=/usr/share/X11/xkb -Dxkb_output_dir=/var/lib/xkb \
    -Dfontrootdir=/usr/share/fonts -Dxns_listen=disabled
ninja -C obj -j "$JOBS"
export DESTDIR=/work/stage
meson install -C obj --no-rebuild --strip

# Both external modules use the SDK from this exact XPrism build.
cp -a stage/usr/include/. /usr/include/
cp stage/usr/lib/pkgconfig/*.pc /usr/lib/pkgconfig/
export ACLOCAL_PATH="$DESTDIR/usr/share/aclocal"
for module in fbdev evdev; do
    (
        cd "$module"
        autoreconf -fi
        ./configure --prefix=/usr
        make -j "$JOBS"
        make install-strip
    )
done

rm -rf stage/usr/include stage/usr/lib/pkgconfig stage/usr/share/aclocal stage/usr/share/xorg-server
find stage/usr/lib -name '*.la' -delete
# The auto-add policy comes from SchOS's static evdev configuration.
rm -f stage/usr/share/X11/xorg.conf.d/10-evdev.conf
ln -s Xorg stage/usr/bin/XPrism
mkdir -p stage/usr/share/licenses/xprism
for module in xserver fbdev evdev; do
    cp "$module/COPYING" "stage/usr/share/licenses/xprism/$module"
done
BUILD

test -x "$work/alpine/work/stage/usr/bin/XPrism"
tar -czf "$work/payload.tar.gz" -C "$work/alpine/work/stage" .
mv "$work/payload.tar.gz" "$output"
