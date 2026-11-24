# SchFS on-disk format, version 2

This is the specification of what a SchFS volume contains, written so that a
second implementation — the Linux one in [`projects/schfs-linux`](../../projects/schfs-linux/README.md)
first — can be built from it without reading SchOS's C. Where this document and
`include/fs/schfs.h` disagree, the header is what volumes are actually written
with, and this document has a bug.

Why the format is shaped this way is in [schfs.md](schfs.md). This page is only
what is on the disk.

## Conventions

- Every integer is **little-endian**. A big-endian reader converts on load.
- The block size is **4096 bytes**, fixed. Block *n* starts at byte *n* × 4096.
- Every structure is packed: the sizes given are exact, and every padding
  field is written as zero and ignored on read.
- **CRC32c** is the Castagnoli polynomial (reflected 0x82F63B78), initial value
  0xFFFFFFFF, final XOR 0xFFFFFFFF — the `crc32c` of iSCSI, ext4 and btrfs.
  "The checksum of a structure" means CRC32c over all of it with its own `crc`
  field set to zero.

## Layout

| Blocks | Contents |
|---|---|
| 0 | Not used by SchFS; left free for a boot sector |
| 1 – 128 | The uberblock ring: 128 slots, one block each |
| 129 – end | B-tree nodes and file data, allocated anywhere |

Nothing on disk records which blocks are free. A reader that needs to allocate
derives it: every block reachable from the live tree, from every snapshot's
tree, from an extent, or named by an extent-reference record is in use, and
everything else from block 129 to `total_blocks` − 1 is free.

## The uberblock

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 4 | `magic` | 0x53636846 (`"SchF"`) |
| 4 | 4 | `crc` | checksum of the whole 4096-byte block |
| 8 | 4 | `version` | 2 |
| 12 | 4 | `blocksize` | 4096 |
| 16 | 8 | `generation` | transaction group this uberblock commits |
| 24 | 8 | `root` | block number of the tree root |
| 32 | 4 | `root_crc` | checksum of the root block |
| 36 | 4 | — | zero |
| 40 | 8 | `root_generation` | `generation` field of the root block |
| 48 | 8 | `total_blocks` | volume size in blocks |
| 56 | 8 | `free_blocks` | informational; never trusted |
| 64 | 4 | `feature_incompat` | must be zero for version 2 |
| 68 | 4 | `feature_ro_compat` | zero |
| 72 | 8 | `next_objectid` | first object id not yet used |
| 80 | 8 | `root_objectid` | the root directory, normally 16 |
| 88 | 16 | `uuid` | |
| 104 | 32 | `label` | NUL-padded |
| 136 | 4 | `feature_compat` | zero; unknown bits may be ignored |
| 140 | 4 | — | zero |
| 144 | 16 | `hash_seed` | the key for every name hash on the volume |
| 160 | 3936 | — | zero |

**Mounting** reads all 128 slots and considers the ones whose magic matches and
whose checksum verifies. Among those, the one with the highest `generation`
wins — unless its tree cannot be read (a root that fails its checksum, a node
below it that does), in which case the next highest is tried, and so on. That
fallback *is* crash recovery; there is no journal.

A slot with a valid checksum and a `version` above what the reader supports, a
`blocksize` other than 4096, or an unknown `feature_incompat` bit stops the
scan: the reader must refuse the volume, **not** fall back to an older slot,
because an older slot is a stale filesystem. An unknown `feature_ro_compat` bit
allows a read-only mount.

**Committing** writes the slot after the last confirmed slot in the ring, once
every block the new root reaches is on stable storage. A second flush confirms
the slot itself. If the slot write or its flush reports an error, later writes
use a fresh generation and copy any blocks the attempted slot could reference.
A retry uses the same slot, and deferred frees remain reserved until a commit
succeeds. Generations can therefore have gaps.

B-tree edits reserve their required blocks before touching any node. If an
edit runs out of room, the open group stays intact. If an incomplete metadata
or data write makes the open group inconsistent, the mount refuses to publish
it. Reopening uses the newest valid on-disk commit.

## The B-tree

There is one tree, and every record is in it, addressed by a 24-byte key:

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `objectid` |
| 8 | 8 | `offset` |
| 16 | 1 | `type` |
| 17 | 7 | zero |

Keys sort by `objectid`, then `type`, then `offset`, each unsigned.

### Nodes

Every node is one block, beginning with a 32-byte header:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `magic`: 0x536E6F64 (`"Snod"`) |
| 4 | 4 | `crc`: checksum of the whole block |
| 8 | 8 | `blocknr`: the block this node was written to |
| 16 | 8 | `generation`: the transaction group that wrote it |
| 24 | 2 | `level`: 0 for a leaf |
| 26 | 2 | `nritems` |
| 28 | 4 | zero |

A reader rejects a node whose magic, checksum or `blocknr` is wrong — the last
catches a misdirected write, which checksums perfectly — and one whose `crc`
differs from the checksum its parent recorded for it.

An **internal node** (`level` > 0) holds up to 84 child pointers after the
header, 48 bytes each:

| Offset | Size | Field |
|---|---|---|
| 0 | 24 | `key`: exactly the first key held in that child's subtree |
| 24 | 8 | `blocknr` |
| 32 | 8 | `generation`: the child's header generation |
| 40 | 4 | `crc`: the child's checksum |
| 44 | 4 | zero |

A **leaf** holds up to 127 items after the header, 32 bytes each, sorted by key:

| Offset | Size | Field |
|---|---|---|
| 0 | 24 | `key` |
| 24 | 4 | `offset`: where the value starts, from the start of the block |
| 28 | 4 | `size`: the value's length |

Item headers grow forward from byte 32; values are packed backward from the end
of the block. A value is at most 1016 bytes.

Trees are at most 8 levels deep. Nodes are never rewritten in place once a
committed uberblock can reach them: a change writes new copies of the path to
the root.

## Object ids

| Id | Holds |
|---|---|
| 1 | data-block checksums |
| 2 | snapshot records |
| 3 | extent reference counts |
| 4 | the list of indexed attribute names |
| 5 – 15 | reserved |
| 16 | the root directory |
| 17 – | files, directories and everything else, allocated upward |

## Record types

| `type` | Key | Value |
|---|---|---|
| 1 INODE | (ino, 1, 0) | `struct schfs_inode` |
| 2 DIRENT | (dir, 2, hash(name)) | packed list of directory entries |
| 3 EXTENT | (ino, 3, file block) | `struct schfs_extent` |
| 4 ATTR | (ino, 4, hash(name)) | packed list of attribute records |
| 5 INDEX | (hash(attr name), 5, hash(value)) | packed list of index entries |
| 6 CSUM | (1, 6, disk block) | uint32 CRC32c of that 4096-byte data block |
| 7 SNAP | (2, 7, snapshot id) | `struct schfs_snap` |
| 8 EXTREF | (3, 8, first disk block) | `struct schfs_extref` |
| 9 DIRINDEX | (dir, 9, index) | one directory entry |

A reader that meets a type it does not know ignores the record.

### Inode (160 bytes)

| Offset | Size | Field | |
|---|---|---|---|
| 0 | 8 | `size` | bytes |
| 8 | 8 | `blocks` | data blocks held |
| 16 | 16 | `atime` | time, below |
| 32 | 16 | `mtime` | |
| 48 | 16 | `ctime` | |
| 64 | 16 | `btime` | creation |
| 80 | 8 | `parent` | for a directory, what `..` names |
| 88 | 8 | `gen` | transaction group that last changed the inode |
| 96 | 4 | `mode` | the whole `st_mode`: type in bits 12–15, permissions in 0–11 |
| 100 | 4 | `uid` | |
| 104 | 4 | `gid` | |
| 108 | 4 | `nlink` | |
| 112 | 4 | `rdev_major` | Linux's device numbers |
| 116 | 4 | `rdev_minor` | |
| 120 | 4 | `flags` | below |
| 124 | 4 | — | zero |
| 128 | 32 | — | zero, reserved |

A **time** is 16 bytes: `int64` seconds since 1970-01-01 UTC (negative before
it), `uint32` nanoseconds (below 10⁹), `uint32` zero.

The **type** is `(mode >> 12) & 15`, and its values are Linux's `DT_*`: 1 FIFO,
2 character device, 4 directory, 6 block device, 8 regular file, 10 symbolic
link, 12 socket. A directory entry stores the same number.

**Flags** are Linux's `FS_*_FL` values: 0x8 sync, 0x10 immutable, 0x20
append-only, 0x40 no-dump, 0x80 no-atime, 0x10000 dirsync. The top three bits
are SchFS's own: 0x80000000 marks a **value object** (see attributes),
0x40000000 says the inode carries `system.posix_acl_access`, and 0x20000000
that a directory carries `system.posix_acl_default`. The two ACL bits are hints
kept beside the attributes; a reader that ignores them loses nothing but
speed.

`.` and `..` are not stored. A directory's `nlink` is 2 plus its number of
subdirectories. A **symbolic link**'s target is its data, `size` bytes, no NUL.
An inode with `nlink` 0 found at mount is an orphan — unlinked while open when
the machine stopped — and the mounting implementation frees it.

### Directory entries (24-byte header)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `objectid` |
| 8 | 8 | `index` |
| 16 | 2 | `namelen`, 1 – 255 |
| 18 | 1 | `type` (the `DT_*` value) |
| 19 | 1 | zero |
| 20 | 4 | zero |
| 24 | | `namelen` bytes of name, no NUL |

Each name is stored **twice**:

- under **DIRENT** (dir, 2, hash) — the record above, with the name, padded to
  a multiple of 8 bytes. Several names that hash alike share one key, their
  records packed end to end in one value. Lookup is a descent to the hash
  followed by a byte comparison of names.
- under **DIRINDEX** (dir, 9, index) — the same record, unpadded, alone.
  Readdir walks these in index order. Indexes 0 and 1 belong to `.` and `..`;
  real entries start at 2, and a new entry takes one more than the largest
  index the directory holds. An entry's index never changes while it exists,
  which makes it a stable readdir position (`d_off`).

The two must agree: every DIRENT record has a DIRINDEX twin with the same
`index`, and the reverse.

### Name hash

`hash(name)` is **SipHash-2-4** of the name bytes, keyed with the uberblock's
16-byte `hash_seed` (the first 8 bytes as k0, the next 8 as k1, both
little-endian), taken as a `uint64`. The same function, under the same key,
hashes attribute names and indexed values.

### Extent (32 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `disk_block`: first block of the run |
| 8 | 8 | `nblocks` |
| 16 | 8 | `gen`: transaction group that allocated it |
| 24 | 4 | `refs`: 1 unless the run has ever been shared |
| 28 | 4 | zero |

Keyed by the file block the run starts at. Runs do not overlap. File blocks with
no extent are a **hole** and read as zeros. Every data block in a run has a CSUM
record. `refs` is a hint; the true count of a shared run is its EXTREF record.

### Extent reference (16 bytes)

`uint64 nblocks`, `uint64 refs`, keyed by the run's first disk block. Present only
for a run more than one file shares; absence means one reference. A run's blocks
are free only when its last reference goes.

### Attributes (16-byte header)

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | `namelen`, 1 – 255 |
| 2 | 2 | `type`: 0 raw, 1 string, 2 int64, 3 time |
| 4 | 2 | `flags`: 0x1 = the value lives in an object |
| 6 | 2 | zero |
| 8 | 4 | `valuelen`: the value's true length, at most 65536 |
| 12 | 4 | zero |
| 16 | | the name, then the payload, the whole record padded to 8 bytes |

Names are Linux xattr names, namespace included (`user.mime_type`). Records whose
names hash alike share one ATTR key, packed end to end. POSIX ACLs are the
attributes `system.posix_acl_access` and `system.posix_acl_default`, in Linux's
xattr format (version 2 header, then `u16 tag, u16 perm, u32 id` entries).

The **payload** is the value itself when it is at most 512 bytes. A larger value
is the data of a **value object**: an inode with type regular file, mode 0,
`nlink` 1, flag 0x80000000, `parent` set to the owning object, and no name
anywhere. The payload is then that object's id, 8 bytes, and flag 0x1 is set.
Freeing an object frees its value objects.

### Index

INDEX (4, 5, 0) holds the list of indexed attribute names: each a length byte
followed by that many bytes. For each indexed name, INDEX
(hash(name), 5, hash(value)) holds a packed list of `uint64 objectid`,
`uint32 valuelen`, `uint32 0`, the value bytes, padded to 8 — every object that
carries exactly that value. Only inline values up to 255 bytes are indexed.

### Snapshot (96 bytes)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `root`: block number of the retained tree root |
| 8 | 8 | `root_generation` |
| 16 | 4 | `root_crc` |
| 20 | 4 | zero |
| 24 | 8 | `created`: the generation it was taken at |
| 32 | 64 | `name`, NUL-padded |

A snapshot is an earlier committed root that is kept. Its tree is read exactly
as the live one is; every block it reaches stays allocated until the record is
deleted. Names are 1 to 63 bytes, unique on the volume, never `.` or `..` and
never holding `/`. A volume holds at most **64** snapshots: a reader derives the
free map by walking every snapshot root, and one that finds more refuses the
volume rather than treat a snapshot's blocks as free.

A snapshot is taken of the *committed* tree -- a writer commits what it has
first, records the snapshot, and commits again -- because a root still being
built may have blocks rewritten in place in the open group.

## Writing safely

Whatever an implementation does in memory, what it writes must keep two rules:

1. **Nothing a committed uberblock can reach is overwritten.** New tree nodes
   and new data go to free blocks. A data block allocated in the open
   transaction group (its extent's `gen` equals that group) may be rewritten in
   place; any older one is copied and its extent split.
2. **The uberblock goes last.** Every block of the new tree, and every data block
   it names, is on stable storage before the uberblock that names it is written.
   Blocks freed by a group become reusable only after the uberblock that
   supersedes them is on stable storage.

A crash at any point then leaves either the previous committed state or the new
one.

## What a checker verifies

`tools/schfs_fsck --check` is the reference. Beyond node checksums, self-pointers
and key order:

- **Node layout.** Every leaf item lies inside its block and clear of the item
  array, the values together fit, and keys ascend strictly within a node and
  across the separators between nodes. A reader refuses a node that breaks
  this, even one whose checksum holds.
- **Records sit where lookups look.** An inode is at offset 0 of its object;
  checksums are under object 1, snapshots under 2, reference counts under 3;
  a DIRENT key's offset is its names' hash, an ATTR key's its names' hash, and
  a DIRINDEX record's stored index equals its key's offset.
- **Directories.** Every entry points at an inode of the type it claims; every
  DIRINDEX entry is found again by name through DIRENT, and the two sides hold
  the same names. A directory has exactly one name, and every object is
  reachable from the root.
- **Links.** A file's `nlink` is the number of names it has; a directory's is
  2 plus its subdirectories, and its `parent` is the directory that names it.
- **Extents.** Each lies inside the volume, inside its file's size, clear of
  the tree's own blocks, and does not overlap another extent of the same file.
  A run two extents reach is covered by a reference-count record counting at
  least that many, and both extents say `refs` ≥ 2. An inode's `blocks` is the
  sum of its extents.
- **Checksums.** Every block a live extent reaches has a CSUM record and
  matches it; no CSUM record names a block no extent reaches.
- **Space.** The free space derived from the tree matches the uberblock's count.

`schfs_fsck --repair` restores each of these that can be restored without a
second copy of the data; see [schfs.md](schfs.md#repair).
