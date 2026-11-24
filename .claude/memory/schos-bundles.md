---
name: schos-bundles
description: Application bundles (NeXT/macOS style) steps 1-4 built 2026-11-17 -- layout, open, plist reader, /System/Applications; how to test, and the traps
metadata:
  type: project
---

Bundles plan fully built by 2026-11-18 (plan file deleted 2026-11-21); spec is docs/architecture/bundles.md. Next: steps 5-7 (registry + .desktop/Window Maker bridge, bundle API for C/Finch, file manager).

- Layout made in tools/posix/mkaroot.sh after apk: /Applications /Library /Users /Volumes, /home -> Users, /media -> Volumes. /System comes from schos-base via sysroot (system/ tree, apps/ tree, wallpapers in /System/Library/DesktopPictures). `apk add` and `apk fix alpine-baselayout` verified to work with the links.
- `cmd/open` is Finch (open, bundle, plist modules; `make finch-test`). Reads XML, OpenStep and binary plists into json.Json.
- Trap: mkaroot strips every busybox-link path from schos-base, so /usr/sbin/adduser (wrapper giving /Users homes) is `install`ed into $ROOT after the triggers instead.
- Trap: the safety check blocks `rm -rf $(SYSROOT)/...` in the Makefile; the sysroot is persistent, so stale files must be removed by hand with explicit paths.
- Testing X from the serial console: once startx switches to tty7, serial input stops reaching the shell -- put startx, sleep and the commands on one line, then screendump via the QEMU monitor.

Related: [[schos-comet-identity]], [[schos-handoff-2026-11-17]].

**Steps 5-7 done the same day**: lsregister (Finch; WM pipe menu "|| lsregister -menu", .desktop in /usr/local/share/applications, WMWindowAttributes icons via wdwrite + AlwaysUserIcon), bundle API (include/schos/bundle.h header-only C, lib/finch/bundle.fch; BundleDemo.app in /usr/lib/schos/tests proves $ORIGIN Frameworks), Files.app (cmd/files, Xlib + uifont.h + ports/stb; X headers from ports/alpine/dev.lock into build/xdev, never the image). Finch modules live in lib/finch (FINCH_PATH).

**Demand-paged file mappings (2026-11-17)** fixed X failing to start: musl maps each library twice, Mesa+LLVM = 380 MB read eagerly took 30 s and xinit gave up (".xinitrc never ran" looked like a wmaker bug). struct vma has ip/foff; vm_fault reads only when ncli==0 and not holding the inode lock; fileread/filewrite call user_prefault first; trap handles kernel-mode faults on user addresses. Testing X: script it (startx & ... ; pkill Xorg) in the background -- serial input stops reaching the shell once X has the VT.
