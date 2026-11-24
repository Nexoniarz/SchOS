// SPDX-License-Identifier: GPL-2.0-or-later
//
// SchFS object layer, write side: create, link, unlink, rename, write,
// truncate.
//
// The same portable C as the read side, compiled both hosted (mkschfs) and
// freestanding (the kernel mount), so an image the tools produce and one the
// kernel produces come from a single implementation rather than two that agree
// by luck. Everything below is expressed as records in the one B-tree; there is
// no inode table, no directory block format and no bitmap to keep in step.
//
// Two rules run through the whole file.
//
// Nothing here may put a block on the stack. A SchFS block is 4096 bytes and so
// is the entire kernel stack, so every function borrows the volume's three
// scratch buffers (v->ctx) instead. Where a cursor is needed, ctx.a doubles as
// its buffer — which is safe only because no path below holds a cursor across a
// tree mutation, and every one of them copies what it needs out first.
//
// Nothing reachable from a committed root is ever overwritten. For tree blocks
// the B-tree enforces that; for *data* blocks it is enforced here, by
// schfs_extent.gen. A run allocated during the group being built may be written
// in place, because no published root can see it. Anything older is copied to a
// fresh block and the extent record split around it.

#include "schfs_int.h"

#ifdef SCHFS_HOSTED
#include <string.h>
#else
#include "core/types.h"
#include "core/defs.h"
#endif

/* ------------------------------------------------------------------ */
/* Inodes                                                              */
/* ------------------------------------------------------------------ */

uint64_t
schfs_alloc_objectid(struct schfs_vol *v)
{
    return v->next_objectid++;
}

/* ------------------------------------------------------------------ */
/* Snapshots                                                           */
/*                                                                     */
/* A snapshot is a tree root that is kept. Copy-on-write means the      */
/* blocks that root reaches are already immutable -- nothing overwrites */
/* a block a committed tree can reach -- so retaining one costs a       */
/* record, and keeping it alive is entirely schfs_space_scan's job.     */
/* ------------------------------------------------------------------ */

// Take a snapshot of the volume as it is committed *now*.
//
// The root recorded is the one in v->tree before this call, which is the
// committed state. It cannot be the root this call produces: adding the record
// rewrites the path to it under copy-on-write, so that root does not exist
// until afterwards, and a snapshot naming it would name a block nobody had
// written yet.
//
// The caller commits. Until it does, the record is not on disk and the
// snapshot does not exist -- which is the correct failure mode, because a
// snapshot that survived a crash while the tree it names did not would be a
// dangling root.
int
schfs_snap_create(struct schfs_vol *v, uint64_t id, const char *name,
                  unsigned namelen)
{
    schfs_cache_invalidate();

    if (namelen >= SCHFS_SNAP_NAME_MAX)
        return -1;
    if (v->tree.root_gen > v->generation || v->space.pending)
        return -2;                 /* commit the root before retaining it */

    struct schfs_snap sn;
    memset(&sn, 0, sizeof sn);
    sn.root            = v->tree.root;
    sn.root_crc        = v->tree.root_crc;
    sn.root_generation = v->tree.root_gen;
    sn.created         = v->tree.generation;
    for (unsigned i = 0; i < namelen; i++)
        sn.name[i] = name[i];

    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_SNAP_OBJECTID, SCHFS_KEY_SNAP, id);
    // Inserting the record can copy and retire nodes of the root it names.
    // Protect them before the insertion can enqueue any of those frees.
    unsigned flags = v->space.flags;
    uint64_t snap_gen = v->space.snap_gen;
    v->space.flags |= SCHFS_SPACE_RETAIN_ALL;
    if (sn.created > v->space.snap_gen)
        v->space.snap_gen = sn.created;
    int r = schfs_btree_insert(&v->tree, &v->ctx, &k, &sn, sizeof sn);
    if (r != 0) {
        v->space.flags = flags;
        v->space.snap_gen = snap_gen;
    }
    return r;
}

// Forget a snapshot. The blocks it was holding are not freed here: they stop
// being reachable, and the next derivation at mount simply does not mark them.
// That is the whole deletion -- there is no reference count to decrement,
// because there never was one.
int
schfs_snap_delete(struct schfs_vol *v, uint64_t id)
{
    schfs_cache_invalidate();
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_SNAP_OBJECTID, SCHFS_KEY_SNAP, id);
    int r = schfs_btree_delete(&v->tree, &v->ctx, &k);
    if (r != 0)
        return r;

    // Keep retaining. Another snapshot may hold the same old blocks, and only
    // the walk at mount knows which remain -- so until then the allocator stays
    // conservative, which is the safe direction. This used to clear the flag,
    // the unsafe one: deleting one of two snapshots let the other's blocks be
    // freed, handed out and overwritten.
    return 0;
}

int
schfs_inode_put(struct schfs_vol *v, uint64_t ino, const struct schfs_inode *in)
{
    schfs_cache_invalidate();   /* any write can stale the read caches in obj.c */
    struct schfs_key k;
    schfs_mkkey(&k, ino, SCHFS_KEY_INODE, 0);
    return schfs_btree_insert(&v->tree, &v->ctx, &k, in, sizeof(*in));
}

// Read an inode using the volume's own scratch block. Every mutation below is a
// read-modify-write of one of these, and each one that took a cursor buffer
// from its caller was one more place to get the aliasing rules wrong.
static int
inode_load(struct schfs_vol *v, uint64_t ino, struct schfs_inode *out)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    return schfs_inode_get(v, &c, ino, out);
}

/* ------------------------------------------------------------------ */
/* Directory entries                                                   */
/*                                                                     */
/* One key per name hash, holding a packed list of records, because two */
/* names in a directory can hash the same and the second insert would   */
/* otherwise silently replace the first.                                */
/* ------------------------------------------------------------------ */

// Load the packed list for `name`'s hash into v->dirbuf. Returns its length, or
// 0 if there is no such key, or a negative error.
static int
dirlist_load(struct schfs_vol *v, uint64_t dir, const char *name,
             unsigned namelen, struct schfs_key *k)
{
    schfs_mkkey(k, dir, SCHFS_KEY_DIRENT, schfs_namehash(v, name, namelen));

    unsigned len = sizeof(v->dirbuf);
    int r = schfs_btree_lookup(&v->tree, &v->ctx, k, v->dirbuf, &len);
    if (r == -2)
        return -2;
    if (r != 0)
        return 0;
    if (len > sizeof(v->dirbuf))
        return -2;                   /* stored value larger than can exist */
    return (int)len;
}

// Offset of `name` within the packed list, or -1 if absent, -2 if malformed.
static int
dirlist_find(const char *list, unsigned len, const char *name, unsigned namelen)
{
    for (unsigned off = 0; off + sizeof(struct schfs_dirent_rec) <= len; ) {
        const struct schfs_dirent_rec *d =
            (const struct schfs_dirent_rec *)(list + off);
        unsigned step = SCHFS_DIRENT_LEN(d->namelen);
        if (step == 0 || off + step > len)
            return -2;
        if (d->namelen == namelen &&
            memcmp(list + off + sizeof(*d), name, namelen) == 0)
            return (int)off;
        off += step;
    }
    return -1;
}

// The index the next entry in `dir` gets: one past the highest it holds, or
// the first real one. One lookup_le, and nothing stored that could disagree.
static int
dirindex_next(struct schfs_vol *v, uint64_t dir, uint64_t *out)
{
    struct schfs_key k;
    schfs_mkkey(&k, dir, SCHFS_KEY_DIRINDEX, ~0ULL);

    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    int r = schfs_btree_lookup_le(&c, &k);
    if (r == -2)
        return -2;
    const struct schfs_key *got = r == 0 ? schfs_cursor_key(&c) : 0;
    if (got && got->objectid == dir && got->type == SCHFS_KEY_DIRINDEX) {
        if (got->offset == ~0ULL)
            return -3;               /* 2^64 names created in one directory */
        *out = got->offset + 1;
    } else {
        *out = SCHFS_DIRINDEX_FIRST;
    }
    return 0;
}

int
schfs_dir_add(struct schfs_vol *v, uint64_t dir, const char *name,
              unsigned namelen, uint64_t child, uint16_t type)
{
    schfs_cache_invalidate();   /* any write can stale the read caches in obj.c */
    if (namelen == 0 || namelen > SCHFS_NAME_MAX)
        return -1;

    uint64_t index;
    int r = dirindex_next(v, dir, &index);
    if (r != 0)
        return r;

    struct schfs_key k;
    int got = dirlist_load(v, dir, name, namelen, &k);
    if (got < 0)
        return got;
    unsigned len = (unsigned)got;

    // Reject a duplicate outright. Without this, adding a name twice produces a
    // directory with two entries that lookup can never tell apart.
    int at = dirlist_find(v->dirbuf, len, name, namelen);
    if (at == -2)
        return -2;
    if (at >= 0)
        return -1;

    unsigned add = SCHFS_DIRENT_LEN(namelen);
    if (len + add > sizeof(v->dirbuf))
        return -4;                   /* collision list will not fit in one item */

    struct schfs_dirent_rec *d = (struct schfs_dirent_rec *)(v->dirbuf + len);
    memset(d, 0, add);
    d->objectid = child;
    d->index    = index;
    d->type     = (uint8_t)type;
    d->namelen  = (uint16_t)namelen;
    memmove(v->dirbuf + len + sizeof(*d), name, namelen);

    r = schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len + add);
    if (r != 0)
        return r;

    // The readdir twin: the same record alone, under its index. Rebuilt from
    // the arguments rather than copied out of dirbuf, which the insert above
    // may have used as split scratch.
    struct schfs_key ik;
    schfs_mkkey(&ik, dir, SCHFS_KEY_DIRINDEX, index);
    memset(v->dirbuf, 0, add);
    d = (struct schfs_dirent_rec *)v->dirbuf;
    d->objectid = child;
    d->index    = index;
    d->type     = (uint8_t)type;
    d->namelen  = (uint16_t)namelen;
    memmove(v->dirbuf + sizeof(*d), name, namelen);
    return schfs_btree_insert(&v->tree, &v->ctx, &ik, v->dirbuf,
                              (unsigned)sizeof(*d) + namelen);
}

int
schfs_dir_del(struct schfs_vol *v, uint64_t dir, const char *name,
              unsigned namelen)
{
    schfs_cache_invalidate();   /* any write can stale the read caches in obj.c */
    if (namelen == 0 || namelen > SCHFS_NAME_MAX)
        return -1;

    struct schfs_key k;
    int got = dirlist_load(v, dir, name, namelen, &k);
    if (got < 0)
        return got;
    unsigned len = (unsigned)got;
    if (len == 0)
        return -1;

    int at = dirlist_find(v->dirbuf, len, name, namelen);
    if (at == -2)
        return -2;
    if (at < 0)
        return -1;

    const struct schfs_dirent_rec *d =
        (const struct schfs_dirent_rec *)(v->dirbuf + at);
    uint64_t index = d->index;
    unsigned step = SCHFS_DIRENT_LEN(d->namelen);
    memmove(v->dirbuf + at, v->dirbuf + at + step, len - (unsigned)at - step);
    len -= step;

    // An emptied list means the key itself goes, not a zero-length value: a key
    // that exists with nothing in it would make the directory scan stop on a
    // record readdir cannot describe.
    int r = len == 0 ? schfs_btree_delete(&v->tree, &v->ctx, &k)
                     : schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len);
    if (r != 0)
        return r;

    struct schfs_key ik;
    schfs_mkkey(&ik, dir, SCHFS_KEY_DIRINDEX, index);
    r = schfs_btree_delete(&v->tree, &v->ctx, &ik);
    // A missing twin is damage, but the name is gone either way and fsck
    // reports the mismatch; failing the unlink would strand the name instead.
    return r == -1 ? 0 : r;
}

int
schfs_dir_empty(struct schfs_vol *v, uint64_t dir)
{
    struct schfs_key start;
    schfs_mkkey(&start, dir, SCHFS_KEY_DIRENT, 0);

    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    int r = schfs_cursor_seek(&c, &start);
    if (r == -2)
        return -2;
    if (r != 0)
        return 1;                    /* nothing at or after: empty */

    const struct schfs_key *got = schfs_cursor_key(&c);
    if (!got)
        return 1;
    return (got->objectid == dir && got->type == SCHFS_KEY_DIRENT) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* Data-block checksums                                                */
/*                                                                     */
/* Tree nodes carry their checksum in their parent's pointer. Data      */
/* blocks have no parent, so theirs live under one reserved object id,  */
/* exactly as btrfs keeps a checksum tree.                              */
/* ------------------------------------------------------------------ */

static int
csum_put(struct schfs_vol *v, uint64_t dblk, const void *data)
{
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_CSUM_OBJECTID, SCHFS_KEY_CSUM, dblk);
    uint32_t c = schfs_crc32c(0, data, SCHFS_BLKSIZE);
    return schfs_btree_insert(&v->tree, &v->ctx, &k, &c, sizeof(c));
}

static int
csum_del(struct schfs_vol *v, uint64_t dblk)
{
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_CSUM_OBJECTID, SCHFS_KEY_CSUM, dblk);
    int r = schfs_btree_delete(&v->tree, &v->ctx, &k);
    return r == -1 ? 0 : r;          /* absent is not a failure */
}

/* ------------------------------------------------------------------ */
/* Extent references                                                   */
/*                                                                     */
/* How many files point at a run of blocks. Only shared runs have a     */
/* record; absence means one reference. See SCHFS_EXTREF_OBJECTID.      */
/* ------------------------------------------------------------------ */

// Find the reference record *covering* `dblk`, which is not necessarily one
// keyed at it.
//
// This is the whole subtlety of the extent tree. A record is keyed by the block
// a run was allocated at, but a file's extent may point into the middle of that
// run -- splitting a shared extent around a written block leaves a tail whose
// first block is several into the run. Looking up by that block finds nothing,
// and "nothing" means "unshared", so the tail would be freed while another file
// still reached it. Every lookup therefore has to be a range query.
//
// Returns 1 and fills `out` (and `*runstart`) if a record covers dblk, 0 if
// none does -- meaning one reference -- or -2 on corruption.
static int
extref_find(struct schfs_vol *v, uint64_t dblk, uint64_t *runstart,
            struct schfs_extref *out)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);

    struct schfs_key probe;
    schfs_mkkey(&probe, SCHFS_EXTREF_OBJECTID, SCHFS_KEY_EXTREF, dblk);
    int r = schfs_btree_lookup_le(&c, &probe);
    if (r == -2)
        return -2;
    if (r != 0)
        return 0;

    const struct schfs_key *got = schfs_cursor_key(&c);
    unsigned vlen;
    const struct schfs_extref *found =
        (const struct schfs_extref *)schfs_cursor_val(&c, &vlen);
    if (!got || !found)
        return 0;
    if (got->objectid != SCHFS_EXTREF_OBJECTID || got->type != SCHFS_KEY_EXTREF)
        return 0;
    if (vlen != sizeof(*out))
        return -2;
    if (dblk >= got->offset + found->nblocks)
        return 0;                    /* the nearest record ends before dblk */

    if (runstart) *runstart = got->offset;
    *out = *found;
    return 1;
}

static int
extref_put(struct schfs_vol *v, uint64_t dblk, const struct schfs_extref *e)
{
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_EXTREF_OBJECTID, SCHFS_KEY_EXTREF, dblk);
    return schfs_btree_insert(&v->tree, &v->ctx, &k, e, sizeof(*e));
}

static int
extref_del(struct schfs_vol *v, uint64_t dblk)
{
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_EXTREF_OBJECTID, SCHFS_KEY_EXTREF, dblk);
    int r = schfs_btree_delete(&v->tree, &v->ctx, &k);
    return r == -1 ? 0 : r;          /* absent is not a failure */
}

// One more file now points at the run covering `dblk`. `nblocks` is used only
// when no record exists yet, to record the run's length.
static int
extref_inc(struct schfs_vol *v, uint64_t dblk, uint64_t nblocks)
{
    struct schfs_extref e;
    uint64_t start = dblk;
    int have = extref_find(v, dblk, &start, &e);
    if (have == -2)
        return -2;

    if (have == 0) {
        // First share: the run went from one holder to two, and this is where a
        // record starts existing. `nblocks` is recorded now and never changed,
        // because it is the length of the *run as allocated* -- see extref_dec.
        e.nblocks = nblocks;
        e.refs    = 2;
    } else {
        e.refs++;
    }
    return extref_put(v, start, &e);
}

// One fewer holder. Returns 1 if the run is now unreferenced, filling *nblocks
// with the length to release; 0 if somebody still holds it; negative on error.
//
// The record survives down to one holder rather than being deleted at that
// point, which is the subtle part. A file that shares a run may later be
// truncated inside it, leaving its extent record describing a *shorter* run
// than was allocated. If the record vanished at one reference, the last holder
// would free only as much as its own shortened record described and the tail
// would leak. Keeping the record keeps the original length, so the final
// release frees exactly what was allocated.
static int
extref_dec(struct schfs_vol *v, uint64_t dblk, uint64_t *runstart,
           uint64_t *nblocks)
{
    struct schfs_extref e;
    uint64_t start = dblk;
    int have = extref_find(v, dblk, &start, &e);
    if (have == -2)
        return -2;
    if (have == 0) {
        *runstart = dblk;
        *nblocks  = 0;               /* no record: the caller's own view is it */
        return 1;
    }

    *runstart = start;
    if (e.refs <= 1) {
        *nblocks = e.nblocks;
        int r = extref_del(v, start);
        return r == 0 ? 1 : r;
    }
    e.refs--;
    *nblocks = e.nblocks;
    int r = extref_put(v, start, &e);
    return r == 0 ? 0 : r;
}

/* ------------------------------------------------------------------ */
/* Extents                                                             */
/* ------------------------------------------------------------------ */

static int
extent_put(struct schfs_vol *v, uint64_t ino, uint64_t fblk,
           const struct schfs_extent *e)
{
    struct schfs_key k;
    schfs_mkkey(&k, ino, SCHFS_KEY_EXTENT, fblk);
    return schfs_btree_insert(&v->tree, &v->ctx, &k, e, sizeof(*e));
}

static int
extent_del(struct schfs_vol *v, uint64_t ino, uint64_t fblk)
{
    struct schfs_key k;
    schfs_mkkey(&k, ino, SCHFS_KEY_EXTENT, fblk);
    int r = schfs_btree_delete(&v->tree, &v->ctx, &k);
    return r == -1 ? 0 : r;
}

// The extent covering file block `fblk`, if any. Extents are keyed by the file
// block they start at, so the record governing block B is the last one at or
// before (ino, EXTENT, B). Returns 1 and fills *start and *e, 0 for a hole, -2
// on corruption.
static int
extent_find(struct schfs_vol *v, uint64_t ino, uint64_t fblk,
            uint64_t *start, struct schfs_extent *e)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);

    struct schfs_key probe;
    schfs_mkkey(&probe, ino, SCHFS_KEY_EXTENT, fblk);
    int r = schfs_btree_lookup_le(&c, &probe);
    if (r == -2)
        return -2;
    if (r != 0)
        return 0;

    const struct schfs_key *got = schfs_cursor_key(&c);
    unsigned vlen;
    const struct schfs_extent *found =
        (const struct schfs_extent *)schfs_cursor_val(&c, &vlen);
    if (!got || !found)
        return 0;
    // lookup_le happily lands on some other object's records; so does a sparse
    // file whose first extent starts past this block.
    if (got->objectid != ino || got->type != SCHFS_KEY_EXTENT)
        return 0;
    if (vlen != sizeof(*e))
        return -2;
    if (fblk >= got->offset + found->nblocks)
        return 0;

    *start = got->offset;
    *e     = *found;
    return 1;
}

// The last extent record belonging to `ino`, or 0 if it has none.
static int
extent_last(struct schfs_vol *v, uint64_t ino, uint64_t *start,
            struct schfs_extent *e)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);

    struct schfs_key probe;
    schfs_mkkey(&probe, ino, SCHFS_KEY_EXTENT, ~0ULL);
    int r = schfs_btree_lookup_le(&c, &probe);
    if (r == -2)
        return -2;
    if (r != 0)
        return 0;

    const struct schfs_key *got = schfs_cursor_key(&c);
    unsigned vlen;
    const struct schfs_extent *found =
        (const struct schfs_extent *)schfs_cursor_val(&c, &vlen);
    if (!got || !found)
        return 0;
    if (got->objectid != ino || got->type != SCHFS_KEY_EXTENT)
        return 0;
    if (vlen != sizeof(*e))
        return -2;

    *start = got->offset;
    *e     = *found;
    return 1;
}

// Record a newly allocated single block, merging it into the preceding extent
// when the two are adjacent both in the file and on the disk.
//
// This is what keeps extents worth having. Sequential writes get consecutive
// blocks from the allocator, so without merging a one-megabyte file carries 256
// extent records instead of one, and the tree ends up mostly describing where
// the data is rather than holding it.
static int
extent_grow(struct schfs_vol *v, uint64_t ino, uint64_t fblk,
            const struct schfs_extent *e)
{
    if (fblk > 0) {
        uint64_t pstart;
        struct schfs_extent p;
        int m = extent_find(v, ino, fblk - 1, &pstart, &p);
        if (m == -2)
            return -2;
        if (m == 1 &&
            pstart + p.nblocks == fblk &&
            p.disk_block + p.nblocks == e->disk_block &&
            p.refs == e->refs && p.gen == e->gen) {
            p.nblocks++;
            return extent_put(v, ino, pstart, &p);
        }
    }
    return extent_put(v, ino, fblk, e);
}

// Release a run of data blocks and the checksum records that describe them.
//
// A run somebody else still points at is not released, only dropped: the
// reference count in the extent tree decides, because this file's own copy of
// `refs` cannot be decremented by the other holder.
//
// Note the asymmetry with a partial release. A file whose extent is being
// truncated in the middle releases only the tail, but the reference count is
// per *run*, not per block -- so a shared run is only ever dropped whole. That
// is why extent_release consults the count using the run's first block, and why
// a partial free of a shared run leaves the blocks alone: they are still
// reachable through the other file, in their entirety.
static int
extent_release(struct schfs_vol *v, const struct schfs_extent *e,
               uint64_t first, uint64_t n)
{
    struct schfs_extref xr;
    uint64_t runstart = 0;
    int shared = extref_find(v, e->disk_block, &runstart, &xr);
    if (shared == -2)
        return -2;

    // Nothing has ever cloned this run, so this file is the only holder and may
    // release exactly what it was asked to -- a whole run or the tail of one.
    // This is the path every ordinary file takes.
    if (shared == 0) {
        for (uint64_t i = 0; i < n; i++) {
            int r = csum_del(v, first + i);
            if (r != 0)
                return r;
            v->dev.bfree(v->dev.ctx, first + i, e->gen);
        }
        return 0;
    }

    // Shared. A partial release means this file is keeping the head of the run,
    // so its record still points into it and the reference stands: the blocks
    // stay, because the other holder reaches all of them anyway.
    if (first != e->disk_block || n != e->nblocks)
        return 0;

    uint64_t runlen = 0;
    int last = extref_dec(v, e->disk_block, &runstart, &runlen);
    if (last < 0)
        return last;
    if (!last)
        return 0;                    /* somebody else still points at it */

    // Freed from the run's own start and for its allocated length, not from
    // this file's view of it -- which may be a slice several blocks in.
    if (runlen == 0) {
        runstart = e->disk_block;
        runlen   = e->nblocks;
    }
    for (uint64_t i = 0; i < runlen; i++) {
        int r = csum_del(v, runstart + i);
        if (r != 0)
            return r;
        v->dev.bfree(v->dev.ctx, runstart + i, e->gen);
    }
    return 0;
}

static int extents_drop_from(struct schfs_vol *v, uint64_t ino,
                             struct schfs_inode *in, uint64_t from);

static int
incomplete_extent_update(struct schfs_vol *v)
{
    v->tree.write_failed = 1;
    return -2;
}

// Share one file's data with another, without copying any of it.
//
// The reflink. `dst` must be an existing object; whatever it held is released
// first. Afterwards both files name the same blocks, both are ordinary writable
// files, and the first write to either copies only the run it touches -- which
// is what copy-on-write already does for the tree and now does for data.
//
// The whole operation is metadata: one extent record per run in the source,
// duplicated, plus a reference record per run. Cloning a gigabyte costs the
// same as cloning a byte.
//
// Both sides' extent records are updated, not just the destination's. The
// per-record `refs` is the hint the write path consults before rewriting a run
// in place; leaving the source saying "mine alone" would let a later write to
// the source scribble over the clone.
int
schfs_file_reflink(struct schfs_vol *v, uint64_t src, uint64_t dst)
{
    struct schfs_inode si, di;
    struct schfs_cursor c;

    if (src == dst)
        return -1;

    schfs_cache_invalidate();

    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    if (schfs_inode_get(v, &c, src, &si) != 0)
        return -1;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    if (schfs_inode_get(v, &c, dst, &di) != 0)
        return -1;
    if (schfs_itype(&si) != SCHFS_T_FILE || schfs_itype(&di) != SCHFS_T_FILE)
        return -1;

    // The destination starts empty. Doing this first means a failure part way
    // through leaves a short file rather than one holding a mixture.
    int fr;
    if ((fr = extents_drop_from(v, dst, &di, 0)) != 0)
        goto fail;
    di.blocks = 0;

    // Walk the source by file block. Not with a cursor held across the loop:
    // every iteration inserts records, which rewrites the very nodes a cursor
    // would be standing on.
    uint64_t fblk = 0;
    uint64_t nblk = (si.size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;

    while (fblk < nblk) {
        uint64_t start;
        struct schfs_extent e;
        int m = extent_find(v, src, fblk, &start, &e);
        if (m == -2) {
            fr = -2;
            goto fail;
        }
        if (m == 0) {
            fblk++;                  /* a hole: nothing to share */
            continue;
        }

        int r = extref_inc(v, e.disk_block, e.nblocks);
        if (r != 0) {
            fr = -2;
            goto fail;
        }

        // Both sides now say "shared", so neither will rewrite the run in
        // place. 2 rather than a real count: it is only ever compared with 1.
        struct schfs_extent se = e;
        se.refs = 2;
        if (extent_put(v, src, start, &se) != 0) {
            fr = -2;
            goto fail;
        }
        if (extent_put(v, dst, start, &se) != 0) {
            fr = -2;
            goto fail;
        }

        di.blocks += e.nblocks;
        fblk = start + e.nblocks;
    }

    di.size = si.size;
    di.gen  = v->tree.generation;
    return schfs_inode_put(v, dst, &di);

fail:
    // Part of the clone is done -- the destination's old data at least is
    // gone -- so its inode is written to say what it now holds before the
    // error goes back. Returning straight away left its block count at what
    // it held before (fsstress on a full volume).
    di.gen = v->tree.generation;
    schfs_inode_put(v, dst, &di);
    return fr;
}

// Drop everything from file block `from` onward. Used by truncate and by the
// deletion of an object.
static int
extents_drop_from(struct schfs_vol *v, uint64_t ino, struct schfs_inode *in,
                  uint64_t from)
{
    for (;;) {
        uint64_t start;
        struct schfs_extent e;
        int m = extent_last(v, ino, &start, &e);
        if (m == -2)
            return -2;
        if (m == 0)
            return 0;                /* no extents left */
        if (start + e.nblocks <= from)
            return 0;                /* nothing beyond the cut */

        // The mapping must stop naming the blocks before their checksums
        // or allocations can be released. A later failure leaves an
        // incomplete group that must not be committed.
        if (start >= from) {
            int r = extent_del(v, ino, start);
            if (r != 0)
                return r;
            if (extent_release(v, &e, e.disk_block, e.nblocks) != 0)
                return incomplete_extent_update(v);
            if (in->blocks >= e.nblocks)
                in->blocks -= e.nblocks;
            continue;                /* there may be earlier ones too */
        }

        // The cut falls inside this run: keep its head, release its tail.
        uint64_t keep = from - start;
        uint64_t tail = e.nblocks - keep;
        struct schfs_extent head = e;
        head.nblocks = keep;
        int r = extent_put(v, ino, start, &head);
        if (r != 0)
            return r;
        if (extent_release(v, &e, e.disk_block + keep, tail) != 0)
            return incomplete_extent_update(v);
        if (in->blocks >= tail)
            in->blocks -= tail;
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* File data                                                           */
/* ------------------------------------------------------------------ */

int
schfs_file_reserve(struct schfs_vol *v, uint64_t ino, uint64_t nblocks)
{
    if (nblocks == 0)
        return 0;

    // Take the whole run before touching the tree.
    //
    // This is what makes extents worth having when the final size is already
    // known. Allocating a data block, then inserting its extent record -- which
    // itself allocates blocks for the copy-on-write path -- then allocating the
    // next data block interleaves metadata with data, so consecutive file
    // blocks are never physically adjacent. Grabbing the run up front keeps it
    // contiguous and a whole file becomes one record.
    if (schfs_space_low(&v->space, 1, nblocks))
        return -3;

    uint64_t first;
    if (v->dev.balloc_run) {
        first = v->dev.balloc_run(v->dev.ctx, nblocks);
        if (first == 0)
            return -3;
    } else {
        first = v->dev.balloc(v->dev.ctx);
        if (first == 0)
            return -3;
        uint64_t prev = first;
        for (uint64_t i = 1; i < nblocks; i++) {
            uint64_t b = v->dev.balloc(v->dev.ctx);
            if (b == 0)
                return -3;
            if (b != prev + 1)
                return -2;           /* allocator is not handing out a run */
            prev = b;
        }
    }

    struct schfs_extent e;
    memset(&e, 0, sizeof(e));
    e.disk_block = first;
    e.nblocks    = nblocks;
    e.refs       = 1;
    e.gen        = v->tree.generation;

    // Deliberately does not touch the inode. Re-reading and rewriting it here
    // costs two extra tree inserts per file, and every insert copies its whole
    // path. The caller knows the block count before it writes the inode the
    // first time, so it sets in.blocks there instead.
    return extent_put(v, ino, 0, &e);
}

// Where the next write to file block `fblk` should land.
struct wblk {
    uint64_t disk;      // block to write
    int      fresh;     // a block that did not exist before
};

// `reserve_ok`: a truncation zeroing the tail of its last block may dip into
// the metadata reserve, as deletes may. Writing new data may not.
static int
block_for_write(struct schfs_vol *v, uint64_t ino, uint64_t fblk,
                struct wblk *w, void *partial, int reserve_ok)
{
    uint64_t start;
    struct schfs_extent e;
    int m = extent_find(v, ino, fblk, &start, &e);
    if (m == -2)
        return -2;

    if (m == 0) {
        if (!reserve_ok && schfs_space_low(&v->space, 1, 1))
            return -3;
        uint64_t d = v->dev.balloc(v->dev.ctx);
        if (d == 0)
            return -3;

        struct schfs_extent ne;
        memset(&ne, 0, sizeof(ne));
        ne.disk_block = d;
        ne.nblocks    = 1;
        ne.refs       = 1;
        ne.gen        = v->tree.generation;

        int r = extent_grow(v, ino, fblk, &ne);
        if (r != 0) {
            v->dev.bfree(v->dev.ctx, d, ne.gen);
            return r;
        }

        w->disk = d;
        w->fresh = 1;
        if (partial)
            memset(partial, 0, SCHFS_BLKSIZE);
        return 0;
    }

    uint64_t old = e.disk_block + (fblk - start);
    if (partial) {
        // Copy-on-write may remove the old checksum along with the old
        // mapping. Verify the source while both are still in the tree.
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        if (schfs_data_read(v, &c, old, partial) != 0)
            return -2;
    }

    // Allocated by the group being built, and owned outright: no published root
    // can reach it, so it may simply be overwritten.
    if (e.gen == v->tree.generation && e.refs == 1) {
        w->disk = old;
        w->fresh = 0;
        return 0;
    }

    // Otherwise copy this one block out of the run, and split the record around
    // it: a head covering what came before, the new block, and a tail covering
    // what came after. No deletion is needed — when the block being replaced is
    // the run's first, the middle record simply overwrites the original key.
    if (!reserve_ok && schfs_space_low(&v->space, 1, 1))
        return -3;
    uint64_t nd = v->dev.balloc(v->dev.ctx);
    if (nd == 0)
        return -3;

    if (fblk > start) {
        struct schfs_extent head = e;
        head.nblocks = fblk - start;
        int r = extent_put(v, ino, start, &head);
        if (r != 0) {
            v->dev.bfree(v->dev.ctx, nd, v->tree.generation);
            return r;
        }
    }
    {
        struct schfs_extent mid;
        memset(&mid, 0, sizeof(mid));
        mid.disk_block = nd;
        mid.nblocks    = 1;
        mid.refs       = 1;
        mid.gen        = v->tree.generation;
        int r = extent_put(v, ino, fblk, &mid);
        if (r != 0) {
            if (fblk > start)
                return incomplete_extent_update(v);
            v->dev.bfree(v->dev.ctx, nd, v->tree.generation);
            return r;
        }
    }
    if (fblk + 1 < start + e.nblocks) {
        struct schfs_extent tail = e;
        tail.disk_block = e.disk_block + (fblk + 1 - start);
        tail.nblocks    = start + e.nblocks - (fblk + 1);
        if (extent_put(v, ino, fblk + 1, &tail) != 0)
            return incomplete_extent_update(v);
    }

    // Account for what the split did to the old run.
    //
    // The reference count on a shared run is "how many file-extent records
    // point into it", so a split that leaves a head *and* a tail has added a
    // reference, not kept one. Getting this wrong is invisible until every
    // holder is deleted and the run is either freed while still in use or
    // never freed at all -- the second is what happened first, leaking four
    // blocks per split.
    {
        int pieces = (fblk > start ? 1 : 0)
                   + (fblk + 1 < start + e.nblocks ? 1 : 0);

        struct schfs_extref xr;
        uint64_t runstart = 0;
        int shared = extref_find(v, e.disk_block, &runstart, &xr);
        if (shared == -2)
            return incomplete_extent_update(v);

        if (shared) {
            if (pieces == 2) {
                if (extref_inc(v, e.disk_block, e.nblocks) != 0)
                    return incomplete_extent_update(v);
            } else if (pieces == 0) {
                // A one-block run, entirely replaced: this file's only
                // reference to it is gone.
                uint64_t runlen = 0;
                int last = extref_dec(v, e.disk_block, &runstart, &runlen);
                if (last < 0)
                    return incomplete_extent_update(v);
                if (last) {
                    if (runlen == 0) {
                        runstart = e.disk_block;
                        runlen   = e.nblocks;
                    }
                    for (uint64_t i = 0; i < runlen; i++) {
                        int rr = csum_del(v, runstart + i);
                        if (rr != 0)
                            return incomplete_extent_update(v);
                        v->dev.bfree(v->dev.ctx, runstart + i, e.gen);
                    }
                }
            }
            // The replaced block itself is never freed here: it is part of a
            // run somebody else still reaches in full.
        } else {
            // The block just replaced rejoins the free map at the next commit,
            // not now: until then the committed tree still points at it and a
            // crash lands there.
            int r = extent_release(v, &e, old, 1);
            if (r != 0)
                return incomplete_extent_update(v);
        }
    }

    w->disk = nd;
    w->fresh = 0;
    return 0;
}

// Once an extent refers to this block, both its bytes and its checksum must
// be recorded before the open group can be published.
static int
write_data_block(struct schfs_vol *v, uint64_t disk, const void *data)
{
    schfs_vcache_forget(&v->dev, disk);
    if (v->dev.bwrite(v->dev.ctx, disk, data) == 0 && csum_put(v, disk, data) == 0)
        return 0;
    return incomplete_extent_update(v);
}

long
schfs_file_write(struct schfs_vol *v, uint64_t ino, uint64_t off,
                 const void *buf, unsigned n, void *dblk)
{
    if (v->tree.write_failed)
        return -2;
    schfs_cache_invalidate();   /* any write can stale the read caches in obj.c */
    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r != 0)
        return r;

    const char *src  = (const char *)buf;
    unsigned    done = 0;

    while (done < n) {
        uint64_t at    = off + done;
        uint64_t fblk  = at / SCHFS_BLKSIZE;
        unsigned inblk = (unsigned)(at % SCHFS_BLKSIZE);
        unsigned want  = SCHFS_BLKSIZE - inblk;
        if (want > n - done)
            want = n - done;

        struct wblk w;
        // Whole-block writes replace every byte and need no source read.
        void *partial = want == SCHFS_BLKSIZE ? NULL : dblk;
        r = block_for_write(v, ino, fblk, &w, partial, 0);
        // Out of room, at a block boundary and before anything for this block
        // was touched: keep what was written, as a short write, and record it
        // in the inode. Returning the error alone left those blocks in the
        // tree past an end of file nothing had moved.
        if (r == -3 && done > 0)
            break;
        if (r != 0)
            goto fail;
        if (w.fresh)
            in.blocks++;

        memmove((char *)dblk + inblk, src + done, want);

        r = write_data_block(v, w.disk, dblk);
        if (r != 0)
            goto fail;

        done += want;
    }

    if (off + done > in.size)
        in.size = off + done;
    in.gen = v->tree.generation;
    r = schfs_inode_put(v, ino, &in);
    if (r != 0)
        return r;
    return (long)done;

fail:
    // A block this call allocated is already in the file's extents, so the
    // inode is written anyway, its count and size saying what is there; only
    // then is the error reported. Returning straight away left the count short
    // of the extents.
    if (off + done > in.size)
        in.size = off + done;
    in.gen = v->tree.generation;
    schfs_inode_put(v, ino, &in);
    return r;
}

int
schfs_file_append(struct schfs_vol *v, uint64_t ino, const void *buf,
                  unsigned n, void *dblk)
{
    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r != 0)
        return r == -1 ? -2 : r;

    long got = schfs_file_write(v, ino, in.size, buf, n, dblk);
    if (got < 0)
        return (int)got;
    return got == (long)n ? 0 : -2;
}

int
schfs_file_truncate(struct schfs_vol *v, uint64_t ino, uint64_t size,
                    void *dblk)
{
    if (v->tree.write_failed)
        return -2;
    schfs_cache_invalidate();   /* any write can stale the read caches in obj.c */
    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r != 0)
        return r;

    if (size < in.size) {
        uint64_t keep = (size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;
        r = extents_drop_from(v, ino, &in, keep);
        // Out of room part way, on a volume filled to its reserve: what was
        // dropped is gone, and the inode must say so (see fail below).
        if (r != 0)
            goto fail;

        // Whole blocks past the new end are gone; the block the new size falls
        // *inside* has to have its tail zeroed. It is tempting not to bother,
        // since a read stops at in.size and can never see those bytes — but
        // truncating down and then growing again is required to read back
        // zeros, and without this it reads back whatever the file used to hold.
        unsigned tail = (unsigned)(size % SCHFS_BLKSIZE);
        if (tail != 0) {
            uint64_t fblk = size / SCHFS_BLKSIZE;
            uint64_t start;
            struct schfs_extent e;
            int m = extent_find(v, ino, fblk, &start, &e);
            if (m == -2) {
                r = -2;
                goto fail;
            }
            if (m == 1) {            /* a hole is already zeros */
                struct wblk w;
                r = block_for_write(v, ino, fblk, &w, dblk, 1);
                if (r != 0)
                    goto fail;
                if (w.fresh)
                    in.blocks++;
                memset((char *)dblk + tail, 0, SCHFS_BLKSIZE - tail);
                r = write_data_block(v, w.disk, dblk);
                if (r != 0)
                    goto fail;
            }
        }
    }
    // Growing needs nothing at all: the range with no extent records reads back
    // as zeros, which is a sparse file for free.

    in.size = size;
    in.gen  = v->tree.generation;
    return schfs_inode_put(v, ino, &in);

fail:
    // The extents past the new end are already gone: the inode says so, and
    // takes the new size, before the error goes back -- or its block count
    // stays at what it held before (fsstress on a full volume).
    in.size = size;
    in.gen  = v->tree.generation;
    schfs_inode_put(v, ino, &in);
    return r;
}

// Release an object entirely: its data, its checksums and its inode record.
int
schfs_object_free(struct schfs_vol *v, uint64_t ino)
{
    // Invalidated on the way in and on the way out. inode_load below puts the
    // inode into the read cache, and the deletes that follow do not go through
    // schfs_inode_put, so without the second call the cache went on returning
    // an object that no longer existed -- and the extent cache another file's
    // blocks, once they were reused.
    schfs_cache_invalidate();
    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r == -1)
        return 0;                    /* already gone */
    if (r != 0)
        return r;

    r = extents_drop_from(v, ino, &in, 0);
    if (r != 0)
        return r;

    // Attributes go with their object. v1 left them behind: every deleted file
    // that carried an xattr left its records -- and its index entries, which a
    // query would then return -- in the tree for good. A value object has no
    // attributes of its own, so this does not recurse beyond one level.
    if (!(in.flags & SCHFS_I_XVALUE)) {
        r = schfs_attr_drop_all(v, ino);
        if (r != 0)
            return r;
    }

    struct schfs_key k;
    schfs_mkkey(&k, ino, SCHFS_KEY_INODE, 0);
    r = schfs_btree_delete(&v->tree, &v->ctx, &k);
    schfs_cache_invalidate();
    return r == -1 ? 0 : r;
}

/* ------------------------------------------------------------------ */
/* Namespace                                                           */
/* ------------------------------------------------------------------ */

// A directory's link count is 2 (itself and its own ".") plus one per
// subdirectory, because each subdirectory's ".." points back at it. Neither
// entry is stored, but the count still has to match what POSIX tools expect or
// "find -type d" prunes real directories and du walks the tree wrongly.
static int
parent_nlink_adjust(struct schfs_vol *v, uint64_t dir, int delta)
{
    struct schfs_inode in;
    int r = inode_load(v, dir, &in);
    if (r != 0)
        return r;
    if (delta < 0 && in.nlink < (uint32_t)(-delta))
        return -2;
    in.nlink = (uint32_t)((int64_t)in.nlink + delta);
    return schfs_inode_put(v, dir, &in);
}

int
schfs_create(struct schfs_vol *v, uint64_t dir, const char *name,
             unsigned namelen, uint32_t mode, uint32_t rdev_major,
             uint32_t rdev_minor, const struct schfs_timespec *now,
             uint64_t *out_ino)
{
    if (namelen == 0 || namelen > SCHFS_NAME_MAX)
        return -1;
    uint16_t type = (uint16_t)((mode >> 12) & 15);
    if (type == 0)
        return -1;

    struct schfs_inode parent;
    int r = inode_load(v, dir, &parent);
    if (r != 0)
        return r;
    if (schfs_itype(&parent) != SCHFS_T_DIR)
        return -1;

    uint64_t ino = schfs_alloc_objectid(v);

    struct schfs_inode in;
    memset(&in, 0, sizeof(in));
    in.parent     = dir;
    in.mode       = mode;
    in.nlink      = type == SCHFS_T_DIR ? 2 : 1;
    in.rdev_major = rdev_major;
    in.rdev_minor = rdev_minor;
    if (now)
        in.atime = in.mtime = in.ctime = in.btime = *now;
    in.gen        = v->tree.generation;

    r = schfs_inode_put(v, ino, &in);
    if (r != 0)
        return r;

    // The entry goes in last, so a failure leaves an unreferenced object rather
    // than a name pointing at nothing. Neither survives a crash — none of this
    // is visible until the transaction commits — but an unreachable inode is
    // the harmless one of the two if a later step in the same group fails.
    r = schfs_dir_add(v, dir, name, namelen, ino, type);
    if (r != 0)
        return r;

    if (type == SCHFS_T_DIR) {
        r = parent_nlink_adjust(v, dir, +1);
        if (r != 0)
            return r;
    }

    if (out_ino)
        *out_ino = ino;
    return 0;
}

int
schfs_link(struct schfs_vol *v, uint64_t dir, const char *name,
           unsigned namelen, uint64_t ino)
{
    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r != 0)
        return r;
    // Directories are not hard-linkable. Allowing it makes cycles possible, and
    // a cycle turns every recursive walk into an infinite one.
    if (schfs_itype(&in) == SCHFS_T_DIR || (in.flags & SCHFS_I_XVALUE))
        return -1;

    r = schfs_dir_add(v, dir, name, namelen, ino, schfs_itype(&in));
    if (r != 0)
        return r;

    in.nlink++;
    return schfs_inode_put(v, ino, &in);
}

int
schfs_unlink(struct schfs_vol *v, uint64_t dir, const char *name,
             unsigned namelen)
{
    uint64_t ino;
    uint16_t type;

    {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        int r = schfs_dir_lookup(v, &c, dir, name, namelen, &ino, &type);
        if (r != 0)
            return r;
    }

    struct schfs_inode in;
    int r = inode_load(v, ino, &in);
    if (r != 0)
        return r;

    if (schfs_itype(&in) == SCHFS_T_DIR) {
        int e = schfs_dir_empty(v, ino);
        if (e == -2)
            return -2;
        if (e == 0)
            return -5;               /* directory not empty */
    }

    r = schfs_dir_del(v, dir, name, namelen);
    if (r != 0)
        return r;

    if (schfs_itype(&in) == SCHFS_T_DIR) {
        r = parent_nlink_adjust(v, dir, -1);
        if (r != 0)
            return r;
        return schfs_object_free(v, ino);
    }

    if (in.nlink > 1) {
        in.nlink--;
        return schfs_inode_put(v, ino, &in);
    }
    return schfs_object_free(v, ino);
}

int
schfs_rename(struct schfs_vol *v, uint64_t olddir, const char *oldname,
             unsigned oldlen, uint64_t newdir, const char *newname,
             unsigned newlen)
{
    uint64_t ino;
    uint16_t type;

    {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        int r = schfs_dir_lookup(v, &c, olddir, oldname, oldlen, &ino, &type);
        if (r != 0)
            return r;
    }

    // Renaming a directory into its own subtree would detach that subtree from
    // the root and leave it reachable only from itself. Walking up from the new
    // parent is the cheap way to catch it, since every directory records its
    // own parent.
    if (type == SCHFS_T_DIR && newdir != olddir) {
        uint64_t up = newdir;
        for (int i = 0; i <= SCHFS_MAX_LEVEL * 8 && up != 0; i++) {
            if (up == ino)
                return -1;
            struct schfs_inode t;
            if (inode_load(v, up, &t) != 0)
                break;
            if (up == v->root_objectid)
                break;
            up = t.parent;
        }
    }

    // A target that already exists is replaced, which means removing it first —
    // and refusing when that would silently discard a non-empty directory.
    {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        uint64_t victim;
        if (schfs_dir_lookup(v, &c, newdir, newname, newlen, &victim, 0) == 0) {
            if (victim == ino)
                return 0;            /* renaming a name onto itself */
            int r = schfs_unlink(v, newdir, newname, newlen);
            if (r != 0)
                return r;
        }
    }

    int r = schfs_dir_add(v, newdir, newname, newlen, ino, type);
    if (r != 0)
        return r;
    r = schfs_dir_del(v, olddir, oldname, oldlen);
    if (r != 0)
        return r;

    if (newdir != olddir) {
        if (type == SCHFS_T_DIR) {
            // ".." is synthesised from the inode's parent field, so moving a
            // directory means rewriting that field and moving the link its ".."
            // contributes to each parent's count.
            struct schfs_inode in;
            r = inode_load(v, ino, &in);
            if (r != 0)
                return r;
            in.parent = newdir;
            r = schfs_inode_put(v, ino, &in);
            if (r != 0)
                return r;
            r = parent_nlink_adjust(v, olddir, -1);
            if (r != 0)
                return r;
            r = parent_nlink_adjust(v, newdir, +1);
            if (r != 0)
                return r;
        }
    }
    return 0;
}
