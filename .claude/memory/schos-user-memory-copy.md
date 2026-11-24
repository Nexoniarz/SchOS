---
name: schos-user-memory-copy
description: 2026-11-22 roadmap §7 item 1 done — no kernel code writes through user pointers; copy routines only; EFAULT for read-only mappings; the eventfd/bounce trap; ChaCha20 RNG replaced LCGs
metadata:
  type: project
---

Done 2026-11-22 (uncommitted), in the owner's "kernel bugs first" order ([[schos-next-order]]):

- **`argptr()` and `user_ptr()` are gone.** Every syscall/ioctl builds results in kernel memory and uses
  `copy_to_user`/`copy_from_user`. `fileread`/`filewrite` now take an `addr_t` user address: regular files and memfds
  pass it to `readi/writei(user=1)`; **event descriptors (eventfd/timerfd/signalfd/inotify) pass it straight through
  because `ev_read`/`ev_write` already copy_to_user** — bouncing them through a kernel page made their copy refuse it,
  every eventfd read failed, a daemon spun and the IDE driver's timed waits failed ("FLUSH CACHE failed", "commit
  of volume 0 failed (-2)"). Found by bisecting file.c. Pipes, sockets, devices bounce through a page
  (`bounce_read` continues while `more_*()` says data is ready; major 1 "always more" only for minors 2,5,7,8,9 —
  the rest of major 1 is the console/ttys).
- **EFAULT for read-only memory**: `copyout()` checks `user_may_write()` (the mm's prot ranges) when writing the
  current process's own pgdir (exec's stack setup uses another pgdir, unaffected); socket receive paths precheck
  with `access_ok_write()`; regular-file reads precheck too (else readi turns the failure into a bare -1).
  `kernel_write_fixup()` remains only as a safety net. `cmd/shmtest` asserts the new behaviour.
- **RNG**: `/dev/urandom` and `getrandom()` were LCGs (getrandom seeded from a pointer+pid). Now ChaCha20 with fast
  key erasure, `random_bytes()` in kernel/dev/cdev.c, RFC 8439 vector checked.
- Verified by booting: shmtest, dd/pipes/cp+sha256, xready, startx (screendump shows Window Maker).
- Serial-driven tests: after `startx`, serial input goes to X's VT; check the desktop with a QEMU `screendump`.
