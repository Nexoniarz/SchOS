// SPDX-License-Identifier: GPL-2.0-or-later
//
// SchFS maintenance on a mounted volume: snapshots by name, giving back the
// space a deleted snapshot held, and scrub.
//
// Compiled into SchOS's kernel, the FUSE driver and the host tools, like the
// rest of the library, so `schfs snapshot` and `schfs scrub` mean the same
// thing whichever system has the volume mounted.

#include "schfs_int.h"

#ifdef SCHFS_HOSTED
#include <string.h>
#else
#include "core/types.h"
#include "core/defs.h"
#endif

/* ------------------------------------------------------------------ */
/* Snapshots by name                                                   */
/* ------------------------------------------------------------------ */

int
schfs_snap_iterate(struct schfs_vol *v, struct schfs_cursor *c, uint64_t after,
                   int (*fn)(uint64_t id, const struct schfs_snap *sn, void *arg),
                   void *arg)
{
    (void)v;
    if (after == ~0ULL)
        return 0;
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_SNAP_OBJECTID, SCHFS_KEY_SNAP, after + 1);
    int r = schfs_cursor_seek(c, &k);
    if (r == -2)
        return -2;
    while (r == 0) {
        const struct schfs_key *got = schfs_cursor_key(c);
        if (!got || got->objectid != SCHFS_SNAP_OBJECTID ||
            got->type != SCHFS_KEY_SNAP)
            break;
        unsigned len;
        const struct schfs_snap *sn = schfs_cursor_val(c, &len);
        if (!sn || len != sizeof(*sn))
            return -2;
        // Copied out: the callback may use the volume, and with it the
        // cursor's block.
        struct schfs_snap copy = *sn;
        uint64_t id = got->offset;
        int s = fn(id, &copy, arg);
        if (s)
            return s;
        // Re-seek rather than step: fn may have moved the tree underneath.
        if (id == ~0ULL)
            break;
        schfs_mkkey(&k, SCHFS_SNAP_OBJECTID, SCHFS_KEY_SNAP, id + 1);
        r = schfs_cursor_seek(c, &k);
        if (r == -2)
            return -2;
    }
    return 0;
}

static int
snapname_eq(const struct schfs_snap *sn, const char *name, unsigned namelen)
{
    if (namelen >= SCHFS_SNAP_NAME_MAX)
        return 0;
    for (unsigned i = 0; i < namelen; i++)
        if (sn->name[i] != name[i])
            return 0;
    return sn->name[namelen] == 0;
}

struct snap_find {
    const char       *name;
    unsigned          namelen;
    uint64_t          id;
    uint64_t          max_id;
    uint64_t          count;
    struct schfs_snap sn;
    int               found;
};

static int
snapfind_one(uint64_t id, const struct schfs_snap *sn, void *arg)
{
    struct snap_find *f = arg;
    f->count++;
    if (id > f->max_id)
        f->max_id = id;
    if (!f->found && f->name && snapname_eq(sn, f->name, f->namelen)) {
        f->found = 1;
        f->id = id;
        f->sn = *sn;
    }
    return 0;
}

int
schfs_snap_lookup(struct schfs_vol *v, struct schfs_cursor *c, const char *name,
                  unsigned namelen, uint64_t *id, struct schfs_snap *out)
{
    struct snap_find f;
    memset(&f, 0, sizeof f);
    f.name = name;
    f.namelen = namelen;
    int r = schfs_snap_iterate(v, c, 0, snapfind_one, &f);
    if (r < 0)
        return r;
    if (!f.found)
        return -1;
    if (id)  *id = f.id;
    if (out) *out = f.sn;
    return 0;
}

int
schfs_snap_count(struct schfs_vol *v, struct schfs_cursor *c, uint64_t *count)
{
    struct snap_find f;
    memset(&f, 0, sizeof f);
    int r = schfs_snap_iterate(v, c, 0, snapfind_one, &f);
    if (r < 0)
        return r;
    *count = f.count;
    return 0;
}

int
schfs_snap_name_ok(const char *name, unsigned namelen)
{
    if (namelen == 0 || namelen >= SCHFS_SNAP_NAME_MAX)
        return 0;
    if (namelen == 1 && name[0] == '.')
        return 0;
    if (namelen == 2 && name[0] == '.' && name[1] == '.')
        return 0;
    for (unsigned i = 0; i < namelen; i++)
        if (name[i] == '/' || name[i] == 0)
            return 0;
    return 1;
}

int
schfs_snap_take(struct schfs_vol *v, const char *name, unsigned namelen,
                uint64_t *out_id)
{
    if (v->readonly)
        return -6;
    if (!schfs_snap_name_ok(name, namelen))
        return -7;
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    struct snap_find f;
    memset(&f, 0, sizeof f);
    f.name = name;
    f.namelen = namelen;
    int r = schfs_snap_iterate(v, &c, 0, snapfind_one, &f);
    if (r < 0)
        return r;
    if (f.found)
        return -8;
    // The space scan follows at most this many snapshot roots and refuses a
    // volume with more, so more must never be made.
    if (f.count >= SCHFS_SNAPS_MAX)
        return -3;
    if (f.max_id == ~0ULL)
        return -3;
    uint64_t id = f.max_id + 1;
    r = schfs_snap_create(v, id, name, namelen);
    if (r == 0 && out_id)
        *out_id = id;
    return r;
}

int
schfs_snap_remove(struct schfs_vol *v, const char *name, unsigned namelen)
{
    if (v->readonly)
        return -6;
    uint64_t id;
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    int r = schfs_snap_lookup(v, &c, name, namelen, &id, 0);
    if (r != 0)
        return r;
    return schfs_snap_delete(v, id);
}

// The free map again from the committed tree and the snapshots it names.
//
// A deleted snapshot's blocks are released by exactly this, which is what a
// mount does anyway -- the map is derived, never stored. Only correct straight
// after a commit, with nothing written since: then the tree in memory *is* the
// committed one and there are no deferred frees to lose.
int
schfs_vol_rederive(struct schfs_vol *v)
{
    if (v->readonly || !v->space.nblocks)
        return -6;
    if (v->space.pending)
        return -6;                   /* frees queued: not straight after a commit */

    // The scan refills the orphan list, which belongs to the mount that
    // already used it. Objects that are nameless now are open, not orphaned.
    int norph = v->norphans, more = v->orphans_more;
    schfs_space_reset(&v->space, v->total_blocks);
    int r = schfs_space_scan(v);
    v->norphans = norph;
    v->orphans_more = more;
    if (r != 0) {
        // Half a map would hand out blocks still in use. Nothing more is
        // written until the next mount derives it whole.
        v->readonly = 1;
        return -2;
    }
    v->free_blocks = v->space.free_blocks;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scrub                                                               */
/*                                                                     */
/* Every node of every tree is read from the device and checked in      */
/* full -- magic, self-pointer, level, item bounds, key order and the   */
/* checksum its parent holds -- bypassing the table of nodes already    */
/* proven, which would otherwise answer from memory. Every data block a */
/* checksum record names is read and checked too. A node that fails is  */
/* counted and its subtree skipped, and the walk carries on: one bad     */
/* block should not hide the rest.                                      */
/*                                                                     */
/* The walk stops after a budget of reads and leaves its position in    */
/* the caller's struct, as the first key it has not yet looked at. That */
/* is a stable position even in a tree that changes between steps.       */
/* ------------------------------------------------------------------ */

static void
scrub_bad(struct schfs_ioc_scrub *s, uint64_t blk, unsigned what)
{
    if (what == SCHFS_SCRUB_BAD_NODE)
        s->bad_nodes++;
    else
        s->bad_data++;
    if (s->nbad >= SCHFS_SCRUB_BAD_MAX)
        return;
    s->bad[s->nbad].block   = blk;
    s->bad[s->nbad].ino     = 0;
    s->bad[s->nbad].offset  = 0;
    s->bad[s->nbad].snap_id = s->snap_id;
    s->bad[s->nbad].what    = what;
    s->nbad++;
}

// One node, checked from scratch. `want_level` is -1 for a root, whose level
// nothing above it states.
static int
scrub_node(struct schfs_vol *v, uint64_t blk, uint32_t want_crc, int want_level,
           void *buf)
{
    if (blk < SCHFS_FIRST_BLOCK || blk >= v->total_blocks)
        return -2;
    if (v->dev.bread(v->dev.ctx, blk, buf) != 0)
        return -2;
    struct schfs_node_hdr *h = SCHFS_HDR(buf);
    if (h->magic != SCHFS_NODE_MAGIC || h->blocknr != blk)
        return -2;
    if (h->level > SCHFS_MAX_LEVEL)
        return -2;
    if (want_level >= 0 && h->level != want_level)
        return -2;
    if (h->level ? h->nritems > SCHFS_MAX_KPTR : h->nritems > SCHFS_MAX_ITEMS)
        return -2;
    uint32_t stored = h->crc;
    if (want_crc && stored != want_crc)
        return -2;
    h->crc = 0;
    uint32_t calc = schfs_crc32c(0, buf, SCHFS_BLKSIZE);
    h->crc = stored;
    if (calc != stored)
        return -2;

    int n = h->nritems;
    if (h->level) {
        const struct schfs_kptr *kp = SCHFS_KPTRS(buf);
        for (int i = 1; i < n; i++)
            if (schfs_key_cmp(&kp[i - 1].key, &kp[i].key) >= 0)
                return -2;
    } else {
        const struct schfs_item *it = SCHFS_ITEMS(buf);
        int items_end = (int)sizeof(struct schfs_node_hdr)
                      + n * (int)sizeof(struct schfs_item);
        for (int i = 0; i < n; i++) {
            if ((int)it[i].offset < items_end ||
                (uint64_t)it[i].offset + it[i].size > SCHFS_BLKSIZE)
                return -2;
            if (i && schfs_key_cmp(&it[i - 1].key, &it[i].key) >= 0)
                return -2;
        }
    }
    return 0;
}

static void
scrub_key_of(const struct schfs_ioc_scrub *s, struct schfs_key *k)
{
    schfs_mkkey(k, s->next_objectid, (uint8_t)s->next_type, s->next_offset);
}

static void
scrub_key_set(struct schfs_ioc_scrub *s, const struct schfs_key *k)
{
    s->next_objectid = k->objectid;
    s->next_offset   = k->offset;
    s->next_type     = k->type;
}

// The data blocks one leaf's checksum records name.
static void
scrub_leaf(struct schfs_vol *v, struct schfs_ioc_scrub *s, const void *leaf,
           const struct schfs_key *from, long *budget, void *dblk)
{
    const struct schfs_item *it = SCHFS_ITEMS(leaf);
    int n = SCHFS_HDR(leaf)->nritems;
    for (int i = 0; i < n; i++) {
        if (schfs_key_cmp(&it[i].key, from) < 0)
            continue;
        s->items++;
        if (it[i].key.type != SCHFS_KEY_CSUM ||
            it[i].key.objectid != SCHFS_CSUM_OBJECTID)
            continue;
        uint64_t blk = it[i].key.offset;
        uint32_t want;
        if (it[i].size != sizeof(want)) {
            scrub_bad(s, blk, SCHFS_SCRUB_BAD_DATA);
            continue;
        }
        memmove(&want, (const char *)leaf + it[i].offset, sizeof(want));
        (*budget)--;
        s->data_blocks++;
        if (blk < SCHFS_FIRST_BLOCK || blk >= v->total_blocks ||
            v->dev.bread(v->dev.ctx, blk, dblk) != 0 ||
            schfs_crc32c(0, dblk, SCHFS_BLKSIZE) != want)
            scrub_bad(s, blk, SCHFS_SCRUB_BAD_DATA);
    }
}

// Walk one tree from the saved position. 1 when it is finished, 0 when the
// budget ran out first.
static int
scrub_tree(struct schfs_vol *v, struct schfs_ioc_scrub *s, uint64_t root,
           uint32_t root_crc, long *budget, void *nb, void *dblk)
{
    struct {
        uint64_t nr;
        uint32_t crc;
        int      idx;                /* next child; -1 before the first visit */
        int      level;              /* what the parent says it must be */
        int      fresh;              /* not yet counted */
        // The range the parent files this node under: its first key must be
        // the separator, and every key below the next one.
        struct schfs_key lo, hi;
        int      has_lo, has_hi;
    } path[SCHFS_MAX_LEVEL + 1];

    struct schfs_key from;
    scrub_key_of(s, &from);

    int d = 0;
    path[0].nr = root;
    path[0].crc = root_crc;
    path[0].idx = -1;
    path[0].level = -1;
    path[0].fresh = 1;
    path[0].has_lo = path[0].has_hi = 0;

    for (;;) {
        (*budget)--;
        if (scrub_node(v, path[d].nr, path[d].crc, path[d].level, nb) != 0) {
            if (path[d].fresh)
                scrub_bad(s, path[d].nr, SCHFS_SCRUB_BAD_NODE);
            if (--d < 0)
                return 1;
            continue;                /* back to the parent, at its next child */
        }
        const struct schfs_node_hdr *h = SCHFS_HDR(nb);
        if (path[d].fresh && h->nritems) {
            const struct schfs_key *first = h->level ? &SCHFS_KPTRS(nb)[0].key
                                                     : &SCHFS_ITEMS(nb)[0].key;
            const struct schfs_key *last = h->level ? &SCHFS_KPTRS(nb)[h->nritems - 1].key
                                                    : &SCHFS_ITEMS(nb)[h->nritems - 1].key;
            if ((path[d].has_lo && schfs_key_cmp(first, &path[d].lo) != 0) ||
                (path[d].has_hi && schfs_key_cmp(last, &path[d].hi) >= 0)) {
                // Filed under the wrong range: lookups never find what it
                // holds. Counted as damage, and not walked.
                scrub_bad(s, path[d].nr, SCHFS_SCRUB_BAD_NODE);
                if (--d < 0)
                    return 1;
                continue;
            }
        }
        if (path[d].fresh) {
            s->nodes++;
            path[d].fresh = 0;
        }
        if (h->level == 0) {
            scrub_leaf(v, s, nb, &from, budget, dblk);
            if (--d < 0)
                return 1;
            continue;
        }
        const struct schfs_kptr *kp = SCHFS_KPTRS(nb);
        if (path[d].idx < 0) {
            // The child that could hold `from`: the last separator not past it.
            int i = 0;
            while (i + 1 < h->nritems && schfs_key_cmp(&kp[i + 1].key, &from) <= 0)
                i++;
            path[d].idx = i;
        }
        if (path[d].idx >= h->nritems) {
            if (--d < 0)
                return 1;
            continue;
        }
        if (d + 1 > SCHFS_MAX_LEVEL) {
            scrub_bad(s, path[d].nr, SCHFS_SCRUB_BAD_NODE);
            if (--d < 0)
                return 1;
            continue;
        }
        const struct schfs_kptr *k = &kp[path[d].idx];
        if (*budget <= 0) {
            // Resume at this child. Its separator is no greater than any key
            // it holds, and everything before it has been looked at.
            if (schfs_key_cmp(&k->key, &from) > 0)
                scrub_key_set(s, &k->key);
            return 0;
        }
        int ci = path[d].idx++;
        int lvl = h->level - 1;
        struct schfs_key lo = k->key, hi = k->key;
        int has_hi = 0;
        if (ci + 1 < h->nritems) {
            hi = kp[ci + 1].key;
            has_hi = 1;
        } else if (path[d].has_hi) {
            hi = path[d].hi;
            has_hi = 1;
        }
        d++;
        path[d].nr = k->blocknr;
        path[d].crc = k->crc;
        path[d].idx = -1;
        path[d].level = lvl;
        path[d].fresh = 1;
        path[d].lo = lo;
        path[d].has_lo = 1;
        path[d].hi = hi;
        path[d].has_hi = has_hi;
    }
}

// The next snapshot after `after`, or 0 and -1 if there is none.
struct snap_next { uint64_t id; struct schfs_snap sn; int found; };

static int
snapnext_one(uint64_t id, const struct schfs_snap *sn, void *arg)
{
    struct snap_next *n = arg;
    n->id = id;
    n->sn = *sn;
    n->found = 1;
    return 1;
}

// Which files the bad data blocks belong to: one pass over the live tree's
// extent records, in steps like the rest.
static int
scrub_resolve(struct schfs_vol *v, struct schfs_ioc_scrub *s, long *budget,
              void *nb)
{
    int want = 0;
    for (unsigned i = 0; i < s->nbad; i++)
        if (s->bad[i].what == SCHFS_SCRUB_BAD_DATA && !s->bad[i].ino)
            want = 1;
    if (!want)
        return 1;

    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, nb);
    struct schfs_key k;
    scrub_key_of(s, &k);
    int r = schfs_cursor_seek(&c, &k);
    while (r == 0) {
        const struct schfs_key *got = schfs_cursor_key(&c);
        if (!got)
            break;
        if (*budget <= 0) {
            scrub_key_set(s, got);
            return 0;
        }
        (*budget)--;
        unsigned len;
        const struct schfs_extent *e = schfs_cursor_val(&c, &len);
        if (got->type == SCHFS_KEY_EXTENT && e && len == sizeof(*e)) {
            for (unsigned i = 0; i < s->nbad; i++) {
                if (s->bad[i].what != SCHFS_SCRUB_BAD_DATA || s->bad[i].ino)
                    continue;
                uint64_t b = s->bad[i].block;
                if (b >= e->disk_block && b - e->disk_block < e->nblocks) {
                    s->bad[i].ino = got->objectid;
                    s->bad[i].offset = (got->offset + (b - e->disk_block))
                                     * SCHFS_BLKSIZE;
                }
            }
        }
        r = schfs_cursor_next(&c);
    }
    return r == -2 ? -2 : 1;
}

int
schfs_scrub_step(struct schfs_vol *v, struct schfs_ioc_scrub *s, long budget,
                 void *nb, void *dblk)
{
    if (s->magic == 0) {
        memset(s, 0, sizeof(*s));
        s->magic = SCHFS_SCRUB_MAGIC;
        s->phase = SCHFS_SCRUB_TREES;
        s->trees = 1;
    }
    if (s->magic != SCHFS_SCRUB_MAGIC || s->phase > SCHFS_SCRUB_DONE ||
        s->nbad > SCHFS_SCRUB_BAD_MAX || s->next_type > 255)
        return -7;

    // Enough to get from a root to a leaf and past it, so every step moves.
    if (budget < 64)
        budget = 64;

    while (budget > 0 && s->phase == SCHFS_SCRUB_TREES) {
        int done;
        if (s->snap_id == 0) {
            done = scrub_tree(v, s, v->tree.root, v->tree.root_crc, &budget,
                              nb, dblk);
        } else {
            struct schfs_cursor c;
            struct schfs_snap sn;
            schfs_cursor_init(&c, &v->tree, nb);
            int r = schfs_snap_get(v, &c, s->snap_id, &sn);
            if (r == -2)
                return -2;
            // Deleted since the last step: on to whatever follows it.
            done = r != 0 ? 1 : scrub_tree(v, s, sn.root, sn.root_crc, &budget,
                                           nb, dblk);
        }
        if (!done)
            break;
        // On to the next tree, from its first key.
        struct snap_next n;
        memset(&n, 0, sizeof n);
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, nb);
        if (schfs_snap_iterate(v, &c, s->snap_id, snapnext_one, &n) < 0)
            return -2;
        s->next_objectid = s->next_offset = 0;
        s->next_type = 0;
        if (n.found) {
            s->snap_id = n.id;
            s->trees++;
        } else {
            s->snap_id = 0;
            s->phase = SCHFS_SCRUB_RESOLVE;
        }
    }

    if (budget > 0 && s->phase == SCHFS_SCRUB_RESOLVE) {
        int r = scrub_resolve(v, s, &budget, nb);
        if (r < 0)
            return r;
        if (r == 1)
            s->phase = SCHFS_SCRUB_DONE;
    }
    return s->phase == SCHFS_SCRUB_DONE ? 0 : 1;
}

void
schfs_vol_info(struct schfs_vol *v, struct schfs_ioc_info *out)
{
    memset(out, 0, sizeof(*out));
    out->generation     = v->generation;
    out->total_blocks   = v->total_blocks;
    out->free_blocks    = v->space.nblocks ? v->space.free_blocks : v->free_blocks;
    out->reserve_blocks = v->space.reserve;
    out->next_objectid  = v->next_objectid;
    out->readonly       = (uint32_t)v->readonly;
    out->recovered      = (uint32_t)v->recovered;
    out->blocksize      = SCHFS_BLKSIZE;
    memmove(out->uuid, v->uuid, sizeof(out->uuid));
    memmove(out->label, v->label, sizeof(out->label));
    struct schfs_cursor c;
    schfs_cursor_init(&c, &v->tree, v->ctx.a);
    uint64_t n = 0;
    if (schfs_snap_count(v, &c, &n) == 0)
        out->snapshots = (uint32_t)n;
}
