---
name: schos-wayland-kms
description: 2026-11-23 /dev/dri/card0 (simpledrm-like KMS) + sway/foot run in QEMU; make kms-check; the fixes Wayland needed (sparse memfd, /dev/shm, pty EFAULT, FIONREAD, input clock)
metadata:
  type: project
---

**2026-11-23 (uncommitted):** kernel/dev/drm.c gives /dev/dri/card0 (226:0, "simpledrm", legacy KMS,
dumb buffers = memfd segments, emulated cursor plane, 60 Hz paced flip events, CREATE_LEASE for
wlroots' allocator). sway 1.12 + foot (added to ports/alpine/world with libdrm-tests) run with
WLR_RENDERER=pixman, LIBSEAT_BACKEND=seatd. Test: `make iso && make kms-check`
(tools/python/kms_run.py: modetest, then sway typed into via QMP send-key; screendumps in
build/kms-check). Doc: docs/architecture/drm.md.

Fixes it forced (all mine): memfds sparse (shm_page_make + shm_fault in vm_fault; NSHM 256,
1 GB/segment, 2-level page tables); /dev/shm -> /tmp symlink made by schinit; pty read/write used
copy_*_user on the kernel bounce page => every terminal write was EFAULT (uncommitted file.c
bounce change caused it); FIONREAD on sockets (sock_inq); evdev timestamps from monotonic().
libdrm needs /sys/dev/char/226:0/device/drm (card0 `device` link + PCI `drm/` marker in sysfs).
Debug trick: `echo sway > /proc/strace` + a watchdog script, because sway's VT takeover cuts
serial input. tools/posix/alpine-lock.sh now skips minirootfs packages (stale dist copies failed it).
Next: per-file DRM contexts, atomic API, Xwayland/swaybg packages, LDLS-served /dev/dri.
