#!/bin/sh
# Build the apk-managed root: Alpine's minirootfs, with SchOS installed into
# it as an apk package.
#
#   tools/posix/mkaroot.sh SYSROOT OUTDIR APK_STATIC MINIROOTFS KEYDIR VERSION \
#                          LOCK ALPINEDIR
#
# SYSROOT     the staged schos-base payload (normally packaging/staging/)
# OUTDIR      gets root/ (the tree for mkschfs) and repo/ (the SchOS repository)
# APK_STATIC  Alpine's static apk, from ports/alpine
# MINIROOTFS  Alpine's minirootfs tarball, from ports/alpine
# KEYDIR      where the repository signing key lives; made on first use
# VERSION     schos-base's apk version, e.g. 0.1_git20261024-r0
# LOCK        ports/alpine/world.lock: the Alpine packages to install
# ALPINEDIR   where those are, already fetched and checked (dist/alpine)
#
# What comes out is a root apk can manage: `apk add` installs anything from
# Alpine, and `apk upgrade` updates SchOS from its own repository, which is
# copied into the root at /var/lib/schos/repo and listed after Alpine's.
#
# schos-base is the sysroot less what Alpine's own packages own. Those are:
#
#   /bin/sh            busybox-binsh. Alpine's package scripts are written for
#                      ash; mksh stays, as /bin/mksh, and schinit's recovery
#                      shell looks for it first because it is static.
#   /lib/ld-musl-*     musl. Every SchOS program is static and does not use it.
#   /etc/passwd, /etc/group
#                      alpine-baselayout-data. Root's shell becomes zsh below,
#                      the one edit SchOS makes to them.
#   /etc/profile       alpine-baselayout-data. SchOS's goes to profile.d.
#
# /etc/os-release and /etc/motd are SchOS's and taken over with `replaces`.
# Alpine's programs replace SchOS's where both have one:
#
#   zsh                Alpine's, from world. SchOS keeps its zshrc and zshenv,
#                      taken over with `replaces`.
#   pci.ids, usb.ids   Alpine's hwdata-pci and hwdata-usb, from world; Xorg
#                      depends on hwdata-pci and two owners of one file is an
#                      error apk will not install past.
#   busybox's commands cat, sed, find and the rest: Alpine's package scripts
#                      are written against busybox's, and toybox's same-named
#                      links are left out. toybox keeps what busybox lacks.
#
# Runs as an ordinary user. apk's scripts need a chroot, so the install runs
# with --no-scripts and this script makes the one change schos-base's
# post-install would; on a running SchOS the script itself runs.

set -eu

[ $# -eq 8 ] || { echo "usage: $0 SYSROOT OUTDIR APK_STATIC MINIROOTFS KEYDIR VERSION LOCK ALPINEDIR" >&2; exit 2; }
abs() { case "$1" in /*) echo "$1" ;; *) echo "$(pwd)/$1" ;; esac; }
SYSROOT=$(abs "$1"); OUT=$(abs "$2"); APK=$(abs "$3")
MINI=$(abs "$4"); KEYDIR=$(abs "$5"); VERSION=$6
LOCK=$(abs "$7"); ADIR=$(abs "$8")

KEY=$KEYDIR/schos-local.rsa
ROOT=$OUT/root
REPO=$OUT/repo/x86_64
PKG=$OUT/pkg

# --- the signing key ----------------------------------------------------------
#
# One per build tree, never committed: whoever builds SchOS signs their own
# packages, and the root they build trusts exactly that key besides Alpine's.
if [ ! -f "$KEY" ]; then
    mkdir -p "$KEYDIR"
    openssl genrsa -out "$KEY" 2048 2>/dev/null
    openssl rsa -in "$KEY" -pubout -out "$KEY.pub" 2>/dev/null
    echo "mkaroot: made repository key $KEY"
fi

rm -rf "$OUT"
mkdir -p "$ROOT" "$REPO" "$PKG/root"
# First, because what busybox provides is read from it.
tar -xzf "$MINI" -C "$ROOT"

# --- schos-base ---------------------------------------------------------------

cp -a "$SYSROOT/." "$PKG/root/"
P=$PKG/root
mv "$P/bin/sh" "$P/bin/mksh"
rm -f "$P"/lib/ld-musl-*.so.1 "$P/etc/passwd" "$P/etc/group"
rm -rf "$P/bin/zsh" "$P/bin/zsh-5.9" "$P/bin/zsh.old" "$P/usr/share/zsh"
# pci.ids and usb.ids are Alpine's hwdata-pci and hwdata-usb, in world.
rm -rf "$P/usr/share/hwdata"

# Every busybox link in the minirootfs, out of the package.
(cd "$ROOT" && find bin sbin usr/bin usr/sbin -type l) | while read -r l; do
    case "$(readlink "$ROOT/$l")" in
        */busybox) rm -f "$P/$l" ;;
    esac
done

# su and passwd are SchOS's own and run setuid root (cmd/su, cmd/passwd): the
# busybox ones are not setuid here, and a setuid toybox is one binary under
# every name. passwd goes where PATH finds it before busybox's link.
mkdir -p "$P/usr/bin"
cp "$SYSROOT/bin/su" "$P/bin/su"
cp "$SYSROOT/bin/passwd" "$P/usr/bin/passwd"
rm -f "$P/bin/passwd"
chmod 4755 "$P/bin/su" "$P/usr/bin/passwd"

# udev's device permissions for the kernel's own nodes.
mkdir -p "$P/etc/udev/rules.d"
mv "$P/etc/udev-schos.rules" "$P/etc/udev/rules.d/90-schos.rules"

# SchOS's profile without the three lines Alpine's already sets, and sets
# better: PATH with sbin, HOME from passwd, TERM from the console job -- and
# without its loop over profile.d, which Alpine's /etc/profile runs already.
# Kept, that loop is in profile.d itself: schos.sh sources schos.sh, and the
# shell recurses until its stack runs out (zsh at login: a fault, no prompt).
mkdir -p "$P/etc/profile.d"
grep -v '^export \(PATH\|HOME\|TERM\)=' "$P/etc/profile" |
    sed '/^for _p in \/etc\/profile.d\//,/^unset _p/d' > "$P/etc/profile.d/schos.sh"
rm -f "$P/etc/profile"

# How startx starts the X server for root, on tty7. (It used to add
# -dumbSched, Xorg's switch for reading input on the main loop, because when SchOS
# had no threads the server crashed on its way out the first time a client
# disconnected, in pthread_join on a thread that was never made. SchOS has threads
# now; X was run without the switch under QEMU -- clients connecting and
# disconnecting, an xterm starting and exiting -- and it stays up.) The file is
# root's own rather than /etc/X11/xinit/xserverrc, which belongs to the xinit
# package.
mkdir -p "$P/root"
cat > "$P/root/.xserverrc" <<'XEOF'
#!/bin/sh
# X runs on tty7, which has no login on it for exactly this. Xorg switches
# the screen there when it starts and back to the terminal startx was typed on
# when it exits, so startx takes you to the desktop wherever you ran it from:
# a VT, a pty in an xterm, or the serial line. (It used to run X on the VT
# startx was started from, which left a desktop nobody could reach when that
# was not a VT -- every other VT has a login, so Xorg found none free.)
exec /usr/bin/X -nolisten tcp vt7 "$@"
XEOF

# What startx runs inside it: Window Maker, which world installs. Without this
# xinit falls back to twm and an xterm, neither of which is in the image.
cat > "$P/root/.xinitrc" <<'XEOF'
#!/bin/sh
# Window Maker keeps its settings in ~/Library/WindowMaker, not ~/GNUstep: one
# folder in Library like any application's (docs/plan/nextstep.md). Set before
# lsregister, whose wdwrite writes there too.
export WMAKER_USER_ROOT="$HOME/Library/WindowMaker"
# No GL driver: GTK and WebKit draw in software, or their windows stay black.
export GSK_RENDERER=cairo WEBKIT_DISABLE_COMPOSITING_MODE=1 WEBKIT_DISABLE_DMABUF_RENDERER=1
# Tell the desktop about the application bundles first: menus, desktop entries
# and window icons (docs/architecture/bundles.md).
lsregister
# A session bus for everything the desktop starts: GTK applications register
# on it, and Epiphany will not open a window without one.
if command -v dbus-run-session >/dev/null 2>&1; then
    exec dbus-run-session -- wmaker
fi
exec wmaker
XEOF
mkdir -p "$P/etc/skel"
cp "$P/root/.xinitrc" "$P/etc/skel/.xinitrc"

# Window Maker in Icyus (docs/Website/icyus), the boot manager's palette
# (boot/common/ui.c) and IcyusKit's (lib/IcyusKit): the Graphite wallpaper
# (packaging/base/README.md lists other desktop's), title bars as slate keys
# lit from above, the focused one a step brighter, menus with the same title
# over a solid slate body, and the one loud thing -- the menu selection -- in
# the ice SCH_ACCENT with dark text cut into it, as a
# selected key is in the boot manager. Instrument Sans throughout. Only the keys
# that differ from /etc/WindowMaker/WindowMaker: Window Maker merges this domain
# over the global one, so everything else keeps its default. Root's own copy,
# and /etc/skel's for anyone added later.
#
# The settings live in ~/Library/WindowMaker (WMAKER_USER_ROOT, set by
# .xinitrc and /etc/zsh/zshenv), so a home has no ~/GNUstep. Window Maker's own
# search paths name ~/GNUstep, so the ones that matter are restated below.
for home in "$P/root" "$P/etc/skel"; do
mkdir -p "$home/Library/WindowMaker/Defaults"
cat > "$home/Library/WindowMaker/Defaults/WindowMaker" <<'WEOF'
{
  WorkspaceBack = (spixmap, "/usr/share/backgrounds/schos/default.jpg", "#091d25");
  WindowPlacement = smart;
  PixmapPath = ("~/Library/WindowMaker/Library/WindowMaker/Pixmaps", "~/Library/WindowMaker/Library/WindowMaker/Backgrounds", "~/Library/WindowMaker/Library/WindowMaker/CachedPixmaps", "/usr/share/WindowMaker/Pixmaps", "/usr/share/WindowMaker/Backgrounds", "/usr/share/pixmaps");
  IconPath = ("~/Library/Icons", "~/Library/WindowMaker/Library/WindowMaker/Pixmaps", "~/Library/WindowMaker/Library/WindowMaker/CachedPixmaps", "/usr/share/WindowMaker/Icons", "/usr/share/WindowMaker/Pixmaps", "/usr/share/pixmaps");
  WorkspaceMapBack = (vgradient, "#0d2530", "#040b0f");
  WidgetColor = (solid, "#1c3947");
  IconBack = (dgradient, "#1f3f4e", "#0d242e");
  IconTitleBack = "#132c37";
  IconTitleColor = "#eff7fb";
  ClipTitleColor = "#eff7fb";
  CClipTitleColor = "#8ba7b6";

  FTitleBack = (vgradient, "#21434f", "#163441");
  FTitleColor = "#eff7fb";
  PTitleBack = (vgradient, "#183543", "#132c37");
  PTitleColor = "#c2d8e3";
  UTitleBack = (vgradient, "#132c37", "#0d242e");
  UTitleColor = "#8ba7b6";
  ResizebarBack = (vgradient, "#163441", "#0d242e");
  FrameBorderColor = "#030a0e";
  FrameFocusedBorderColor = "#030a0e";
  FrameSelectedBorderColor = "#81c1e0";

  MenuStyle = normal;
  MenuTitleBack = (vgradient, "#21434f", "#163441");
  MenuTitleColor = "#eff7fb";
  MenuTextBack = (solid, "#132c37");
  MenuTextColor = "#eff7fb";
  MenuDisabledColor = "#5e7886";
  HighlightColor = "#81c1e0";
  HighlightTextColor = "#04131b";

  TitleJustify = center;
  WindowTitleFont = "Instrument Sans:semibold:pixelsize=13";
  MenuTitleFont = "Instrument Sans:semibold:pixelsize=13";
  MenuTextFont = "Instrument Sans:medium:pixelsize=13";
  IconTitleFont = "Instrument Sans:pixelsize=9";
  ClipTitleFont = "Instrument Sans:semibold:pixelsize=10";
  LargeDisplayFont = "Instrument Sans:pixelsize=24";
}
WEOF

# The root menu: the bundles first, Window Maker's own after. "Applications"
# is a pipe that lsregister answers each time the menu opens, so whatever is
# in the three domains is in it -- installed a second ago or not.
cat > "$home/Library/WindowMaker/Defaults/WMRootMenu" <<'WEOF'
("SchOS",
 ("About This Machine", SHEXEC, "open -a AboutThisMachine"),
 ("Applications", OPEN_PLMENU, "|| lsregister -menu"),
 ("Files", SHEXEC, "open -a Files"),
 ("Terminal", SHEXEC, "open -a Terminal"),
 ("Run...", SHEXEC, "%a(Run,Type command to run:)"),
 ("Workspaces", WORKSPACE_MENU),
 ("Window Maker",
  ("Preferences", SHEXEC, "open -a WPrefs"),
  ("Appearance", OPEN_MENU, "appearance.menu"),
  ("Restart", RESTART)
 ),
 ("Log Out", EXIT)
)
WEOF

# The dock: Window Maker's preferences where Window Maker puts them, then
# Terminal and Files, started through open like everything else. Their names
# are the windows' instance.Class, which is how a running one finds its tile.
cat > "$home/Library/WindowMaker/Defaults/WMState" <<'WEOF'
{
  Dock = {
    Applications = (
      { Command = "/usr/bin/WPrefs"; Name = Logo.WMDock; AutoLaunch = No; Forced = No; Position = "0,0"; Lock = Yes; },
      { Command = "open -a Terminal"; Name = Terminal.XTerm; AutoLaunch = No; Forced = No; Position = "0,1"; Lock = Yes; },
      { Command = "open -a Files"; Name = Files.Files; AutoLaunch = No; Forced = No; Position = "0,2"; Lock = Yes; }
    );
    Position = "-64,0";
    Lowered = No;
  };
}
WEOF
done

# Root's home gets what a new user's would: the per-desktop wallpaper files in
# /etc/skel/.config from schos-base, so Xfce, LXQt and the rest start on
# the SchOS wallpaper for root as well.
if [ -d "$P/etc/skel/.config" ]; then
    mkdir -p "$P/root/.config"
    cp -a "$P/etc/skel/.config/." "$P/root/.config/"
fi

# SchOS sends every keyboard and pointer through two persistent evdev nodes.
# Open them at X startup so input works even before udev's coldplug finishes.
# USB hotplug updates the kernel's sources for these same nodes.
mkdir -p "$P/etc/X11/xorg.conf.d"
cat > "$P/etc/X11/xorg.conf.d/10-schos.conf" <<'XEOF'
Section "ServerFlags"
    Option "AutoAddDevices" "false"
    # Ctrl+Alt+Backspace ends X.
    Option "DontZap" "false"
EndSection

Section "InputDevice"
    Identifier "SchOS keyboard"
    Driver "evdev"
    Option "Device" "/dev/input/event0"
    Option "XkbRules" "evdev"
    Option "XkbOptions" "terminate:ctrl_alt_bksp"
EndSection

Section "InputDevice"
    Identifier "SchOS pointer"
    Driver "evdev"
    Option "Device" "/dev/input/event1"
EndSection

Section "Device"
    Identifier "fb"
    Driver "fbdev"
EndSection

Section "Screen"
    Identifier "screen"
    Device "fb"
EndSection

Section "ServerLayout"
    Identifier "schos"
    Screen "screen"
    InputDevice "SchOS keyboard" "CoreKeyboard"
    InputDevice "SchOS pointer" "CorePointer"
EndSection
XEOF

# Who may start X. The wrapper's default is "console users", decided by whether
# a standard descriptor is a Linux VT, which xinit's server child does not
# keep. SchOS has one seat, and /dev's group permissions (video, input, tty)
# are what actually guard the hardware, so anyone who can open them may run X.
cat > "$P/etc/X11/Xwrapper.config" <<'XEOF'
allowed_users=anybody
needs_root_rights=no
XEOF

# bwrap, without the sandbox. glycin -- which loads every image gdk-pixbuf is
# asked for, so every GTK icon -- runs its loaders under bubblewrap and has no
# other way to start them. Real bwrap needs user and mount namespaces, which
# SchOS does not have. This takes the same arguments, keeps what they say
# about the environment and the directory, and runs the program as it is:
# no isolation at all, and it says so in its name. It replaces bubblewrap's own
# /usr/bin/bwrap, which glycin depends on and which cannot run here.
mkdir -p "$P/usr/bin"
cat > "$P/usr/bin/bwrap" <<'BEOF'
#!/bin/sh
# SchOS: bubblewrap's command line, with no sandbox behind it. SchOS has no
# namespaces; what the options say about the environment and the working
# directory is honoured, and everything about isolation is ignored.
clear= envs=
# A word quoted for eval, so values with spaces and quotes survive.
q() { printf "'%s'" "$(printf %s "$1" | sed "s/'/'\\\\''/g")"; }
while [ $# -gt 0 ]; do
    case "$1" in
    --clearenv) clear=1; shift ;;
    --setenv) envs="$envs $(q "$2=$3")"; shift 3 ;;
    --unsetenv) unset "$2"; shift 2 ;;
    --chdir) cd "$2" || exit 1; shift 2 ;;
    --bind|--bind-try|--ro-bind|--ro-bind-try|--dev-bind|--dev-bind-try|\
    --symlink|--bind-data|--ro-bind-data|--file|--chmod) shift 3 ;;
    --dev|--proc|--tmpfs|--dir|--mqueue|--remount-ro|--seccomp|--add-seccomp-fd|\
    --uid|--gid|--hostname|--cap-add|--cap-drop|--lock-file|--sync-fd|\
    --info-fd|--json-status-fd|--block-fd|--userns-block-fd|--perms|--size|\
    --argv0|--exec-label|--file-label|--userns|--userns2|--pidns) shift 2 ;;
    --unshare-*|--share-net|--die-with-parent|--new-session|--as-pid-1|\
    --disable-userns|--assert-userns-disabled) shift ;;
    --bind-fd|--ro-bind-fd) shift 3 ;;
    # More arguments, NUL-separated, from a descriptor: WebKit starts its
    # D-Bus proxy this way. They go in front of what is left, as bwrap does.
    --args)
        fd=$2; shift 2
        rest=; for a in "$@"; do rest="$rest $(q "$a")"; done
        more=
        while IFS= read -r a; do more="$more $(q "$a")"; done <<ARGS
$(tr '\000' '\n' <&"$fd")
ARGS
        eval "set -- $more $rest" ;;
    --) shift; break ;;
    -*) echo "bwrap: $1: not understood (SchOS runs bwrap without a sandbox)" >&2
        exit 1 ;;
    *) break ;;
    esac
done
[ $# -gt 0 ] || { echo "bwrap: no command" >&2; exit 1; }
if [ -n "$clear" ]; then eval "exec env -i PATH=\"\$PATH\" $envs \"\$@\""; fi
[ -n "$envs" ] && eval "exec env $envs \"\$@\""
exec "$@"
BEOF
chmod 755 "$P/usr/bin/bwrap"

# ALSA's default device, through the OSS plugin to /dev/dsp. The plug in front
# converts whatever a program plays to what every SchOS audio driver accepts:
# 16-bit stereo at 48 kHz (AC'97 without variable rate plays nothing else, and
# the plugin refuses a rate the device rounds by more than 1%).
mkdir -p "$P/etc"
cat > "$P/etc/asound.conf" <<'AEOF'
# SchOS: ALSA plays through OSS's /dev/dsp (kernel/dev/audio.c).
pcm.!default {
    type plug
    slave {
        pcm "dsp"
        format S16_LE
        channels 2
        rate 48000
    }
}
pcm.dsp {
    type oss
    device /dev/dsp
}
ctl.!default {
    type hw
    card 0
}
AEOF

# Mount points and runtime directories are alpine-baselayout's; an empty
# directory here only duplicates it.
for d in dev proc sys run tmp srv; do
    rmdir "$P/$d" 2>/dev/null || true
done

# Root's home is /Users/root, like everyone's (docs/plan/nextstep.md), and
# /root a link to it, made in the root below. What was written for root above
# moves there, so schos-base owns it at its real path.
if [ -d "$P/root" ]; then
    mkdir -p "$P/Users"
    mv "$P/root" "$P/Users/root"
fi

cat > "$PKG/post-install" <<'EOF'
#!/bin/sh
# Root's home is /Users/root; /root is a link to it. Alpine's passwd says /root.
sed -i 's|^\(root:[^:]*:0:0:[^:]*:\)/root:|\1/Users/root:|' /etc/passwd
# Root logs in to zsh, as on every SchOS; Alpine's passwd says /bin/sh.
sed -i 's|^\(root:[^:]*:0:0:[^:]*:[^:]*:\)/bin/sh$|\1/bin/zsh|' /etc/passwd
for s in /bin/zsh /bin/mksh; do
    grep -qx "$s" /etc/shells 2>/dev/null || echo "$s" >> /etc/shells
done
# The machine's own name, which Alpine's hosts leaves out. Without it xauth
# cannot resolve "schos:0", and startx says "bad display name" four times.
grep -qw schos /etc/hosts || printf '127.0.1.1\tschos\n' >> /etc/hosts
# The name the hostname job sets at boot (etc/schinit/hostname.job). Alpine's
# says localhost; only that default is replaced, never a name someone chose.
[ "$(cat /etc/hostname 2>/dev/null)" = localhost ] && echo schos > /etc/hostname
exit 0
EOF
cp "$PKG/post-install" "$PKG/post-upgrade"

# A package that adds or removes a program in /usr/share/applications changes
# what is in /Applications/Linux: lsregister makes a bundle for each program
# and takes away those whose package went (docs/architecture/bundles.md).
cat > "$PKG/trigger" <<'EOF'
#!/bin/sh
[ -x /bin/lsregister ] && /bin/lsregister -linux >/dev/null 2>&1
exit 0
EOF

"$APK" mkpkg \
    --info name:schos-base \
    --info "version:$VERSION" \
    --info arch:x86_64 \
    --info "description:SchOS: init, console, tools and configuration" \
    --info license:GPL-2.0-or-later \
    --info url:https://github.com/Nexoniarz/SchOS \
    --info origin:schos-base \
    --info "depends:alpine-baselayout busybox musl apk-tools zsh" \
    --info "replaces:alpine-release alpine-baselayout zsh bubblewrap busybox" \
    --files "$P" \
    --script "post-install:$PKG/post-install" \
    --script "post-upgrade:$PKG/post-upgrade" \
    --script "trigger:$PKG/trigger" \
    --trigger /usr/share/applications \
    --sign-key "$KEY" \
    --output "$REPO/schos-base-$VERSION.apk"

"$APK" --keys-dir "$KEYDIR" mkndx --sign-key "$KEY" \
    --output "$REPO/APKINDEX.tar.gz" "$REPO"/*.apk

# --- the root -----------------------------------------------------------------

cp "$KEY.pub" "$ROOT/etc/apk/keys/"

# world.lock's packages, by file: no index and no network. apk still checks
# each one's signature against Alpine's keys in the root.
FILES=$(grep -v '^#' "$LOCK" | while read -r f sum repo; do echo "$ADIR/$f"; done)
# shellcheck disable=SC2086
"$APK" --root "$ROOT" --repositories-file /dev/null --repository "$OUT/repo" \
    --no-network --no-scripts --no-chown --no-cache add $FILES schos-base

# What world asked for, by name rather than by file, so a later `apk upgrade`
# on the running system follows Alpine rather than these exact versions.
sed 's/#.*//' "$(dirname "$LOCK")/world" | tr -s ' \t' '\n' | grep . |
    while read -r w; do grep -qx "$w" "$ROOT/etc/apk/world" || echo "$w" >> "$ROOT/etc/apk/world"; done
# Installing by file pins each one to its exact checksum ("zsh><Q1..."); none
# of them should stay pinned, and the dependencies among them need no entry.
sed -i '/></d' "$ROOT/etc/apk/world"

# The post-install above, done by hand because --no-scripts skipped it.
ROOT_PI=$ROOT sh -c '
    sed -i "s|^\(root:[^:]*:0:0:[^:]*:\)/root:|\1/Users/root:|" "$ROOT_PI/etc/passwd"
    sed -i "s|^\(root:[^:]*:0:0:[^:]*:[^:]*:\)/bin/sh$|\1/bin/zsh|" "$ROOT_PI/etc/passwd"
    for s in /bin/zsh /bin/mksh; do
        grep -qx "$s" "$ROOT_PI/etc/shells" 2>/dev/null || echo "$s" >> "$ROOT_PI/etc/shells"
    done
    grep -qw schos "$ROOT_PI/etc/hosts" || printf "127.0.1.1\tschos\n" >> "$ROOT_PI/etc/hosts"
    [ "$(cat "$ROOT_PI/etc/hostname" 2>/dev/null)" = localhost ] && echo schos > "$ROOT_PI/etc/hostname"; true'

# The triggers --no-scripts skipped, and they are not optional: they build the
# caches half the desktop reads. Without shared-mime-info's, GLib cannot tell a
# PNG from anything else, so gdk-pixbuf -- which hands images to glycin by MIME
# type -- refused every icon and NetSurf died on its first toolbar button.
# Likewise gdk-pixbuf's loader list, GLib's compiled schemas and GIO modules,
# GTK's input methods, the font caches and busybox's applet links.
#
# They run in the root as /, which is what bubblewrap is for: no chroot, so no
# root needed. apk names each script by the hex form of the checksum the
# triggers database keys in base64, and passes the paths it watches as
# arguments, globs expanded.
if command -v bwrap >/dev/null 2>&1; then
    TRIG=$(mktemp -d)
    tar -xzf "$ROOT/lib/apk/db/scripts.tar.gz" -C "$TRIG" --wildcards '*.trigger' 2>/dev/null || true
    mkdir -p "$ROOT/tmp"
    for t in "$TRIG"/*.trigger; do
        [ -e "$t" ] || continue
        hex=${t##*.X1}; hex=${hex%.trigger}
        q=Q1$(python3 -c 'import base64,sys; print(base64.b64encode(bytes.fromhex(sys.argv[1])).decode())' "$hex")
        paths=$(grep "^$q " "$ROOT/lib/apk/db/triggers" | cut -d' ' -f2-)
        cp "$t" "$ROOT/tmp/apk-trigger"
        # --clearenv: the host's environment is not the root's. A Nix shell
        # exports GDK_PIXBUF_MODULE_FILE, and the loader cache went there.
        bwrap --bind "$ROOT" / --dev /dev --proc /proc --clearenv \
              --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin --setenv HOME /root \
              /bin/sh -c 'a=; for g in '"$paths"'; do for p in $g; do [ -e "$p" ] && a="$a $p"; done; done
                          exec /bin/sh /tmp/apk-trigger $a' \
            || echo "mkaroot: trigger $(basename "$t") failed" >&2
        rm -f "$ROOT/tmp/apk-trigger"
    done
    rm -rf "$TRIG"
else
    echo "mkaroot: no bwrap -- triggers not run; image and MIME caches are missing" >&2
fi

# The shared scratch directories, world-writable and sticky as baselayout
# means them. apk running as an ordinary user on the build host lands them as
# 0755, and with the kernel reporting real modes that is what tmux and every
# other program checking /tmp would see.
chmod 1777 "$ROOT/tmp" "$ROOT/var/tmp"

# --- accounts -------------------------------------------------------------------
#
# Alpine's baselayout has root and the system accounts, with root's password
# locked. A live image needs a way in, so: root, with no password -- login lets
# root in without asking, and `passwd` sets one. That is the only account; an
# ordinary user is one `adduser` away, and the permission checks, su and doas
# are all still there for when there is one.
sed -i 's/^root:[^:]*:/root::/' "$ROOT/etc/shadow"
chmod 640 "$ROOT/etc/shadow"

# doas: members of wheel run anything, without being asked again. Nobody is in
# wheel yet. The file has to be root's and not writable by anyone else.
cat > "$ROOT/etc/doas.conf" <<'DEOF'
# doas: see doas.conf(5). Members of wheel run anything as anyone.
permit nopass :wheel
DEOF
chmod 644 "$ROOT/etc/doas.conf"

# zsh offers to write one on first login; /etc/zsh is where the settings are.
: > "$ROOT/Users/root/.zshrc"

# The setuid programs. Run as an ordinary user, apk may have dropped the bit,
# and nothing here should depend on whether it did.
for f in bin/su usr/bin/passwd usr/bin/doas; do
    [ -f "$ROOT/$f" ] && chmod 4755 "$ROOT/$f"
done

# --- the NeXT layout (docs/architecture/bundles.md) ---------------------------
#
# Unix underneath, NeXT on top: the FHS stays as Alpine laid it out, and the
# domains a person sees sit beside it. /System is schos-base's (the system
# domain, written by SchOS's own updates and nothing else); these are the local
# domain and the places people and disks go, made here because they belong to
# no package. Every lookup searches user, then local, then system.
#
# Only the folders themselves: what goes inside one (Library/Fonts,
# ApplicationSupport, a user's Applications) is made the first time something
# is put there. Every lookup takes a missing folder for an empty one, and a
# new system should not open on a tree of empty folders.
mkdir -p "$ROOT/Applications" "$ROOT/Library" "$ROOT/Users" "$ROOT/Volumes"

# The system's applications, shown where every other application is, as macOS
# shows them: /Applications/System is /System/Applications under a second
# name. They stay in /System, written only by SchOS's updates; lookups do not
# follow the link (lib/finch/bundle.fch), so nothing is listed twice.
ln -sfn ../System/Applications "$ROOT/Applications/System"

# The bundles for the Linux programs already installed, in /Applications/Linux
# (docs/architecture/bundles.md). schos-base's trigger ran above, but before
# /Applications existed; this is the same command now that it does.
if command -v bwrap >/dev/null 2>&1; then
    bwrap --bind "$ROOT" / --dev /dev --proc /proc --clearenv \
          --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin --setenv HOME /root \
          /bin/lsregister -linux \
        || echo "mkaroot: lsregister -linux failed" >&2
fi

# Home directories are /Users/<name>, and /home points there so every script
# that says /home still works. baselayout made /home a directory; whatever is
# in it moves across first. The base package's adduser wrapper is
# what makes /etc/passwd say /Users too.
if [ -d "$ROOT/home" ] && [ ! -L "$ROOT/home" ]; then
    for e in "$ROOT/home"/* "$ROOT/home"/.[!.]*; do
        [ -e "$e" ] && mv "$e" "$ROOT/Users/"
    done
    rmdir "$ROOT/home"
fi
ln -sfn Users "$ROOT/home"

# Mounted disks under /Volumes, with /media pointing there; baselayout's
# cdrom, floppy and usb mount points come along.
if [ -d "$ROOT/media" ] && [ ! -L "$ROOT/media" ]; then
    for e in "$ROOT/media"/*; do
        [ -e "$e" ] && mv "$e" "$ROOT/Volumes/"
    done
    rmdir "$ROOT/media"
fi
ln -sfn Volumes "$ROOT/media"

# Root's home is /Users/root (schos-base put its files there), and /root
# points at it. baselayout made /root a directory; anything in it moves first.
if [ -d "$ROOT/root" ] && [ ! -L "$ROOT/root" ]; then
    cp -a "$ROOT/root/." "$ROOT/Users/root/"
    rm -rf "$ROOT/root"
fi
ln -sfn Users/root "$ROOT/root"

# adduser with homes in /Users (packaging/base/root/usr/sbin/adduser). It cannot travel
# in schos-base: busybox's link is at that path, and every such path is taken
# out of the package above. So it replaces the link here, after the triggers
# that make the links; busybox's trigger leaves a file that is not a link alone.
install -m 755 "$SYSROOT/usr/sbin/adduser" "$ROOT/usr/sbin/adduser"


# Who owns what inside the image: everything is root's -- the build host's
# user means nothing here. The local domain is writable by wheel, as macOS's
# is by admin: installing an application for everyone is an administrator's
# job, not root's alone.
cat > "$OUT/owners" <<'OEOF'
/Users/root 0 0 0700
/tmp 0 0 1777
/var/tmp 0 0 1777
/Applications 0 10 0775
/Library 0 10 0775
/Users 0 0 0755
/Volumes 0 0 0755
OEOF

# The repository goes in too, so the installed system can reinstall and
# upgrade schos-base, and Alpine's are listed for everything else.
mkdir -p "$ROOT/var/lib/schos"
cp -a "$OUT/repo" "$ROOT/var/lib/schos/repo"
{
    cat "$ROOT/etc/apk/repositories"
    echo "/var/lib/schos/repo"
} > "$ROOT/etc/apk/repositories.new"
mv "$ROOT/etc/apk/repositories.new" "$ROOT/etc/apk/repositories"

echo "mkaroot: $ROOT ($(du -sh "$ROOT" | cut -f1)), schos-base $VERSION"
