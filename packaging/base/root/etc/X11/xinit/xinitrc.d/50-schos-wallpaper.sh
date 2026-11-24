#!/bin/sh
# SchOS: the Graphite wallpaper behind any window manager that does not draw its
# own -- i3, Openbox, Fluxbox, dwm and the rest -- when X is started through
# xinit's stock xinitrc, which runs everything in this directory. A desktop
# that sets its own (Window Maker, Xfce, GNOME, Plasma) paints over it.
W=/usr/share/backgrounds/schos/default.jpg
if command -v feh >/dev/null 2>&1; then
    feh --no-fehbg --bg-fill "$W"
elif command -v wmsetbg >/dev/null 2>&1; then
    wmsetbg -s -S "$W"
elif command -v xsetroot >/dev/null 2>&1; then
    xsetroot -solid black
fi
