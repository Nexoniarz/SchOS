# SchFS

A copy-on-write filesystem, built from the ground up.

SchFS is a modern-shaped filesystem in the tradition of BeFS, ZFS and btrfs: a
copy-on-write B-tree, 64-bit object identifiers, checksummed metadata, and an
extent-based layout. It is written from first principles rather than derived
from an existing implementation.

SchOS uses SchFS as its root filesystem. This directory holds the design
for Linux support. See [SchFS architecture](../../docs/architecture/schfs.md)
for the current implementation and the on-disk format policy.

---

## What it is

| | |
|---|---|
| **Copy-on-write B-tree** | Metadata is never overwritten in place. An update writes new blocks and swings a pointer, so a torn write leaves the previous consistent state rather than a half-updated tree. |
| **Objects, not paths** | Everything is a 64-bit object id. Directories are a mapping from name to id, which keeps naming a separate concern from storage. |
| **Checksums end to end** | CRC32c on every tree node, stored in the pointer that leads to it, and on every data block. Corruption is detected where it happens rather than inferred later from strange behaviour. |
| **Derived free space** | The free map is computed from the tree at mount rather than stored alongside it. There is no second structure to disagree with the first. |
| **Extents** | Contiguous ranges rather than per-block pointers, so a large file costs a small number of records. |

## Using it

```
make                                  # schfs-fuse, mkfs.schfs, schfs_fsck, schfs (needs fuse3, pkg-config)
./mkfs.schfs -s 262144 disk.img       # 1 GiB image; a device works too, whole
./schfs-fuse disk.img /mnt/schfs      # mount; -f to stay in the foreground
./schfs snapshot create before /mnt/schfs     # keep the tree as it is now
./schfs snapshot list /mnt/schfs
./schfs-fuse -o snapshot=before disk.img /mnt/old   # that snapshot, read-only
./schfs snapshot delete before /mnt/schfs     # gives its space back at once
./schfs scrub /mnt/schfs              # re-read every block against its checksum
./schfs info /mnt/schfs
fusermount3 -u /mnt/schfs             # unmount; the daemon commits on the way out
./schfs_fsck disk.img --check         # verify, when it is not mounted
./schfs_fsck disk.img --repair        # mend what --check finds: 0 clean, 1 fixed, 4 not
```

`schfs` is the program SchOS ships as `/bin/schfs`, built from the same source
(`cmd/schfs/main.c`); it speaks only the ioctls in `include/uapi/schfs.h`, which
both systems answer. The Nix package installs it as `schfsctl`, because `schfs`
there is the driver a mount helper looks for. Snapshots and scrub need root or
the user who mounted the volume.

A block device is opened exclusively, so one volume cannot be mounted twice,
and a mount made right after an unmount waits for the previous daemon's final
commit instead of reading a volume still being written. `test/package.nix`
installs the driver as `schfs` with a `mount.fuse.schfs` helper, so
`mount -t fuse.schfs DEV DIR` works. The helper starts the driver by its full
path: `mount.fuse3` would look it up by name in whatever `PATH` mount hands
it, which on NixOS finds nothing. `-o nosubtype` makes the volume show as plain
`fuse` rather than `fuse.schfs`, which xfstests requires.

The driver (`schfs-fuse.c`) holds no filesystem logic of its own. It compiles
`lib/schfs/*.c` -- the same sources SchOS's kernel and `mkschfs` compile --
and translates FUSE's low-level operations into calls on them. What it adds is
what the library leaves to its caller: link counting and freeing an object only
when the kernel has forgotten it, Linux's time rules, `chattr`'s flags, POSIX
ACLs (enforced by the kernel through `FUSE_CAP_POSIX_ACL`; the mode kept in step
and default ACLs inherited here), and transaction groups that commit every five
seconds, on `fsync` and at unmount.

It also answers what FUSE can carry of the rest of Linux's interface:

- **Birth time** through `statx`, with libfuse 3.18 or later (`test/fuse3.nix`
  builds it; with 3.17 the driver builds without, and `stat -c %W` says 0).
- **`O_TMPFILE`**, an object with no name until `linkat` gives it one; one that
  never gets one is freed by the last close, or after a crash by the next mount.
- **Reflink through `copy_file_range`.** FUSE does not pass `FICLONE` to a
  filesystem, but `cp` tries `copy_file_range` next, and a copy of a whole file
  into an empty or shorter one shares its blocks instead of copying them. Any
  other range is copied.
- **`SEEK_DATA` and `SEEK_HOLE`**, answered from the extents.

## Tested next to ext4, btrfs and XFS

`test/vm.nix` boots a NixOS VM with six blank disks and runs the same tests on
all four filesystems: semantics (times, names, links, renames, sparse files,
xattrs, ACLs, flags, device nodes, readdir under change), integrity (`fsx`,
`fsstress`, then each filesystem's own checker), xfstests' `generic/quick`
group, performance and space.

```
nix-build test/vm.nix          # everything, a few hours
XFSTESTS=0 nix-build test/vm.nix  # without xfstests
ONLY=schfs nix-build test/vm.nix  # SchFS alone
cat result/report.md
```

## What it is not, yet

- **No journal replay** beyond what copy-on-write gives for free -- by design.
- **No online repair.** `schfs scrub` finds damage on a mounted volume;
  `schfs_fsck --repair` mends it on an unmounted one.
- **No kernel module.** FUSE costs a round trip per operation; a module comes
  once FUSE passes xfstests.
- **`FICLONE` itself** never reaches a FUSE filesystem, so `cp --reflink=always`
  is refused; plain `cp` shares blocks through `copy_file_range`.

---

## Roadmap

The format is **pinned**: version 2 is specified in
[schfs-format.md](../../docs/architecture/schfs-format.md), carrying what a
Linux filesystem needs — Linux's mode, device numbers, inode flags and
nanosecond times, a birth time, stable readdir positions, a seeded name hash,
and extended attributes to Linux's limits.

**1. FUSE.** The first Linux implementation is a FUSE filesystem, not a kernel
module. Three reasons, in order of weight: it can be tested with `fsx` and
`xfstests`, which are far harsher than any suite written alongside the code; it
carries no licence entanglement, since libfuse is LGPL and used across a process
boundary; and it can compile the same `lib/schfs` sources SchOS's kernel
and host tools already share, rather than reimplementing the format a second
time and having the two disagree.

**2. A kernel module.** Only after FUSE passes `xfstests`. Writing a kernel
filesystem against a format that is still moving is how you end up maintaining
two of them; the format is no longer moving, but the tests are what say the
implementation is right.

---

## Licence

GPL-2.0-or-later, like the rest of SchOS. See [LICENSE](LICENSE).

That also settles the kernel-module question in advance: a Linux module under a
GPL-compatible licence can use `EXPORT_SYMBOL_GPL` interfaces and does not taint
the kernel. The FUSE implementation still comes first, for the reason above.
