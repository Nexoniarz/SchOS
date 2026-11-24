---
name: schos-handoff-2026-11-17
description: State at the end of the Comet/rebrand session (2026-11-17) -- what is done but uncommitted, and what is still open
metadata:
  type: project
---

At the end of the 2026-11-16/17 session, a large body of work is **done, tested in QEMU, documented, and NOT committed** (about 88 paths). The owner wanted it finished before "the big commit"; next step is to commit it with `git add -A -- . ':!docs/Website/niveus'` (that directory is the owner's own uncommitted work and is never staged).

Done in that session:
- Block S rebrand, then (2026-11-17) the Comet look reverted to Niveus with a skeuomorphic Block S ([[schos-comet-identity]]); routing, startx/tty7, defaults/ and the rest below are unaffected.
- defaults/ tree: wallpaper defaults for GNOME/MATE/Cinnamon/Plasma/Xfce/LXQt/LXDE/sway/Hyprland/any xinit WM, fastfetch, fgconsole.
- startx runs X on tty7 (no login there) and switches to it; quitting X repaints the terminal; getty asks for the name itself (no "Login timed out"); /proc/cmdline; udevd logs to /var/log/udevd.log (schinit creates log files); /sys/class/tty/tty0/active.
- IPv4 routing table: kernel/net/route.c, /proc/net/route, RTM_*ROUTE, SIOCADDRT/DELRT, SIOCGIFINDEX/NAME, ENETUNREACH.

Still open: LDLS kernel-window decision (owner's call; recommendation was delete), bundles plan steps 5-7 (1-4 done, [[schos-bundles]]), CR0.WP / copy-function conversion, laptop EC SCI queries, Epiphany crash, upstreaming the Finch importer fix, settings app (owner said later). Pushing to pandor needs a Gitea SSH key or token ([[nexoniarz-sharing-preference]]).
