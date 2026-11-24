// SPDX-License-Identifier: GPL-2.0-or-later
//
// SchFS's own ioctls: snapshots and scrub on a mounted volume.
//
// Shared by SchOS's kernel, SchFS's FUSE driver on Linux, and the `schfs`
// command that drives both, so one program manages a volume whichever system
// has it mounted. Issued on any descriptor on the volume -- the mount point is
// the natural one -- and the numbers are encoded the way Linux encodes them
// (_IOR/_IOW/_IOWR), because FUSE copies an ioctl's argument by the direction
// and size its number carries.
//
// Everything is fixed-size and holds no pointers: the same bytes cross
// SchOS's syscall boundary and FUSE's.

#ifndef UAPI_SCHFS_H
#define UAPI_SCHFS_H

#include <stdint.h>

#define SCHFS_IOC_MAGIC 0xB5

// Linux's _IOC layout: dir(2) size(14) type(8) nr(8), spelled out so the
// kernel needs no <sys/ioctl.h>.
#define SCHFS_IOC_(dir, nr, size) \
    ((uint32_t)(((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | \
                ((uint32_t)SCHFS_IOC_MAGIC << 8) | (uint32_t)(nr)))
#define SCHFS_IOC_W   1u
#define SCHFS_IOC_R   2u
#define SCHFS_IOC_RW  3u

#define SCHFS_SNAPNAME_MAX 64        /* SCHFS_SNAP_NAME_MAX, with the NUL */

// One snapshot. `name` is NUL-terminated, at most 63 bytes, and holds no '/'.
struct schfs_ioc_snap {
    uint64_t id;                     /* out */
    uint64_t created;                /* out: the transaction group it holds */
    char     name[SCHFS_SNAPNAME_MAX];
};                                   /* 80 bytes */

// A page of the snapshot list, in id order, starting after `after`.
#define SCHFS_IOC_SNAPS_PER_CALL 32
struct schfs_ioc_snaplist {
    uint64_t after;                  /* in: list ids greater than this */
    uint32_t count;                  /* out: entries filled */
    uint32_t more;                   /* out: 1 if there are more past these */
    struct schfs_ioc_snap snap[SCHFS_IOC_SNAPS_PER_CALL];
};                                   /* 2576 bytes */

// Scrub: re-read every metadata node and data block a volume holds -- the live
// tree and every snapshot -- and check each against its checksum, without the
// cache of nodes already proven. Done in steps so the volume stays usable: the
// caller starts with a zeroed struct and passes it back until `phase` is
// SCHFS_SCRUB_DONE. The position is carried by the caller, so the filesystem
// keeps no scrub state of its own; a struct it did not hand out is refused.
#define SCHFS_SCRUB_TREES   0        /* walking the trees */
#define SCHFS_SCRUB_RESOLVE 1        /* finding which files hold bad blocks */
#define SCHFS_SCRUB_DONE    2

#define SCHFS_SCRUB_BAD_MAX 16

struct schfs_ioc_scrub {
    // Position. Opaque to the caller.
    uint32_t phase;
    uint32_t magic;                  /* SCHFS_SCRUB_MAGIC once started */
    uint64_t snap_id;                /* tree being walked: 0 live, else a snapshot id */
    uint64_t next_objectid;          /* first key not yet looked at */
    uint64_t next_offset;
    uint32_t next_type;
    uint32_t pad0;

    // Results.
    uint64_t nodes;                  /* metadata nodes verified */
    uint64_t items;                  /* records looked at */
    uint64_t data_blocks;            /* data blocks read and verified */
    uint64_t bad_nodes;              /* nodes that failed; their subtrees were skipped */
    uint64_t bad_data;               /* data blocks whose checksum did not match */
    uint64_t trees;                  /* trees walked: the live one plus snapshots */
    uint32_t nbad;                   /* entries used in bad[] */
    uint32_t pad1;
    struct {
        uint64_t block;              /* disk block */
        uint64_t ino;                /* file holding it, 0 if none found (a snapshot's alone) */
        uint64_t offset;             /* byte offset in that file */
        uint64_t snap_id;            /* tree it was found in: 0 live */
        uint32_t what;               /* SCHFS_SCRUB_BAD_NODE or _DATA */
        uint32_t pad;
    } bad[SCHFS_SCRUB_BAD_MAX];
};

#define SCHFS_SCRUB_MAGIC     0x53637262u   /* "Scrb" */
#define SCHFS_SCRUB_BAD_NODE  1
#define SCHFS_SCRUB_BAD_DATA  2

// Volume facts, for `schfs info` on a mounted volume.
struct schfs_ioc_info {
    uint64_t generation;             /* last committed transaction group */
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t reserve_blocks;
    uint64_t next_objectid;
    uint32_t snapshots;
    uint32_t readonly;
    uint32_t recovered;              /* newer groups the mount had to skip */
    uint32_t blocksize;
    uint8_t  uuid[16];
    char     label[32];
};

#define SCHFS_IOC_SNAP_CREATE  SCHFS_IOC_(SCHFS_IOC_RW, 1, sizeof(struct schfs_ioc_snap))
#define SCHFS_IOC_SNAP_DELETE  SCHFS_IOC_(SCHFS_IOC_W,  2, sizeof(struct schfs_ioc_snap))
#define SCHFS_IOC_SNAP_LIST    SCHFS_IOC_(SCHFS_IOC_RW, 3, sizeof(struct schfs_ioc_snaplist))
#define SCHFS_IOC_SCRUB        SCHFS_IOC_(SCHFS_IOC_RW, 4, sizeof(struct schfs_ioc_scrub))
#define SCHFS_IOC_INFO         SCHFS_IOC_(SCHFS_IOC_R,  5, sizeof(struct schfs_ioc_info))

_Static_assert(sizeof(struct schfs_ioc_snap) == 80, "schfs_ioc_snap is ABI");
_Static_assert(sizeof(struct schfs_ioc_snaplist) == 2576, "schfs_ioc_snaplist is ABI");
_Static_assert(sizeof(struct schfs_ioc_scrub) < 16384, "an ioctl size has 14 bits");

#endif /* UAPI_SCHFS_H */
