---
name: schfs-format-v2
description: SchFS format v2 (2026-11-21) replaced v1 outright; Linux-shaped inode, DIRINDEX readdir, SipHash seed, 64K xattrs; spec in docs/architecture/schfs-format.md; next is FUSE
metadata:
  type: project
---

On 2026-11-21 the owner had SchFS's on-disk format **replaced** by version 2 (no upgrade from v1: "useless to go up
if the whole OS is not really finished and nobody uses it"). Goal stated: finish SchFS polished enough to move to
Linux, and make SchOS's VFS keep "the same stuff that Linux uses for the disk", which also helps other formats.

Done and tested (schfs-check, 14/14 mutations caught, three QEMU boots + fsck clean):
- inode 160 B: ns times + btime, full st_mode (types = DT_*), 32-bit rdev, FS_*_FL flags; dirents twice
  (DIRENT by SipHash for lookup, DIRINDEX by stable index for readdir/d_off); per-volume hash_seed;
  xattrs 255/64K (value objects, flag 0x80000000); object_free drops attrs.
- VFS: timespec64 times, itouch() Linux time rules + relatime, iflags enforced (immutable/append),
  blockdev flag, statx, full xattr family (l*/f*/list) with namespace rules, FS_IOC_GET/SETFLAGS.
- Fixed on the way: unlinkat had no permission check, linkat skipped dir checks, stale inode cache after
  object_free, 64K xattr buffer on kernel stack.

Next (docs/plan/roadmap.md §6): FUSE in projects/schfs-linux compiled from kernel/fs/schfs, then fsx/xfstests;
repair/scrub; live snapshot command; mount fuzzer. Uncommitted as of this note. See [[schfs-phase3-writes]] and [[schfs-next-and-platform-roadmap]].

**2026-11-21, later:** limits lifted (ns wallclock_ns, listxattr 64K, POSIX ACLs in kernel/fs/acl.c); CRC slicing-by-8 +
verified-node table (vcache) made writes 14x faster. projects/schfs-linux now has schfs-fuse.c (low-level FUSE, block
cache, ACLs, chattr incl. FS_IOC_FSGETXATTR), mkfs.schfs, test/vm.nix + compare.sh (NixOS VM: ext4/btrfs/xfs/schfs,
semantics, fsx, fsstress, xfstests generic/quick, perf). Full xfstests run was started but not yet read; write
test/RESULTS.md from result/out/report.md. SchOS slow writes past 32 MB = QEMU IDE PIO, not SchFS.

**2026-11-22:** the "Next" items above are done; see [[schfs-finished]]. The format code now lives in `lib/schfs/`.
