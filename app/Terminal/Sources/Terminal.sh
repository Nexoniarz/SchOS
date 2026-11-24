#!/bin/sh
# Terminal: a window with your shell in it, in your home folder.
#
#   open -a Terminal            a new window
#   open script.command         runs the script in one, as macOS's Terminal does
#   open -a Terminal folder     a window whose shell starts in that folder
#
# It is xterm, which is what SchOS's desktop has; the bundle is how the rest of
# the system finds it, names it and shows its icon.
if [ -z "$DISPLAY" ] && [ -z "$WAYLAND_DISPLAY" ]; then
    echo "Terminal opens a window, and this session has no graphical desktop." >&2
    exit 1
fi
cd "$HOME" 2>/dev/null || cd /

# Icyus Dark, the terminal theme of the design system: the console's deep
# blue-black ground, Icyus's text, the ice accent for the cursor and the same
# sixteen colours as the console (kernel/dev/vt.c), JetBrains Mono as the face.
pal=""
i=0
for c in 132C37 E5606E 4CC38A E8B65A 5A9FD4 B48EDB 81C1E0 C2D8E3 \
         4E6B79 F2848F 6FDDA6 F3CD7E 86BDF0 CDAFF0 AEE8FF EFF7FB; do
    pal="$pal -xrm *color$i:#$c"
    i=$((i + 1))
done
look="-bg #07131A -fg #DCE9F0 -cr #81C1E0 -bc -fa JetBrainsMono:pixelsize=13 -b 10 +sb $pal"
# A folder: a shell in it -- Files' "Open in Terminal", or `open -a Terminal dir`.
if [ $# -gt 0 ] && [ -d "$1" ]; then
    cd "$1" || exit 1
    shift
    exec xterm -name Terminal $look -title "$(basename "$PWD")" "$@"
fi
if [ $# -gt 0 ] && [ -f "$1" ]; then
    script=$1
    shift
    exec xterm -name Terminal $look -title "$(basename "$script")" -hold -e /bin/sh "$script" "$@"
fi
# -name: the window's instance name, which Window Maker matches to give it
# the bundle's icon (SchOSWindowClass in Info.plist; lsregister writes it).
exec xterm -name Terminal $look -title Terminal "$@"
