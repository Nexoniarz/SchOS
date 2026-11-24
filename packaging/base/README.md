# schos-base files

`root/` mirrors the installed filesystem. For example, edit
`root/etc/schinit/` for boot jobs, and `root/srv/` for the default site. The built-in
application bundles are not here: each is a folder in `app/` (`app/README.md`).

`make sysroot-install` copies this tree into `packaging/staging/` and adds
the built programs and generated assets. The image build packages that
staging tree as `schos-base` and installs it into the Alpine root.

The desktop defaults point at the Icyus (ice) wallpapers in
`/usr/share/backgrounds/schos`. The build installs them from
`docs/branding/wallpapers` and links `default.jpg` to `graphite.jpg`.

```
  etc/xdg/fastfetch/config.jsonc   fastfetch: the Block S mark as text
  etc/sway/config.d/               sway (its stock config includes this dir)
  etc/X11/xinit/xinitrc.d/         any X window manager started by xinit's own
                                   xinitrc: feh, else wmsetbg, else black
  usr/share/glib-2.0/schemas/      GNOME, Budgie, MATE, Cinnamon: schema overrides,
                                   compiled when any of them is installed
  usr/share/plasma/.../updates/    KDE Plasma: a one-time update script per user
  usr/share/wallpapers/SchOS/      KDE's wallpaper picker
  usr/bin/fgconsole                which VT is on screen (kbd's tool, from sysfs)
  etc/skel/.config/                Xfce, LXQt, LXDE, Hyprland (hyprpaper): per-user
                                   files, copied into a new home; root gets them too
```

Window Maker's is in tools/posix/mkaroot.sh, with the rest of its theme.
