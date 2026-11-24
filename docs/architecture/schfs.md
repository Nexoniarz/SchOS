# SchFS

The root filesystem. A copy-on-write B-tree with an uberblock ring, 64-bit
object ids, checksummed metadata and extents.

**It is the root.** `forkret()` mounts it before PID 1 has a working directory
and panics if it is not there. All five design phases are complete: the B-tree,
read-only mount, the write path and transaction groups, the commit barrier and
uberblock fallback, extent refcounts and reflink, and attributes with an index
and a query.

The on-disk format, version 2, is specified on its own in
[schfs-format.md](schfs-format.md), precisely enough to write a second
implementation from — which is what a Linux driver will be. The phases, and the
bugs they produced, are in [../history/schfs.md](../history/schfs.md). The VFS
it plugs into is [filesystem.md](filesystem.md).

---

## The argument in one line

A crash leaves either the old tree or the new one, so **there is nothing to
repair** — and free space is derived from the tree rather than stored beside it,
so **there is no second structure to disagree with the first**.

`/proc/schfs` shows the generation counter advancing as writes commit.

---

## What was taken, from where

**ZFS — never be inconsistent.** Copy-on-write: no block that is part of the
live tree is ever overwritten. An update writes new blocks, then atomically
flips a single root pointer. A crash therefore lands on either the old tree or
the new one — never a half-written mix. Consequence: **no fsck**, ever. Paired
with end-to-end checksums where a block's checksum is stored in its *parent*
pointer, not in the block itself, which makes the whole tree self-validating and
catches misdirected writes and bit rot that a self-stored checksum cannot.

**btrfs — one data structure, reused everywhere.** btrfs has essentially one
engine: a copy-on-write B-tree. Inodes, directory entries, extent maps, free
space, and snapshots are all just different key types in that same tree. For a
small team this is the single most important idea in the whole design: you write
and debug *one* tricky data structure, then get five subsystems from it. Also
takes extents with **reference counts**, which is what makes snapshots and
reflink copies fall out almost for free.

**BeFS — the part that feels like a database, at a size one person can build.**
BeFS is a 64-bit journaled filesystem whose distinguishing feature is B+tree
**indexes over file attributes**, with a query interface on top. That is the
"SQL-like" capability, and unlike WinFS it actually shipped. Critically, BeFS is
also the right *scale* model: a small team, a readable codebase, and a book
(Giampaolo, *Practical File System Design*, free online) that describes it
end to end.

## What was deliberately not taken

- **No ZFS storage pools / RAID-Z / vdevs.** Multi-disk redundancy is a large
  subsystem that solves a problem SchOS does not have yet.
- **No btrfs-style rebalancing or online format conversion.** Enormous
  complexity, and it is the historical source of btrfs's worst bugs.
- **No actual SQL.** No parser, no query planner, no relational engine. See *Attributes, indexes and the query* below —
  the useful part of "database filesystem" is the *index*, not the language.
  WinFS spent 2003-2006 and a large team on the other interpretation and
  shipped nothing.
- **No deduplication.** ZFS's dedup is famous for needing more RAM than anyone
  expects. Extent refcounts give reflink/snapshot benefits without it.

## On-disk shape

```
+--------------------+  block 0        boot block (untouched by the FS)
+--------------------+  blocks 1..N    uberblock array (128 slots, rotated)
+--------------------+
|  CoW B-tree        |  one tree, many key types:
|                    |    (ino, INODE,    0)     -> inode record
|                    |    (dir, DIRENT,   hash)  -> entries, for lookup
|                    |    (dir, DIRINDEX, index) -> entries, for readdir
|                    |    (ino, EXTENT,   block) -> extent mapping
|                    |    (ino, ATTR,     hash)  -> extended attributes
|                    |    (idx, INDEX,    hash)  -> attribute index entry
|                    |    data checksums, snapshots, shared-extent counts
+--------------------+
|  file data         |  anywhere; free space is derived, never stored
+--------------------+
```

**Uberblock array (from ZFS).** 128 slots written round-robin, each carrying a
transaction number and a checksum. Mount scans all slots and takes the
highest-numbered one that validates. This is what makes crash recovery
"pick the newest good root" instead of "replay a journal."

**Everything is one B-tree (from btrfs).** Keyed by
`(objectid, type, offset)`, 24 bytes. Adding a feature usually means adding a
key type, not a new on-disk structure.

**Checksums live in the parent (from ZFS).** Each internal node stores, for
every child pointer, that child's CRC32c. A block that is read is verified
against the pointer that led to it. v1 already chose CRC32c and already has
checksum fields in `dinode` and `superblock` — same algorithm, better placement.

### Format 2: what Linux needs

Version 2 replaced the first format outright — nothing outside development ever
held a version 1 volume, so there is no upgrade path and none was needed. What
it added is exactly what a Linux implementation would otherwise have to fake:

| | Version 1 | Version 2 |
|---|---|---|
| Times | whole seconds, no creation time | seconds and nanoseconds, signed, plus a birth time (`statx`) |
| Type | a separate SchFS type field | the whole `st_mode`; the type values are Linux's `DT_*` |
| Device numbers | 16-bit major and minor | 32-bit each, for Linux's 12/20-bit split; block and character kept apart |
| Inode flags | none | Linux's `FS_*_FL`: immutable, append-only, no-dump, no-atime, sync |
| Readdir position | the name hash, which a collision could share | a per-directory index that never changes while the entry exists |
| Name hash | FNV-1a, unkeyed | SipHash-2-4 under a per-volume seed |
| Extended attributes | names to 63 bytes, values to 255 | Linux's limits: names to 255, values to 64 KiB |
| Deleting a file | left its attributes and index entries behind | removes them, large values included |

Readdir order is now creation order, and `d_off` is the entry's index, so a
listing resumed by `telldir`/`seekdir` or by NFS continues at exactly the next
entry whatever was added or removed in between.

## Attributes, indexes, and the query

What you want from "works like SQL" is: *ask a question about a lot of files and
get an answer fast, without walking every directory*. That is an **index**, not
a query language. BeFS's design:

- Files carry typed attributes (`string`, `int`, `time`, …).
- An attribute can be *indexed*: a dedicated B+tree keyed by attribute value,
  mapping value → object ids.
- A query is a predicate over indexed attributes, evaluated by intersecting
  index ranges.

In SchFS this is just another key type — `(idx, INDEX, key)` — in the tree
that already exists. That is the whole reason the tree was built the btrfs way:
the "database filesystem" feature becomes a few hundred lines on top of
machinery already written and debugged, rather than a separate engine.

The `schfs_index` and `schfs_query` syscalls support exact matches on an
indexed value. `schattr index NAME` declares the index, `schattr set FILE NAME
VALUE` writes a value, and `schattr find NAME VALUE` reports matching object
IDs. Declare the index before writing the indexed values. Existing data is
not backfilled automatically.

## Limits

Three different things get called "the limit", and they are worth keeping apart:
what the **on-disk format** can express, what **this implementation** can
currently mount, and what the **rest of SchOS** can carry. The smallest one is
what you actually hit.

### The format

| | limit | where it comes from |
|---|---|---|
| Volume | **64 ZiB** (2⁶⁴ × 4 KiB blocks) | `uint64` block numbers |
| File | **16 EiB** (2⁶⁴ bytes) | `schfs_inode.size` |
| Files per volume | **1.8 × 10¹⁹** | `uint64` object ids |
| Hard links per file | **4.3 × 10⁹** | `uint32 nlink` |
| Filename | **255 bytes** | `SCHFS_NAME_MAX` |
| Entries per directory | no fixed limit | one tree key per name hash |
| Extent | **64 ZiB** in one record | `uint64 nblocks` |
| Tree depth | **8 levels** | `SCHFS_MAX_LEVEL` |
| Block size | **4096 bytes**, fixed | `SCHFS_BLKSIZE`; a mismatch is refused at mount |
| Transaction groups | **1.8 × 10¹⁹** | `uint64` generation, never reused |

Directory *depth* is unbounded on disk; path resolution is what limits it.

### This implementation

| | limit | where it comes from |
|---|---|---|
| Volume, mounted | **64 TiB** | the in-RAM allocation bitmap: `SCHFS_SPACE_DIRS` (1024) pointer pages × 512 bitmap pages × 32768 blocks |
| Volumes mounted at once | **16** | `SCHFS_VOL_SLOTS`; slot 0 is the root |
| Snapshots per volume | **64** | `SCHFS_SNAPS_MAX`: the mount follows this many snapshot roots |
| Snapshots mounted at once | **8** | `SCHFS_SNAP_SLOTS` |
| RAM per mount | **32 KiB per GiB** of volume | one bit per block, plus a page per 128 MiB that has seen a free since the last commit; 32 MiB for 1 TiB |
| Metadata reserve | **1%** of the volume, 1–64 MiB | data and new names stop there with `ENOSPC`; see below |
| Changes lost in a crash | at most **5 s** of them | `SCHFS_COMMIT_TICKS`; `sync` and `fsync` commit at once |
| Inline value in a leaf | **1016 bytes** | `SCHFS_MAX_INLINE` = a quarter of a node |
| Names sharing one hash | ~**40** at 8-byte names | the packed list for one hash must fit in one inline value; with a seeded 64-bit SipHash nobody can make two names collide on purpose |
| Attribute name / value | **255 bytes / 64 KiB** | Linux's `XATTR_NAME_MAX` / `XATTR_SIZE_MAX`; values over 512 bytes live in a value object |
| Attribute names listed at once | **64 KiB** | Linux's `XATTR_LIST_MAX`; past that `listxattr` says `E2BIG` |
| ACL entries | **32** | `kernel/fs/acl.c` reads an ACL onto the stack; Linux allows more, nothing written by hand comes near |
| Indexed attribute value | **255 bytes** | an index entry stores the value it matches |
| Records per leaf / children per node | **127 / 84** | 4 KiB minus a 32-byte header |
| Mount time | one pass over the metadata | the allocation map is derived, not stored |

The mount ceiling was 64 GiB, which refused most laptop disks: the page
vector was one level of 512 pointers inside `struct schfs_vol`. It is two
levels now, the way a page table is, so the struct holds 1024 pointers to
pointer pages and the ceiling is 64 TiB for the same 8 KiB. Raising
`SCHFS_SPACE_DIRS` raises it further.

## Commits, full disks and deletes

**Transaction groups commit every 5 seconds**, not after every operation:
from the `schfsd` kernel thread, on `sync(2)` and `fsync(2)`, on unmount and
shutdown, and early when space is short (below). This is the contract ext4
(5 s), ZFS (5 s) and btrfs (30 s) have, and the crash argument is unchanged: a
commit is one uberblock write, so a crash lands on the last group whole. What
it changes is how much can be lost: at most the last few seconds, and nothing
an `fsync` returned for.

It used to commit before every `write(2)` returned, two cache flushes and an
uberblock each time. Inside one group a block the group already wrote is
changed in place, so a tree path rewritten a hundred times between commits
goes to the disk once; committing per call threw that away. 1 MB in 4 KB
writes went from 2.8 to 6.6 MB/s on AHCI under QEMU, and from 66 KB/s to
3.9 MB/s on the emulated IDE disk.

**A full disk stays mountable.** A copy-on-write tree needs new blocks to
change anything, deleting included, and an update that runs out halfway
leaves a half-built tree the next commit publishes. That is what filling the
disk did: the root volume would not mount again. So 1% of the volume (at least
1 MiB, at most 64 MiB) is kept for metadata, as btrfs's global reserve and
ZFS's slop space are. File data stops at it with `ENOSPC`, as a short write
of what fitted. New names stop at half of it. Tree updates in progress and
deletes may use the rest.

Blocks a group frees stay unusable until it commits, because the committed
tree still points at them. So a group commits early once those are a quarter
of what is free, rather than report `ENOSPC` on a disk with room on it.

**Deleting a large file goes in 4 MiB steps** from the end, each one a whole
operation the group may commit after, as ext4 restarts its transaction through
a long truncate. One 80 MB delete was 20000 checksum-record deletions in a
single operation, which on a full disk ran out of room halfway.

**A file is freed on its last close**, not when its last name goes. The VFS
unlinks the name, drops `nlink`, and frees the object when nothing holds it,
so a file removed while open still reads. One that was still open when the
machine went down has no names and no holder: the mount finds such objects
during the scan it already makes, and frees them, as ext4 does with its orphan
list.

**Snapshots no longer stop space being reused.** A snapshot holds the tree
committed before the group it was made in, so it can only hold blocks written
before that group. A freed block written in or after the newest snapshot's
group goes back to the free map at once (ZFS's birth-time rule). The older
ones are kept until a mount works out which snapshots still reach them. It used
to keep every freed block while any snapshot existed.

### The rest of SchOS

These are VFS and driver limits rather than SchFS ones:

- A path is at most **4096 bytes** and a name **255**, Linux's `PATH_MAX` and
  `NAME_MAX` (`VFS_PATH_MAX`, `VFS_NAME_MAX`). Longer is `ENAMETOOLONG`. Both
  used to be cut short without a word, at 128 and 29.
- `NMOUNT` allows **32** mounts, and `NBLKDEV` **32** disks and partitions.
- The IDE driver handles the primary channel only: **2** ATA devices.
- The IDE driver uses LBA48 past 128 GiB, so the disk is not the limit there.
- A single `read`/`write` call is capped at **4 GiB** (`n` is a `uint`); the
  file itself is not.

The two that used to be here — a 16-bit inode number in `struct dirent` and a
32-bit `inum`/`size` in `struct inode` — are gone. `getdents64` is a per-
filesystem operation now, so SchFS emits its own records with 64-bit inode
numbers and names up to 255 bytes, and the inode carries 64-bit numbers and
sizes throughout.

---

## Format version, and what a bump means

Two mechanisms, because one is not enough. `SCHFS_VERSION` changes only when
the **frame** changes — the uberblock, the node header, the key, the things any
reader must understand before it can parse anything at all. Everything else is
a **feature flag**, in one of three classes:

| Class | An unknown bit means |
|---|---|
| `compat` | Ignore it. Mount read-write. |
| `ro_compat` | Mount **read-only**. A writer would maintain a structure this driver does not know about, and writing would leave it stale. |
| `incompat` | **Refuse.** The volume cannot be parsed correctly without it. |

Choosing the class is the whole design decision, and the test is one question:
*what happens if a driver that does not know this feature writes to the volume?*
Nothing → `compat`. Something on disk goes stale → `ro_compat`. Something
becomes unreadable → `incompat`.

All three words are zero in version 2. Version 2 itself was a replacement, not
an upgrade (see *Format 2* above): from here on, an addition is a feature bit
and a format change is a version bump with a converter beside it.

Five `_Static_assert`s pin the uberblock to one block and pin `version`, the
feature words, the field after them and the hash seed to fixed offsets, because
those are on-disk facts rather than C conveniences.

### Refusing is not falling back

The uberblock ring exists so that a damaged newest uberblock can be stepped
over — that is crash recovery, and the older root is a consistent filesystem.
A newest uberblock that is *sound but too new* is the opposite case, and
treating the two alike is how a mount quietly loses data:

> Falling back mounts a **stale** filesystem. Every commit made since the volume
> was upgraded is discarded, the mount reports success, and nobody finds out.

So `uber_check()` answers with a state rather than a yes/no —
`BAD` / `OK` / `RO` / `TOO_NEW` — and the scan stops on `TOO_NEW` instead of
continuing to the next candidate. The order of its checks is the order of the
questions: is it ours (magic), is it intact (crc), can we read it (version,
features), does it make sense (root in range). Compatibility is asked before
sanity deliberately — the fields a sanity check reads are only meaningfully
placed if the format is one we know.

Demonstrated rather than asserted, on a forged image whose two uberblocks are
`(version 1, generation 1, root 129)` and `(version 2, generation 2, root 130)`:
the old code mounted root 129 and exited 0, discarding the live filesystem; the
current code refuses and says why.

---

## Records are packed, and the compiler is told

A leaf's value area holds variable-length records end to end, so a record starts
wherever the previous one finished — 8-aligned only by luck. The seven types
that live there carry `SCHFS_PACKED`, because casting a pointer into a block and
calling it a `struct schfs_dirent_rec *` is otherwise a lie to the compiler: the
type promises alignment the address does not have.

**The annotation changes no on-disk layout.** Every one of those structs already
carries explicit `pad` fields and so has no implicit padding; sizes and offsets
are identical with and without it, and seven `_Static_assert`s hold them there.
What changes is the generated code — byte-wise access where alignment cannot be
proven, which is the truth of the situation.

The block-level structures are deliberately excluded. `schfs_node_hdr` is
exactly 32 bytes, so the items and key pointers after it are already aligned,
and packing them would cost byte-wise access on the tree's hottest paths for
nothing.

---

## One source, two compilers

Everything in `lib/schfs/` is compiled into the kernel, into the host tools
and into SchFS's Linux driver; `kernel/fs/schfs/` holds only what joins it to
SchOS.

> The writer and the reader cannot drift apart, because there is one
> implementation of the format and nothing to disagree with.

That is why `mkschfs` cannot produce an image the kernel misreads, and why
format bugs are found on the host where a test takes a second instead of a boot.

---

## The source

```
include/fs/schfs.h           on-disk format + compile-time layout assertions
include/uapi/schfs.h         the ioctls: snapshots, scrub, volume facts
lib/schfs/                   the format, compiled into the kernel, the host
                             tools and the Linux driver alike:
  btree.{c,h}                  the copy-on-write B-tree and its cursor
  schfs_int.h                  volume + object layer interface
  space.c                      allocation bitmap, derived from the tree at mount
  vol.c                        uberblock ring: open, format, commit
  obj.c                        read side: inodes, dirents, extents, path lookup
  objw.c                       write side: create, link, unlink, rename, write
  attr.c                       attributes, their index, the query
  maint.c                      snapshots by name, live reclaim, scrub
kernel/fs/schfs/kmount.c     kernel: block device, mount slots, transaction
                             bracket, the snapshot and scrub entry points
kernel/fs/schfs/vfs.c        the fs_ops table: SchFS behind open/read/write
cmd/schfs/main.c             `schfs`: snapshots, scrub and info, on SchOS and Linux
tools/mkschfs.c              build an image from a directory tree, or a volume
                             on a device (--random-seed for a disk people will
                             write to; --keep-owners, --one-file-system and
                             --progress for the installer, which runs a SchOS
                             build of it from /). Identical files share their
                             blocks as reflinks; each keeps its own inode.
tools/schfs_fsck.c           verify, list, extract
tools/schfs_repair.c         --repair, and the consistency half of --check
include/fs/fsstat.h          counters behind /proc/fsstat: where the time goes
tools/schfs_test.c           B-tree torture harness
tools/schfs_objtest.c        object layer: files, directories, space, snapshots, scrub
tools/schfs_damage.c         breaks an image one precise way, for the repair test
tools/schfs_fuzz.c           feeds damaged images to the mount
tools/posix/schfs_roundtrip.sh     end-to-end filesystem test
tools/posix/schfs_repair_test.sh   damage, repair, check
tools/posix/schfs_fuzz.sh          the fuzzer's base image and run
tools/posix/mutate.sh              mutation-tests the suites themselves
tools/windows/bootcheck.ps1          boots under QEMU and drives the shell
```

Everything in `lib/schfs` is compiled into the kernel, into the host tools and
into the Linux driver, so the writer and the reader cannot drift apart: there
is one implementation of the format and nothing to disagree with.

### The test suites

```
make schfs-check         all four suites
make schfs-test          B-tree only
make schfs-objtest       object layer only
make schfs-image-test    round-trip only
make schfs-repair-test   damage, repair, check
make schfs-fuzz          damaged images fed to the mount
```

`make schfs-check` after touching anything under `lib/schfs` or `kernel/fs/schfs`.

The round-trip's oracle is the host's own filesystem: an image is built from a
directory tree, extracted with a separate program, and `diff -r`'d against the
original. It also asserts that duplicate content was stored once, as separate
files sharing blocks rather than hard links (which `diff` cannot see), checks
that rebuilding produces byte-identical output, and runs the whole thing a
second time with the name hash cut to 6 bits so the packed-dirent collision path
— which a 64-bit hash would never reach — is actually exercised.

`schfs_objtest` runs against a memory-backed volume, so a full
create/write/delete/remount cycle takes milliseconds. Its most important check
is the least glamorous: after deleting everything, free space must be back to
exactly what it was on an empty volume. Every other test in the suite still
passes on a filesystem that leaks a block on every delete.

Its section 10 is crash recovery, and it exists because the whole consistency
argument for this format — "mount takes the newest uberblock that validates, so
a crash lands on either the old tree or the new one" — had no end-to-end test at
all. `schfs_test` injected crashes into the B-tree; nothing did it to a volume.
The crash is a `longjmp` out of a block write, which is the only faithful model:
returning an error tests error handling instead, and letting execution continue
with the write swallowed has the filesystem reading back blocks it believes it
just wrote, which no real failure does. It runs the same transaction 119 times,
cutting the power one write later each time, and after every one the volume must
mount, check out structurally, and still hold the data committed before it.

`tools/posix/mutate.sh` injects fourteen deliberate bugs — five of them in what
format 2 added — and fails if any of them goes undetected. It is how the suites are kept honest; see [../history/schfs.md](../history/schfs.md).

### Verifying on real hardware

```
make ramroot             root from RAM, so device 1 is free
make build/schfs.img
make qemu-schfs          then, at the shell:  cat /proc/schfs
```

`.\run.ps1 -SchFS` does the same on Windows, and `tools/windows/bootcheck.ps1 -SchFS`
does it unattended and asserts on the transcript.

---

## Snapshots and sparse files

A snapshot is the committed tree, kept under a name. On a mounted volume:

```
schfs snapshot create before-upgrade     # commit, record, commit
schfs snapshot list
mount -t schfs @before-upgrade /mnt      # SchOS: read-only, beside the live tree
schfs-fuse -o snapshot=before-upgrade DEV DIR   # Linux: the same
schfs snapshot delete before-upgrade     # refused while it is mounted
```

Taking one costs one record and two commits: the open group is committed first,
because a snapshot of a tree still being built would name blocks the group may
yet rewrite in place. Deleting one gives back what only it held at once -- the
free map is derived again from the committed tree, as a mount derives it --
rather than at the next mount. A volume holds at most 64; `mkschfs --snapshot
NAME` makes one when the image is built.

The calls are ioctls on any descriptor on the volume (`include/uapi/schfs.h`),
answered by SchOS's kernel and by the FUSE driver alike, so `schfs` is one
program on both systems. Creating and deleting need root, or on Linux the user
who mounted the volume.

Writing past EOF can leave a sparse hole. The missing blocks read as zeros;
existing extents are still checked and refcounted. The host object tests
cover holes, reflinks and indexed file attributes.

## Checksums, and what they cost

Every tree node is checksummed when it comes off the medium and when it is
written, and a node already proven is not proven again: the volume keeps a
table of (block, checksum) pairs it has verified or written itself
(`struct schfs_vnode`, "Verified nodes" in `btree.c`), and a block rewritten as
file data is dropped from it. Before the table, a cursor re-checksummed a node
every time it looked at it, and writing 128 MiB checksummed about 3 GB: 98% of
the write path's time, measured with gprof. CRC32c is computed slicing-by-8, in
plain C so the kernel can use it. Together they took the library's write path
from 17 MB/s to 240 MB/s on the build host.

## On Linux

`projects/schfs-linux` mounts SchFS on Linux through FUSE, compiled from these
same sources, with `mkfs.schfs` to make a volume and `schfs_fsck` to check one.
`projects/schfs-linux/test/vm.nix` runs it beside ext4, btrfs and XFS in a VM:
semantics, `fsx`, `fsstress`, xfstests' `generic/quick` group, performance and
space. See [its README](../../projects/schfs-linux/README.md).

## Scrub

`schfs scrub [PATH]` re-reads every block a mounted volume holds -- every node
of the live tree and of every snapshot, and every data block a checksum record
names -- and checks each against its checksum -- and each node against the range
its parent files it under -- without the table of nodes already proven, which
would otherwise answer from memory. On Linux it reads
the device, not the driver's block cache. A node that fails is reported and
what lies below it skipped; the walk carries on. Damaged data is traced to the
object and byte offset that hold it.

It runs in steps of a few hundred reads, each one ioctl, with the position
carried in the caller's struct, so a scrub of a large volume never holds the
volume's lock for long and the kernel keeps no scrub state. The position is a
key, which stays meaningful in a tree that changes between steps.

Scrub detects; it does not mend. A single disk holds one copy of everything,
and there is nothing to repair a bad block from. That is `--repair`'s job
offline, where it can be.

## Repair

`schfs_fsck DEV --repair` mends a volume that is not mounted. Exit status is
fsck's: 0 clean, 1 fixed, 4 left with damage it could not fix.

Copy-on-write means a crash never needs it -- the newest uberblock whose tree
reads back is consistent. What it is for is damage: blocks a disk lost or
garbled, and records a bug wrote wrong. It works in tiers:

1. **Open as a mount would**, stepping over damaged newest trees to the newest
   whole one. If the newest damaged tree still holds more records than that
   whole one -- on a young volume, the whole one may be nearly empty -- the
   newest is salvaged instead.
2. **A damaged snapshot** whose tree stops every root from opening is dropped,
   and the live tree kept.
3. **Salvage.** When no live tree reads whole, every record in every leaf that
   still reads is copied into a fresh tree beside the data, which never moves.
   The same happens to a tree whose nodes read but sit out of order between
   them, which lookups would then miss.

Then the records are made to agree, in passes until one finds nothing: records
filed where no lookup looks are removed; directories whose halves disagree are
rebuilt from what both say; a directory with two names keeps the one its inode
names; loops are broken; objects nothing names go to `/lost+found` as `#ID`
(or, if they were unlinked and never closed, are freed); link counts, parents
and block counts are recounted; extents that overlap, run off the volume, lie
past the end of the file or over the tree's own blocks are dropped; a run two
files share gets the reference count that stops one freeing the other's data;
checksum records are added for data that has none and removed where no data is.

Data that fails its checksum is reported with the object and byte range, and
left: rewriting its checksum would bless whatever the disk returned.

`--check` runs the same logic without writing -- its writes go to memory --
so it reports exactly what `--repair` would mend. `make schfs-repair-test`
breaks an image eleven different ways and holds each repair to a clean check
and to every file the damage did not touch reading back byte for byte.

## Fuzzing the mount

A damaged volume may be refused; it must never crash, hang or corrupt memory.
`make schfs-fuzz` damages the metadata of an image -- counts, levels, item
offsets and sizes, keys, child pointers, the values themselves, the
uberblock -- and re-seals every checksum above the damage, so what meets it is
the structure checks rather than the first checksum. Each image is mounted,
walked, read, written, committed, snapshotted, scrubbed and mounted again under
ASan and UBSan, and every fourth goes through `--check` and `--repair`.

What it found, and what each now does instead:

| Damage | Was | Now |
|---|---|---|
| Leaf item offsets past the block, checksum valid | `leaf_compact` wrote 600 MB past a buffer | `node_read` checks a node's layout once, before it is trusted |
| A child pointer back into an earlier subtree | iteration went round for ever | a cursor step that does not move strictly forward is damage |
| An extent claiming 2^64 blocks | the mount marked it one bit at a time | marking is clamped to the volume |
| Records filed at the wrong offset, a DIRINDEX whose index disagrees with its key | `--repair` left them, `--check` failed after it | they are removed or refiled |
| An exabyte-sized sparse file | `--check` read every hole | it reads as far as the last extent |

## What it does not do

- **No redundancy.** One copy of every block: scrub and `--check` find damage,
  and `--repair` can rebuild metadata around it, but data a disk lost is lost.
  Mirrored or duplicated metadata would be a new incompat feature.
- **No online repair.** `--repair` needs the volume unmounted; scrub, which is
  online, only reports.
- **No compression or encryption.** Both were asked for in the feature list of
  2026-08-10 and neither is designed yet; each is a format feature, with a
  feature bit, when it comes.
- **No upgrade path**, because there is one format. The [version
  policy](#format-version-and-what-a-bump-means) refuses a volume it is too old
  for; the next format change brings its converter with it.
- **No Linux kernel module.** Linux has the FUSE driver above; a module comes
  once it passes xfstests.
- **No deduplication**, deliberately — ZFS's is famous for needing more RAM than
  anyone expects, and extent refcounts give the reflink and snapshot benefits
  without it.
