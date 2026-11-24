---
name: schfs-finished
description: 2026-11-22 the owner asked for SchFS "finished, not left for later"; roadmap §6 work done — lib/schfs move, live snapshots, scrub, fsck --repair, mount fuzzer, FUSE statx/tmpfile/reflink; what is still open
metadata:
  type: project
---

On 2026-11-22 the owner said: finish SchFS, "don't give it up for later". Done that day (uncommitted):

- **Format code moved to `lib/schfs/`** (btree, space, vol, obj, objw, attr, maint + schfs_int.h). Only
  `kmount.c`/`vfs.c` stay in `kernel/fs/schfs/`. Kernel objects build as `build/lib/schfs/*.o` with kernel
  CFLAGS via a more specific rule than `$(BUILD)/lib/%.o` (userland glue). Host tools `#include "../lib/schfs/*.c"`.
- **`lib/schfs/maint.c`**: snapshots by name (`schfs_snap_take/remove/lookup/iterate`, max 64 =
  `SCHFS_SNAPS_MAX`), `schfs_vol_rederive` (rebuild the free map right after a commit — how a deleted
  snapshot's space comes back live), resumable `schfs_scrub_step` (state carried in the caller's struct).
- **ioctls in `include/uapi/schfs.h`** (magic 0xB5, Linux _IOC encoding so FUSE copies them): SNAP_CREATE/
  DELETE/LIST, SCRUB, INFO. SchOS: `sys_fs.c` `schfs_ioctl` → `schfs_ksnap_*`, `schfs_kscrub`, `schfs_kvolinfo`
  (`schfs_kinfo` was taken by /proc/schfs). `cmd/schfs/main.c` is one POSIX C program for both systems, built
  with musl via `MUSL_CMDS` (FINCH_CC flags); on Linux the Nix package installs it as `schfsctl`.
- **`schfs_fsck --repair`** = `tools/schfs_repair.c`, tiers: normal open → drop bad snapshots → salvage leaves
  into a new tree; then logical passes. `--check` runs the same code dry (writes go to an in-memory overlay),
  so check == what repair would fix. Exit 0/1/4. `make schfs-repair-test` (tools/schfs_damage.c, 11 cases).
- **`make schfs-fuzz`** (tools/schfs_fuzz.c): damages metadata AND re-seals all CRCs up to the uberblock,
  fork+alarm per image, ASan/UBSan, every 4th through fsck check+repair. Found and fixed: leaf item offsets
  overflowing (`node_sane` in `node_read`), child-pointer cycles (cursor steps must move strictly forward),
  2^64-block extents (`schfs_space_mark` clamps), misfiled records, exabyte sparse files in --check.
- **Kernel bug found by the stronger check:** the VFS created directories with nlink 1 (spec says 2 + subdirs);
  now 2, and unlink/unlinkat/rename-over set a removed directory to 0. Verified by driving SchOS over serial.
- **FUSE**: statx (birth time) needs libfuse ≥3.18 — `projects/schfs-linux/test/fuse3.nix` builds 3.18.2;
  `HAVE_STATX` guards it so 3.17 still builds. Added tmpfile, copy_file_range (whole-file → reflink), lseek
  SEEK_DATA/HOLE, `-o snapshot=NAME`, scrub reads the device bypassing the block cache.
  `ONLY=schfs nix-build test/vm.nix` runs SchFS alone.

**Still open, by decision rather than oversight:** compression, encryption and metadata redundancy (from the
2026-08-10 list in [[schfs-next-and-platform-roadmap]]) are new format features needing the owner's design
choices; compression in the kernel also wants the contiguous multi-page allocator (roadmap §7). xfstests now runs (mount helper execs the driver by path, -o nosubtype, xfstests-fuse-mkfs.patch): 538/556 generic/quick pass; the rest are dm/scsi_debug/FUSE-environment cases (projects/schfs-linux/test/RESULTS.md). log+shutdown groups and generic/347 are excluded (they freeze a FUSE mount). The owner found long VM runs frustrating — use XT_ONLY=1 ONLY=schfs XT_TESTS=... for slices. A Linux kernel
module waits on xfstests. Supersedes the "Next" line of [[schfs-format-v2]].
