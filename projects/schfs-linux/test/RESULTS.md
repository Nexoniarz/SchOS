# SchFS on Linux: measured

`ONLY=schfs nix-build test/vm.nix`, 2026-11-22: NixOS VM, 4 cores, 4 GiB, kernel
6.18.63, SchFS through FUSE with libfuse 3.18.2. The full four-filesystem table
is what `nix-build test/vm.nix` prints; the earlier run below is the last one
that had all four, kept for the comparison.

The one `no`, reflink copy, is `cp --reflink=always`, which asks for `FICLONE`
-- an ioctl FUSE does not pass to a filesystem. Plain `cp` shares blocks through
`copy_file_range` instead.

## Semantics

| | schfs |
|---|---|
| nanosecond timestamps | yes |
| mtime moves on write | yes |
| ctime moves on chmod | yes |
| directory mtime moves on create | yes |
| birth time (statx) | yes |
| 255-byte name | yes |
| 256-byte name refused | yes |
| 3800-byte path | yes |
| hard links | yes |
| rename over a file | yes |
| rename a directory across parents | yes |
| rename, no-replace | yes |
| rename, exchange | yes |
| read after unlink while open | yes |
| sparse file (1 GiB hole) | yes |
| 4 TiB file size | yes |
| xattr | yes |
| 64 KiB xattr value | yes |
| 1000 xattrs on one file | yes |
| trusted.* xattr | yes |
| POSIX ACL stored | yes |
| POSIX ACL enforced | yes |
| chattr +i enforced | yes |
| chattr +a enforced | yes |
| fallocate | yes |
| FIFO and device nodes (20-bit minor) | yes |
| 4000-byte symlink target | yes |
| 10000 entries in one directory | yes |
| readdir while the directory changes | yes |
| reflink copy | **no** |
| O_TMPFILE | yes |

## Integrity

| | schfs |
|---|---|
| fsx, 100000 operations, checked | pass |
| fsstress, 4 × 20000 operations | pass |
| own checker clean afterwards | clean |

## Performance

| | schfs |
|---|---|
| sequential write 1 GiB, MB/s | 103 |
| sequential read 1 GiB, MB/s | 617 |
| random 4 KiB write, IOPS | 4430 |
| random 4 KiB read, IOPS | 8798 |
| create 10000 × 1 KiB files, s | 5.49 |
| stat 10000 files (cold), s | 0.66 |
| delete 10000 files, s | 1.90 |

## Space

| | schfs |
|---|---|
| dataset (300M apparent) costs, MiB | 257 |
| dataset copied back identical | yes |

## Against the last four-way run (2026-11-21, before the block cache and today's driver)

| | ext4 | btrfs | XFS | SchFS then | SchFS now |
|---|---|---|---|---|---|
| sequential write 1 GiB, MB/s | 661 | 531 | 656 | 10 | 103 |
| sequential read 1 GiB, MB/s | 2695 | 2438 | 3531 | 86 | 617 |
| random 4 KiB write, IOPS | 24373 | 14613 | 25353 | 1224 | 4430 |
| random 4 KiB read, IOPS | 9181 | 7357 | 9290 | 7646 | 8798 |
| create 10000 × 1 KiB files, s | 54.59 | 50.50 | 53.36 | 76.02 | 5.49 |
| stat 10000 files (cold), s | 0.13 | 0.23 | 0.13 | 1.78 | 0.66 |
| delete 10000 files, s | 0.20 | 0.52 | 0.52 | 14.82 | 1.90 |

The two SchFS columns come from different runs of the same VM, a day apart;
the kernel filesystems were not measured again today, so their column is the
earlier run's. Most of what separates SchFS from them is FUSE's round trip per
operation and the driver's single lock.

## xfstests (generic/quick)

`XT_ONLY=1 ONLY=schfs XT_TESTS="-g generic/quick -x log,shutdown -e generic/347" nix-build test/vm.nix`,
on the finished driver: **537 passed, 19 failed, 356 not run**, of 556. `generic/103`
has passed since (statfs now allows for each data block's metadata), so 538.

Left out: the `log` and `shutdown` groups, which build device-mapper flakey and
log-writes devices under the filesystem and freeze a FUSE mount whose daemon
holds the device; and `generic/347`, which fills a dm-thin pool and hangs the
same way.

The 18 still failing, by cause:

| Tests | Why |
|---|---|
| 338, 441, 629, 620, 704, 731 | dm-error, dm-thin, a huge dm device and `scsi_debug`: xfstests mounts these as plain `-t fuse`, dropping the subtype, so the mount helper is never found |
| 108, 484 | expect `fsync` to fail on an error-injecting device |
| 409, 410, 411 | bind-mount the raw device, which a FUSE daemon per mount cannot share |
| 732 | mounts one device twice at once; a kernel filesystem shares the superblock, two FUSE daemons cannot |
| 452 | copies `ls` under another name; NixOS's coreutils is one multi-call binary that does not know it |
| 563 | cgroup writeback accounting, which FUSE writes do not take part in |
| 062 | `getfattr` prints a warning the expected output does not have |
| 035 | the harness could not set up its output file |
| 615 | `stat` hits a broken pipe in the test's own pipeline |
| 424 | `statx` attribute bits: libfuse 3.18's statx reply does not carry them through |

How it got there: the first run that mounted at all found 180 failures. 86
were one harness gap -- xfstests cannot make a FUSE filesystem afresh, so after
the first test that wrecked the scratch device every later one failed;
`test/xfstests-fuse-mkfs.patch` lets it run `mkfs.schfs`. The rest were the
driver, and are fixed: file handles, the umask under a default ACL, `O_TRUNC`
at open, an `fallocate` that allocated nothing, set-id bits, a stale ctime after
`chattr`, renamed entries met twice by a reader, rewinddir, remount, a `mkfs`
that formatted a device still being written, a delete that stepped over eight
exabytes of hole, and a block count left wrong when a full volume failed an
operation part way.
