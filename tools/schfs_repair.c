// SPDX-License-Identifier: GPL-2.0-or-later
//
// schfs_fsck --repair: put a damaged SchFS volume right.
//
// Included by schfs_fsck.c, after the library, so it reaches the library's
// static helpers (scrub_node, scan_root, vol_from_uber, extent_put, csum_put)
// instead of copying them.
//
// Copy-on-write means a crash never needs this: the newest uberblock whose
// tree reads back is a consistent filesystem, and a mount takes it. What
// remains is damage -- a block the disk lost or garbled, or a bug that wrote
// a wrong record -- and that is what this mends, in three tiers:
//
//   1. Open as a mount would. A damaged newest tree is stepped over to the
//      newest whole one, and the repair commits it, so the step is permanent.
//   2. If no root opens because a *snapshot's* tree is damaged, the live tree
//      is kept and the damaged snapshots are dropped.
//   3. If no live tree reads whole, the newest one is salvaged: every record
//      in every leaf that still reads is copied into a fresh tree, beside the
//      data, which is never moved.
//
// Then the records are made to agree with one another, in passes until a pass
// finds nothing: directories whose two halves disagree are rebuilt, links are
// counted again, objects nothing names go to /lost+found (or, if nothing ever
// named them, are freed), extents that overlap or run off the volume are
// dropped, shared runs get the reference counts that keep them from being
// freed under another file, and checksum records are made to match the data
// they describe. Data whose checksum does not match is reported and left: a
// single disk has no second copy to repair it from.

#include <fcntl.h>

static int  RP_VERBOSE = 1;
static long RP_FIXES;          /* changes made, across every pass */
static long RP_DATA_BAD;       /* data blocks that failed their checksum */
static long RP_LOST;           /* records salvage could not reach */

// A dry run: what --check uses. Every write lands in memory instead of on the
// image, so the repair runs whole and only reports what it would change.
static int  RP_DRY;

#define RFIX(...) do { RP_FIXES++; if (RP_VERBOSE) { printf(RP_DRY ? "  problem: " : "  fix: "); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ------------------------------------------------------------------ */
/* A writable image                                                    */
/* ------------------------------------------------------------------ */

struct ovl { uint64_t blk; char *data; };
static struct ovl *OVL;
static size_t NOVL, COVL;

static struct ovl *
ovl_slot(uint64_t b, int make)
{
    if (make && (NOVL + 1) * 2 > COVL) {
        size_t nc = COVL ? COVL * 2 : 4096;
        struct ovl *n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < COVL; i++)
            if (OVL[i].data) {
                size_t h = (OVL[i].blk * 0x9e3779b97f4a7c15ULL) & (nc - 1);
                while (n[h].data) h = (h + 1) & (nc - 1);
                n[h] = OVL[i];
            }
        free(OVL);
        OVL = n;
        COVL = nc;
    }
    if (!COVL) return NULL;
    size_t h = (b * 0x9e3779b97f4a7c15ULL) & (COVL - 1);
    while (OVL[h].data && OVL[h].blk != b) h = (h + 1) & (COVL - 1);
    if (OVL[h].data) return &OVL[h];
    if (!make) return NULL;
    OVL[h].blk = b;
    OVL[h].data = malloc(SCHFS_BLKSIZE);
    NOVL++;
    return &OVL[h];
}

static int
rp_read(void *ctx, uint64_t b, void *buf)
{
    struct ovl *o = RP_DRY ? ovl_slot(b, 0) : NULL;
    if (o) {
        memcpy(buf, o->data, SCHFS_BLKSIZE);
        return 0;
    }
    return img_read(ctx, b, buf);
}

static int
rp_write(void *ctx, uint64_t b, const void *buf)
{
    struct imgdev *d = ctx;
    if (b >= d->nblocks)
        return -1;
    if (RP_DRY) {
        memcpy(ovl_slot(b, 1)->data, buf, SCHFS_BLKSIZE);
        return 0;
    }
    if (fseeko(d->f, (off_t)b * SCHFS_BLKSIZE, SEEK_SET) != 0)
        return -1;
    return fwrite(buf, 1, SCHFS_BLKSIZE, d->f) == SCHFS_BLKSIZE ? 0 : -1;
}

static int
rp_flush(void *ctx)
{
    struct imgdev *d = ctx;
    if (RP_DRY)
        return 0;
    if (fflush(d->f) != 0)
        return -1;
    return fsync(fileno(d->f)) == 0 ? 0 : -1;
}

static uint64_t rp_alloc(void *ctx) { (void)ctx; return schfs_vol_alloc(&VOL); }
static uint64_t rp_run(void *ctx, uint64_t n) { (void)ctx; return schfs_vol_alloc_run(&VOL, n); }
static void     rp_free(void *ctx, uint64_t b, uint64_t g) { (void)ctx; schfs_vol_free(&VOL, b, g); }

static void
rp_bdev(struct schfs_bdev *bd)
{
    memset(bd, 0, sizeof(*bd));
    bd->ctx        = &IMG;
    bd->bread      = rp_read;
    bd->bwrite     = rp_write;
    bd->balloc     = rp_alloc;
    bd->balloc_run = rp_run;
    bd->bfree      = rp_free;
    bd->bflush     = rp_flush;
}

/* ------------------------------------------------------------------ */
/* Walking a tree that may be damaged                                  */
/* ------------------------------------------------------------------ */

// Every node reachable from `root`, checked in full; a node that fails is
// counted and what lies below it skipped. `leaf_fn` sees each good leaf and
// `node_fn` each good node's block number. Returns the number of bad nodes.
static long
rp_walk(uint64_t root, uint32_t root_crc,
        void (*leaf_fn)(const void *leaf, void *arg),
        void (*node_fn)(uint64_t blk, void *arg), void *arg)
{
    static char nb[SCHFS_BLKSIZE];
    struct { uint64_t nr; uint32_t crc; int idx, level; } path[SCHFS_MAX_LEVEL + 1];
    long bad = 0;
    int d = 0;
    path[0].nr = root; path[0].crc = root_crc; path[0].idx = 0; path[0].level = -1;
    for (;;) {
        if (scrub_node(&VOL, path[d].nr, path[d].crc, path[d].level, nb) != 0) {
            if (path[d].idx == 0)
                bad++;
            if (--d < 0)
                return bad;
            continue;
        }
        const struct schfs_node_hdr *h = SCHFS_HDR(nb);
        if (path[d].idx == 0 && node_fn)
            node_fn(path[d].nr, arg);
        if (h->level == 0) {
            if (leaf_fn)
                leaf_fn(nb, arg);
            if (--d < 0)
                return bad;
            continue;
        }
        if (path[d].idx >= h->nritems || d + 1 > SCHFS_MAX_LEVEL) {
            if (--d < 0)
                return bad;
            continue;
        }
        const struct schfs_kptr *k = &SCHFS_KPTRS(nb)[path[d].idx++];
        int lvl = h->level - 1;
        d++;
        path[d].nr = k->blocknr; path[d].crc = k->crc; path[d].idx = 0; path[d].level = lvl;
    }
}

/* ------------------------------------------------------------------ */
/* Tiers 2 and 3: when no root opens                                   */
/* ------------------------------------------------------------------ */

struct salv {
    FILE    *spill;            /* records copied out: key, len, value */
    long     items;
    uint64_t maxobj;
    int      snaps;
};

static void
salv_mark(uint64_t blk, void *arg) { (void)arg; schfs_space_mark(&VOL.space, blk, 1); }

static void
salv_leaf(const void *leaf, void *arg)
{
    struct salv *s = arg;
    const struct schfs_item *it = SCHFS_ITEMS(leaf);
    for (int i = 0; i < SCHFS_HDR(leaf)->nritems; i++) {
        const void *val = (const char *)leaf + it[i].offset;
        // A snapshot of a volume this damaged names a tree nobody can vouch
        // for. Dropped, and said so.
        if (it[i].key.type == SCHFS_KEY_SNAP) {
            s->snaps++;
            continue;
        }
        if (it[i].key.type == SCHFS_KEY_EXTENT && it[i].size == sizeof(struct schfs_extent)) {
            const struct schfs_extent *e = val;
            if (e->disk_block >= SCHFS_FIRST_BLOCK && e->nblocks &&
                e->disk_block + e->nblocks <= VOL.total_blocks)
                schfs_space_mark(&VOL.space, e->disk_block, e->nblocks);
        }
        if (it[i].key.objectid >= SCHFS_FIRST_OBJECTID && it[i].key.objectid > s->maxobj)
            s->maxobj = it[i].key.objectid;
        uint32_t len = it[i].size;
        fwrite(&it[i].key, sizeof it[i].key, 1, s->spill);
        fwrite(&len, sizeof len, 1, s->spill);
        fwrite(val, 1, len, s->spill);
        s->items++;
    }
}

static void
count_leaf(const void *leaf, void *arg) { *(long *)arg += SCHFS_HDR(leaf)->nritems; }

// Find the newest uberblock whose checksum holds, older than `below`.
static int
newest_uber(uint64_t below, struct schfs_uberblock *out, int *slot)
{
    int best = -1;
    uint64_t gen = 0;
    for (int i = 0; i < SCHFS_UBER_COUNT; i++) {
        if (rp_read(&IMG, SCHFS_UBER_START + i, CTX_B) != 0)
            continue;
        struct schfs_uberblock *u = (struct schfs_uberblock *)CTX_B;
        enum uber_state st = uber_check(u);
        if (st != UBER_OK && st != UBER_RO)
            continue;
        if (u->generation >= below)
            continue;
        if (best < 0 || u->generation > gen) {
            best = i;
            gen = u->generation;
            memcpy(out, u, sizeof(*out));
        }
    }
    *slot = best;
    return best < 0 ? -1 : 0;
}

static int
open_damaged(struct schfs_bdev *bd, int salvage_only)
{
    static struct schfs_uberblock u;
    int slot;
    uint64_t below = ~0ULL;

    // Tier 2: the newest live tree that reads whole, whatever its snapshots.
    while (!salvage_only && newest_uber(below, &u, &slot) == 0) {
        below = u.generation;
        memset(&VOL, 0, sizeof VOL);
        VOL.dev = *bd;
        VOL.dev.vcache = VOL.vcache;
        VOL.ctx = CTX;
        vol_from_uber(&VOL, &u, slot);
        if (rp_walk(VOL.tree.root, VOL.tree.root_crc, NULL, NULL, NULL) != 0)
            continue;
        if (schfs_space_init(&VOL.space, VOL.total_blocks, img_palloc, img_pfree) != 0)
            return -1;
        struct snap_roots sr;
        memset(&sr, 0, sizeof sr);
        if (scan_root(&VOL, VOL.tree.root, VOL.tree.root_crc, &sr) != 0)
            return -1;
        printf("  the live tree of generation %llu reads whole\n",
               (unsigned long long)VOL.generation);
        // Each snapshot whose tree reads whole keeps its blocks; one that
        // does not is dropped. A partial walk of a bad one has marked some
        // blocks in use, which costs nothing but space until the next mount.
        uint64_t drop[SNAP_ROOTS_MAX];
        int ndrop = 0;
        for (int i = 0; i < sr.n; i++)
            if (scan_root(&VOL, sr.nr[i], sr.crc[i], 0) != 0)
                drop[ndrop++] = sr.nr[i];
        VOL.readonly = 0;
        VOL.free_blocks = VOL.space.free_blocks;
        schfs_index_reload(&VOL);
        for (int i = 0; i < ndrop; i++) {
            struct schfs_key k;
            struct schfs_cursor c;
            schfs_mkkey(&k, SCHFS_SNAP_OBJECTID, SCHFS_KEY_SNAP, 0);
            schfs_cursor_init(&c, &VOL.tree, CURBLK);
            int r = schfs_cursor_seek(&c, &k);
            while (r == 0) {
                const struct schfs_key *got = schfs_cursor_key(&c);
                unsigned len;
                const struct schfs_snap *sn = schfs_cursor_val(&c, &len);
                if (!got || got->type != SCHFS_KEY_SNAP || got->objectid != SCHFS_SNAP_OBJECTID)
                    break;
                if (sn && len == sizeof *sn && sn->root == drop[i]) {
                    uint64_t id = got->offset;
                    RFIX("snapshot '%.63s' has a damaged tree: dropped", sn->name);
                    schfs_snap_delete(&VOL, id);
                    break;
                }
                r = schfs_cursor_next(&c);
            }
        }
        return schfs_vol_commit(&VOL);
    }

    // Tier 3: salvage the newest tree the ring still names.
    if (newest_uber(~0ULL, &u, &slot) != 0) {
        fprintf(stderr, "  no uberblock is intact: nothing names a tree to salvage\n");
        return -1;
    }
    memset(&VOL, 0, sizeof VOL);
    VOL.dev = *bd;
    VOL.dev.vcache = VOL.vcache;
    VOL.ctx = CTX;
    vol_from_uber(&VOL, &u, slot);
    if (schfs_space_init(&VOL.space, VOL.total_blocks, img_palloc, img_pfree) != 0)
        return -1;
    if (!salvage_only)
        printf("  no tree reads whole; salvaging generation %llu\n",
               (unsigned long long)VOL.generation);

    struct salv s;
    memset(&s, 0, sizeof s);
    s.spill = tmpfile();
    if (!s.spill) { perror("tmpfile"); return -1; }
    // What the old tree still reaches is left alone, so a second attempt has
    // it to work from; the data its extents name is kept, because it is
    // never moved.
    long bad = rp_walk(VOL.tree.root, VOL.tree.root_crc, salv_leaf, salv_mark, &s);
    RP_LOST = bad;
    printf("  %ld records copied out; %ld damaged node%s and what was under them lost\n",
           s.items, bad, bad == 1 ? "" : "s");
    if (s.snaps)
        RFIX("%d snapshot record%s of the damaged volume dropped", s.snaps, s.snaps == 1 ? "" : "s");

    VOL.readonly = 0;
    if (schfs_btree_create(&VOL.tree, &VOL.dev, &VOL.ctx) != 0) {
        fprintf(stderr, "  no room for a new tree\n");
        return -1;
    }
    rewind(s.spill);
    static char val[SCHFS_BLKSIZE];
    struct schfs_key k;
    uint32_t len;
    long put = 0;
    while (fread(&k, sizeof k, 1, s.spill) == 1 && fread(&len, sizeof len, 1, s.spill) == 1) {
        if (len > sizeof val || fread(val, 1, len, s.spill) != len)
            break;
        if (schfs_btree_insert(&VOL.tree, &VOL.ctx, &k, val, len) == 0)
            put++;
    }
    fclose(s.spill);
    RFIX("the tree was rebuilt from %ld salvaged records", put);
    if (VOL.next_objectid <= s.maxobj)
        VOL.next_objectid = s.maxobj + 1;
    VOL.free_blocks = VOL.space.free_blocks;
    schfs_index_reload(&VOL);
    return schfs_vol_commit(&VOL);
}

/* ------------------------------------------------------------------ */
/* Tier 4: records that disagree                                       */
/* ------------------------------------------------------------------ */

struct r_ino { uint64_t ino; struct schfs_inode in; int ok; int reached; uint64_t parent; uint32_t links, subdirs; int xref; };
struct r_ent { uint64_t dir, child, index, hash; uint16_t namelen; uint8_t type; uint8_t side; char *name; };
struct r_ext { uint64_t ino, fblk, disk, n; uint32_t refs; int drop; };
struct r_csum { uint64_t blk; uint32_t crc; };
struct r_ref { uint64_t start, n, refs; };
struct r_attr { uint64_t ino, obj, hash; char *name; uint16_t namelen, type; uint32_t vallen; char *val; };

static struct r_ino  *RI;  static long NRI, CRI;
static struct r_ent  *RE;  static long NRE, CRE;
static struct r_ext  *RX;  static long NRX, CRX;
static struct r_csum *RC;  static long NRC, CRC_;
static struct r_ref  *RR;  static long NRR, CRR;
static struct r_attr *RA;  static long NRA, CRA;
static struct schfs_key *RDEL; static long NRDEL, CRDEL;   /* keys to delete */
static uint64_t *ROWNERLESS; static long NROWN, CROWN;      /* attr keys' owners gone */

#define PUSH(arr, n, cap, v) do { if ((n) == (cap)) { (cap) = (cap) ? (cap) * 2 : 256; \
    (arr) = realloc((arr), (size_t)(cap) * sizeof(*(arr))); if (!(arr)) { perror("realloc"); exit(1); } } \
    (arr)[(n)++] = (v); } while (0)

static void
rdel(const struct schfs_key *k) { PUSH(RDEL, NRDEL, CRDEL, *k); }

static void
gather_reset(void)
{
    for (long i = 0; i < NRE; i++) free(RE[i].name);
    for (long i = 0; i < NRA; i++) { free(RA[i].name); free(RA[i].val); }
    NRI = NRE = NRX = NRC = NRR = NRA = NRDEL = NROWN = 0;
}

static int
gather_one(const struct schfs_key *k, const void *val, unsigned len, void *arg)
{
    (void)arg;
    // A record is only reachable where lookups look for it. One filed
    // anywhere else -- an inode at offset 7, a checksum under another object
    // id -- is unreachable, and the readers that iterate would trip on it.
    {
        const char *why = NULL;
        switch (k->type) {
        case SCHFS_KEY_INODE:
            if (k->offset != 0 || k->objectid < SCHFS_FIRST_OBJECTID) why = "inode";
            break;
        case SCHFS_KEY_DIRENT: case SCHFS_KEY_DIRINDEX: case SCHFS_KEY_EXTENT: case SCHFS_KEY_ATTR:
            if (k->objectid < SCHFS_FIRST_OBJECTID) why = "object";
            break;
        case SCHFS_KEY_CSUM:   if (k->objectid != SCHFS_CSUM_OBJECTID) why = "checksum"; break;
        case SCHFS_KEY_SNAP:   if (k->objectid != SCHFS_SNAP_OBJECTID) why = "snapshot"; break;
        case SCHFS_KEY_EXTREF: if (k->objectid != SCHFS_EXTREF_OBJECTID) why = "reference-count"; break;
        case SCHFS_KEY_INDEX:  break;
        default: why = "unknown";
        }
        if (why) {
            RFIX("a misfiled %s record (object %llu, type %u, offset %llu) removed", why,
                 (unsigned long long)k->objectid, k->type, (unsigned long long)k->offset);
            rdel(k);
            return 0;
        }
    }
    switch (k->type) {
    case SCHFS_KEY_INODE: {
        struct r_ino r;
        memset(&r, 0, sizeof r);
        r.ino = k->objectid;
        if (len == sizeof(struct schfs_inode) && k->objectid >= SCHFS_FIRST_OBJECTID) {
            memcpy(&r.in, val, sizeof r.in);
            r.ok = 1;
            PUSH(RI, NRI, CRI, r);
        } else {
            RFIX("object %llu: malformed inode record removed", (unsigned long long)k->objectid);
            rdel(k);
        }
        break;
    }
    case SCHFS_KEY_DIRENT:
    case SCHFS_KEY_DIRINDEX:
        for (unsigned off = 0; off < len; ) {
            const struct schfs_dirent_rec *d = (const void *)((const char *)val + off);
            if (len - off < sizeof(*d) || d->namelen == 0 || d->namelen > SCHFS_NAME_MAX ||
                off + sizeof(*d) + d->namelen > len ||
                (k->type == SCHFS_KEY_DIRINDEX && d->index != k->offset)) {
                struct r_ent e;
                memset(&e, 0, sizeof e);
                e.dir = k->objectid;
                e.side = 0xff;                 /* malformed: forces a rebuild */
                PUSH(RE, NRE, CRE, e);
                break;
            }
            struct r_ent e;
            e.dir = k->objectid;
            e.child = d->objectid;
            e.index = k->type == SCHFS_KEY_DIRINDEX ? k->offset : d->index;
            e.hash = k->type == SCHFS_KEY_DIRENT ? k->offset : 0;
            e.namelen = d->namelen;
            e.type = d->type;
            e.side = k->type == SCHFS_KEY_DIRENT ? 1 : 2;
            e.name = malloc(d->namelen + 1);
            memcpy(e.name, (const char *)d + sizeof(*d), d->namelen);
            e.name[d->namelen] = 0;
            PUSH(RE, NRE, CRE, e);
            if (k->type == SCHFS_KEY_DIRINDEX)
                break;                         /* one record per index key */
            off += SCHFS_DIRENT_LEN(d->namelen);
        }
        break;
    case SCHFS_KEY_EXTENT: {
        if (len != sizeof(struct schfs_extent)) {
            RFIX("object %llu: malformed extent record removed", (unsigned long long)k->objectid);
            rdel(k);
            break;
        }
        const struct schfs_extent *x = val;
        struct r_ext e = { k->objectid, k->offset, x->disk_block, x->nblocks, x->refs, 0 };
        PUSH(RX, NRX, CRX, e);
        break;
    }
    case SCHFS_KEY_CSUM:
        if (len != 4 || k->objectid != SCHFS_CSUM_OBJECTID) {
            rdel(k);
            RFIX("malformed checksum record for block %llu removed", (unsigned long long)k->offset);
        } else {
            struct r_csum c;
            c.blk = k->offset;
            memcpy(&c.crc, val, 4);
            PUSH(RC, NRC, CRC_, c);
        }
        break;
    case SCHFS_KEY_EXTREF:
        if (len != sizeof(struct schfs_extref)) {
            rdel(k);
            RFIX("malformed reference count at block %llu removed", (unsigned long long)k->offset);
        } else {
            const struct schfs_extref *x = val;
            struct r_ref r = { k->offset, x->nblocks, x->refs };
            PUSH(RR, NRR, CRR, r);
        }
        break;
    case SCHFS_KEY_ATTR:
        for (unsigned off = 0; off < len; ) {
            const struct schfs_attr_rec *a = (const void *)((const char *)val + off);
            if (len - off < sizeof(*a) || !a->namelen) break;
            unsigned step = SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a));
            if (off + step > len) break;
            struct r_attr ra;
            memset(&ra, 0, sizeof ra);
            ra.ino = k->objectid;
            ra.hash = k->offset;
            ra.type = a->type;
            ra.vallen = a->valuelen;
            ra.namelen = a->namelen;
            if (!(a->flags & SCHFS_ATTR_F_OBJECT) && a->valuelen <= len - off - sizeof(*a) - a->namelen) {
                ra.val = malloc(a->valuelen ? a->valuelen : 1);
                memcpy(ra.val, (const char *)a + sizeof(*a) + a->namelen, a->valuelen);
            }
            ra.name = malloc(a->namelen + 1);
            memcpy(ra.name, (const char *)a + sizeof(*a), a->namelen);
            ra.name[a->namelen] = 0;
            if (a->flags & SCHFS_ATTR_F_OBJECT)
                memcpy(&ra.obj, (const char *)a + sizeof(*a) + a->namelen, 8);
            PUSH(RA, NRA, CRA, ra);
            off += step;
        }
        break;
    default:
        break;
    }
    return 0;
}

static struct r_ino *
ri_find(uint64_t ino)
{
    long lo = 0, hi = NRI - 1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (RI[m].ino == ino) return &RI[m];
        if (RI[m].ino < ino) lo = m + 1; else hi = m - 1;
    }
    return NULL;
}

static int
cmp_ent(const void *a, const void *b)
{
    const struct r_ent *x = a, *y = b;
    if (x->dir != y->dir) return x->dir < y->dir ? -1 : 1;
    if (x->namelen != y->namelen) return x->namelen < y->namelen ? -1 : 1;
    int c = x->name && y->name ? memcmp(x->name, y->name, x->namelen) : 0;
    if (c) return c;
    return (int)x->side - (int)y->side;
}

static int
cmp_ext_disk(const void *a, const void *b)
{
    const struct r_ext *x = *(struct r_ext *const *)a, *y = *(struct r_ext *const *)b;
    return x->disk < y->disk ? -1 : x->disk > y->disk;
}

static int
cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint64_t *RP_NODES;
static long RP_NODES_N, RP_NODES_C;

static void
rp_node(uint64_t blk, void *arg) { (void)arg; PUSH(RP_NODES, RP_NODES_N, RP_NODES_C, blk); }

// Free an object, and stop counting its extents as anybody's.
static void
rp_free_obj(struct r_ino *x)
{
    schfs_object_free(&VOL, x->ino);
    x->ok = 0;
    for (long q = 0; q < NRX; q++)
        if (RX[q].ino == x->ino) RX[q].drop = 1;
}

static int
csum_have(uint64_t blk, uint32_t *crc)
{
    long lo = 0, hi = NRC - 1;
    while (lo <= hi) {
        long m = (lo + hi) / 2;
        if (RC[m].blk == blk) { if (crc) *crc = RC[m].crc; return 1; }
        if (RC[m].blk < blk) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

// The final entries of one directory, chosen from both halves.
struct r_dir { uint64_t dir; long first, n; int rebuild; };

static const char *
rp_name(const struct r_ent *e) { return e->name; }

static uint64_t
lost_found(void)
{
    static const char LF[] = "lost+found";
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    uint64_t ino;
    uint16_t t;
    if (schfs_dir_lookup(&VOL, &c, VOL.root_objectid, LF, sizeof LF - 1, &ino, &t) == 0)
        return t == SCHFS_T_DIR ? ino : 0;
    struct schfs_timespec now = { (int64_t)time(NULL), 0, 0 };
    if (schfs_create(&VOL, VOL.root_objectid, LF, sizeof LF - 1,
                     SCHFS_MODE(SCHFS_T_DIR, 0700), 0, 0, &now, &ino) != 0)
        return 0;
    struct schfs_inode in;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    if (schfs_inode_get(&VOL, &c, ino, &in) == 0) {
        in.nlink = 2;
        in.parent = VOL.root_objectid;
        schfs_inode_put(&VOL, ino, &in);
    }
    RFIX("/lost+found created");
    return ino;
}

// One pass. Returns how many problems it found (and fixed), or -1.
static long
repair_pass(void)
{
    long before = RP_FIXES;
    gather_reset();
    if (schfs_btree_iterate(&VOL.tree, gather_one, NULL) != 0) {
        fprintf(stderr, "  the tree cannot be walked\n");
        return -1;
    }
    for (long i = 0; i < NRDEL; i++)
        schfs_btree_delete(&VOL.tree, &VOL.ctx, &RDEL[i]);
    NRDEL = 0;
    if (NRC) qsort(RC, (size_t)NRC, sizeof *RC, cmp_u64);   /* blk is the first field */

    // -- the root ----------------------------------------------------
    struct r_ino *root = ri_find(VOL.root_objectid);
    if (!root || schfs_itype(&root->in) != SCHFS_T_DIR) {
        struct schfs_inode in;
        memset(&in, 0, sizeof in);
        if (root) in = root->in;
        in.mode = SCHFS_MODE(SCHFS_T_DIR, root ? (in.mode & 07777) : 0755);
        in.nlink = 2;
        in.size = 0;
        schfs_inode_put(&VOL, VOL.root_objectid, &in);
        RFIX("the root directory's inode was %s; rebuilt", root ? "not a directory" : "missing");
        return RP_FIXES - before;     /* again, with the root in the tables */
    }

    // -- directories -------------------------------------------------
    if (NRE) qsort(RE, (size_t)NRE, sizeof *RE, cmp_ent);
    // Mark per-directory problems; keep at most one entry per (dir, name).
    struct r_dir *dirs = NULL;
    long ndirs = 0, cdirs = 0;
    for (long i = 0; i < NRE; ) {
        long j = i;
        while (j < NRE && RE[j].dir == RE[i].dir) j++;
        struct r_dir d = { RE[i].dir, i, j - i, 0 };
        struct r_ino *di = ri_find(d.dir);
        if (!di || schfs_itype(&di->in) != SCHFS_T_DIR) {
            d.rebuild = 2;                   /* entries of a non-directory: all go */
        } else {
            for (long k = i; k < j; ) {
                if (RE[k].side == 0xff) { d.rebuild = 1; k++; continue; }
                long m = k;
                while (m < j && RE[m].side != 0xff && RE[m].namelen == RE[k].namelen &&
                       !memcmp(RE[m].name, RE[k].name, RE[k].namelen)) m++;
                // m - k records for one name: want exactly one per side, agreeing.
                int s1 = 0, s2 = 0;
                for (long q = k; q < m; q++) { if (RE[q].side == 1) s1++; else s2++; }
                const struct r_ent *a = &RE[k];
                const struct r_ent *b = m - k == 2 ? &RE[k + 1] : NULL;
                struct r_ino *ci = ri_find(a->child);
                if (s1 != 1 || s2 != 1 || !b || b->child != a->child || b->index != a->index ||
                    a->hash != schfs_namehash(&VOL, a->name, a->namelen) ||
                    !ci || schfs_itype(&ci->in) != a->type || a->child == d.dir ||
                    a->child == VOL.root_objectid || (ci->in.flags & SCHFS_I_XVALUE))
                    d.rebuild = 1;
                k = m;
            }
        }
        PUSH(dirs, ndirs, cdirs, d);
        i = j;
    }

    // Which entry each name keeps: the DIRENT side's if its object exists,
    // else the DIRINDEX side's. side 0 marks an entry that is not kept.
    for (long di = 0; di < ndirs; di++) {
        struct r_dir *d = &dirs[di];
        for (long k = d->first; k < d->first + d->n; ) {
            long m = k;
            while (m < d->first + d->n && RE[m].side != 0xff && RE[k].side != 0xff &&
                   RE[m].namelen == RE[k].namelen && !memcmp(RE[m].name, RE[k].name, RE[k].namelen)) m++;
            if (m == k) m = k + 1;
            long keep = -1;
            for (long q = k; q < m && d->rebuild != 2; q++) {
                struct r_ino *ci = RE[q].side != 0xff ? ri_find(RE[q].child) : NULL;
                if (ci && RE[q].child != d->dir && RE[q].child != VOL.root_objectid &&
                    !(ci->in.flags & SCHFS_I_XVALUE) &&
                    !(RE[q].namelen == 1 && RE[q].name[0] == '.') &&
                    !(RE[q].namelen == 2 && RE[q].name[0] == '.' && RE[q].name[1] == '.')) {
                    keep = q;
                    break;
                }
            }
            for (long q = k; q < m; q++)
                if (q != keep) RE[q].side = 0; else RE[q].side = 3;
            k = m;
        }
    }

    // A directory has one parent: the one its inode names if that entry
    // exists, else the first. Other names for it are dropped -- a directory
    // with two names makes cycles possible.
    for (long i = 0; i < NRE; i++) {
        if (RE[i].side != 3) continue;
        struct r_ino *ci = ri_find(RE[i].child);
        if (schfs_itype(&ci->in) == SCHFS_T_DIR && !ci->parent) ci->parent = RE[i].dir;
    }
    for (long i = 0; i < NRE; i++) {
        if (RE[i].side != 3) continue;
        struct r_ino *ci = ri_find(RE[i].child);
        if (schfs_itype(&ci->in) == SCHFS_T_DIR && RE[i].dir == ci->in.parent)
            ci->parent = ci->in.parent;
    }
    for (long i = 0; i < NRE; i++) {
        if (RE[i].side != 3) continue;
        struct r_ino *ci = ri_find(RE[i].child);
        if (schfs_itype(&ci->in) != SCHFS_T_DIR || RE[i].dir == ci->parent) continue;
        RE[i].side = 0;
        for (long z = 0; z < ndirs; z++) if (dirs[z].dir == RE[i].dir) dirs[z].rebuild |= 1;
    }

    // Reachability from the root, through kept entries. Directories in a
    // loop, or under one whose parent is gone, are reached by detaching the
    // topmost of them into /lost+found.
    int changed;
    uint64_t *detach = NULL;
    long ndetach = 0, cdetach = 0;
    root->reached = 1;
    do {
        changed = 0;
        for (long i = 0; i < NRE; i++) {
            if (RE[i].side != 3) continue;
            struct r_ino *pi = ri_find(RE[i].dir), *ci = ri_find(RE[i].child);
            if (pi && pi->reached && !ci->reached) { ci->reached = 1; changed = 1; }
        }
        if (changed) continue;
        // Nothing more reachable: detach one unreached directory that has
        // no reachable ancestor, walking up its parent chain.
        for (long i = 0; i < NRI && !changed; i++) {
            struct r_ino *x = &RI[i];
            if (x->reached || schfs_itype(&x->in) != SCHFS_T_DIR || (x->in.flags & SCHFS_I_XVALUE))
                continue;
            struct r_ino *top = x;
            for (int hops = 0; hops < 100000 && top->parent; hops++) {
                struct r_ino *p = ri_find(top->parent);
                if (!p || p == x) break;
                top = p;
            }
            for (long q = 0; q < NRE; q++)
                if (RE[q].side == 3 && RE[q].child == top->ino) {
                    RE[q].side = 0;
                    for (long z = 0; z < ndirs; z++) if (dirs[z].dir == RE[q].dir) dirs[z].rebuild |= 1;
                }
            top->parent = 0;
            top->reached = 1;
            PUSH(detach, ndetach, cdetach, top->ino);
            changed = 1;
        }
    } while (changed);

    // Rebuild the directories that need it: both halves deleted, the kept
    // entries added back.
    for (long di = 0; di < ndirs; di++) {
        struct r_dir *d = &dirs[di];
        if (!d->rebuild) continue;
        long kept = 0;
        // Both halves go, malformed lists included, and the kept entries
        // come back through the library, which writes them consistently.
        static const uint8_t types[2] = { SCHFS_KEY_DIRENT, SCHFS_KEY_DIRINDEX };
        for (int t = 0; t < 2; t++) {
            for (;;) {
                struct schfs_key key;
                struct schfs_cursor c;
                schfs_mkkey(&key, d->dir, types[t], 0);
                schfs_cursor_init(&c, &VOL.tree, CURBLK);
                if (schfs_cursor_seek(&c, &key) != 0) break;
                const struct schfs_key *got = schfs_cursor_key(&c);
                if (!got || got->objectid != d->dir || got->type != types[t]) break;
                key = *got;
                if (schfs_btree_delete(&VOL.tree, &VOL.ctx, &key) != 0) break;
            }
        }
        if (d->rebuild != 2) {
            for (long k = d->first; k < d->first + d->n; k++) {
                const struct r_ent *e = &RE[k];
                if (e->side != 3) continue;
                struct r_ino *ci = ri_find(e->child);
                if (schfs_dir_add(&VOL, d->dir, rp_name(e), e->namelen, e->child,
                                  schfs_itype(&ci->in)) == 0)
                    kept++;
            }
        }
        RFIX("directory %llu: %s; %ld entr%s kept", (unsigned long long)d->dir,
             d->rebuild == 2 ? "entries under an object that is not a directory removed"
                             : "entries rebuilt", kept, kept == 1 ? "y" : "ies");
    }

    // -- extents -----------------------------------------------------
    // Within one file: in range, inside the file, not overlapping.
    for (long i = 0; i < NRX; i++) {
        struct r_ext *x = &RX[i];
        struct r_ino *o = ri_find(x->ino);
        const char *why = NULL;
        if (!o || !o->ok) why = "belongs to no object";
        else if (!x->n || x->disk < SCHFS_FIRST_BLOCK || x->disk >= VOL.total_blocks ||
                 x->n > VOL.total_blocks - x->disk) why = "runs off the volume";
        else if (x->fblk * SCHFS_BLKSIZE >= o->in.size && schfs_itype(&o->in) != SCHFS_T_DIR) why = "lies past the end of the file";
        else if (i && RX[i - 1].ino == x->ino && !RX[i - 1].drop &&
                 RX[i - 1].fblk + RX[i - 1].n > x->fblk) why = "overlaps the one before it";
        if (why) {
            x->drop = 1;
            struct schfs_key k;
            schfs_mkkey(&k, x->ino, SCHFS_KEY_EXTENT, x->fblk);
            schfs_btree_delete(&VOL.tree, &VOL.ctx, &k);
            if (o && o->ok)
                RFIX("object %llu: extent at file block %llu %s; dropped",
                     (unsigned long long)x->ino, (unsigned long long)x->fblk, why);
        }
    }
    // The tree's own blocks: an extent over one of them is a file whose next
    // write would overwrite metadata.
    RP_NODES_N = 0;
    rp_walk(VOL.tree.root, VOL.tree.root_crc, NULL, rp_node, NULL);
    if (RP_NODES_N) qsort(RP_NODES, (size_t)RP_NODES_N, sizeof *RP_NODES, cmp_u64);
    for (long i = 0; i < NRX; i++) {
        struct r_ext *x = &RX[i];
        if (x->drop) continue;
        long lo = 0, hi = RP_NODES_N - 1, hit = 0;
        while (lo <= hi) {
            long m = (lo + hi) / 2;
            if (RP_NODES[m] >= x->disk && RP_NODES[m] < x->disk + x->n) { hit = 1; break; }
            if (RP_NODES[m] < x->disk) lo = m + 1; else hi = m - 1;
        }
        if (!hit) continue;
        x->drop = 1;
        struct schfs_key k;
        schfs_mkkey(&k, x->ino, SCHFS_KEY_EXTENT, x->fblk);
        schfs_btree_delete(&VOL.tree, &VOL.ctx, &k);
        RFIX("object %llu: extent at file block %llu lies over the tree's own blocks; dropped",
             (unsigned long long)x->ino, (unsigned long long)x->fblk);
    }
    // Between files: a block two extents reach must be counted as shared, or
    // freeing one file frees the other's data.
    struct r_ext **by = malloc((size_t)(NRX ? NRX : 1) * sizeof *by);
    long nb = 0;
    for (long i = 0; i < NRX; i++) if (!RX[i].drop) by[nb++] = &RX[i];
    if (nb) qsort(by, (size_t)nb, sizeof *by, cmp_ext_disk);
    for (long i = 0; i < nb; ) {
        uint64_t end = by[i]->disk + by[i]->n;
        long j = i + 1;
        while (j < nb && by[j]->disk < end) {
            if (by[j]->disk + by[j]->n > end) end = by[j]->disk + by[j]->n;
            j++;
        }
        long k = j - i;
        if (k > 1) {
            uint64_t start = by[i]->disk;
            // An existing record already covering the cluster with enough
            // references is left alone.
            int fine = 0;
            for (long r = 0; r < NRR; r++)
                if (RR[r].start <= start && RR[r].start + RR[r].n >= end && RR[r].refs >= (uint64_t)k)
                    fine = 1;
            if (!fine) {
                for (long r = 0; r < NRR; r++)
                    if (RR[r].start < end && RR[r].start + RR[r].n > start) {
                        struct schfs_key key;
                        schfs_mkkey(&key, SCHFS_EXTREF_OBJECTID, SCHFS_KEY_EXTREF, RR[r].start);
                        schfs_btree_delete(&VOL.tree, &VOL.ctx, &key);
                    }
                struct schfs_extref e = { end - start, (uint64_t)k };
                extref_put(&VOL, start, &e);
                RFIX("blocks %llu-%llu are shared by %ld extents; counted as shared",
                     (unsigned long long)start, (unsigned long long)end - 1, k);
            }
            for (long q = i; q < j; q++) {
                if (by[q]->refs >= 2) continue;
                struct schfs_extent e;
                unsigned len = sizeof e;
                struct schfs_key key;
                schfs_mkkey(&key, by[q]->ino, SCHFS_KEY_EXTENT, by[q]->fblk);
                if (schfs_btree_lookup(&VOL.tree, &VOL.ctx, &key, &e, &len) == 0 && len == sizeof e) {
                    e.refs = 2;
                    extent_put(&VOL, by[q]->ino, by[q]->fblk, &e);
                    RFIX("object %llu: a shared extent was marked as its own; marked shared",
                         (unsigned long long)by[q]->ino);
                }
            }
        }
        i = j;
    }

    // -- links, and what nothing names ------------------------------------
    for (long i = 0; i < NRE; i++) {
        if (RE[i].side != 3) continue;
        struct r_ino *ci = ri_find(RE[i].child), *pi = ri_find(RE[i].dir);
        ci->links++;
        if (schfs_itype(&ci->in) == SCHFS_T_DIR && pi) pi->subdirs++;
    }
    // An attribute filed under a hash that is not its name's is one getxattr
    // never finds: the key goes, and its records are set again by name.
    for (long i = 0; i < NRA; i++) {
        if (!ri_find(RA[i].ino) || RA[i].hash == schfs_namehash(&VOL, RA[i].name, RA[i].namelen))
            continue;
        struct schfs_key key;
        uint64_t h = RA[i].hash;
        schfs_mkkey(&key, RA[i].ino, SCHFS_KEY_ATTR, h);
        schfs_btree_delete(&VOL.tree, &VOL.ctx, &key);
        for (long q = 0; q < NRA; q++) {
            if (RA[q].ino != RA[i].ino || RA[q].hash != h) continue;
            int r = RA[q].obj ? schfs_attr_set_object(&VOL, RA[q].ino, RA[q].name, RA[q].namelen,
                                                      RA[q].obj, RA[q].vallen, RA[q].type)
                  : RA[q].val ? schfs_attr_set(&VOL, RA[q].ino, RA[q].name, RA[q].namelen,
                                               RA[q].val, RA[q].vallen, RA[q].type, DATABLK) : -1;
            RFIX("object %llu: attribute '%s' was filed under the wrong hash; %s",
                 (unsigned long long)RA[q].ino, RA[q].name, r == 0 ? "filed again" : "dropped");
            RA[q].hash = schfs_namehash(&VOL, RA[q].name, RA[q].namelen);
        }
    }

    // Objects attributes point at are not lost.
    for (long i = 0; i < NRA; i++) {
        if (!ri_find(RA[i].ino)) {
            PUSH(ROWNERLESS, NROWN, CROWN, RA[i].ino);
            continue;
        }
        if (RA[i].obj) {
            struct r_ino *o = ri_find(RA[i].obj);
            if (o && (o->in.flags & SCHFS_I_XVALUE)) o->xref = 1;
            else {
                RFIX("object %llu: attribute '%s' named a value that is gone; removed",
                     (unsigned long long)RA[i].ino, RA[i].name);
                schfs_attr_del(&VOL, RA[i].ino, RA[i].name, RA[i].namelen);
            }
        }
    }
    if (NROWN) qsort(ROWNERLESS, (size_t)NROWN, sizeof *ROWNERLESS, cmp_u64);
    for (long i = 0; i < NROWN; i++) {
        if (i && ROWNERLESS[i] == ROWNERLESS[i - 1]) continue;
        for (;;) {
            struct schfs_key key;
            struct schfs_cursor c;
            schfs_mkkey(&key, ROWNERLESS[i], SCHFS_KEY_ATTR, 0);
            schfs_cursor_init(&c, &VOL.tree, CURBLK);
            if (schfs_cursor_seek(&c, &key) != 0) break;
            const struct schfs_key *got = schfs_cursor_key(&c);
            if (!got || got->objectid != ROWNERLESS[i] || got->type != SCHFS_KEY_ATTR) break;
            key = *got;
            if (schfs_btree_delete(&VOL.tree, &VOL.ctx, &key) != 0) break;
        }
        RFIX("attributes of object %llu, which no longer exists, removed",
             (unsigned long long)ROWNERLESS[i]);
    }

    uint64_t lf = 0;
    uint64_t maxino = 0;
    for (long i = 0; i < NRI; i++) {
        struct r_ino *x = &RI[i];
        if (x->ino > maxino) maxino = x->ino;
        if (x->ino == VOL.root_objectid) continue;
        int isdir = schfs_itype(&x->in) == SCHFS_T_DIR;
        if (x->in.flags & SCHFS_I_XVALUE) {
            if (!x->xref) {
                RFIX("value object %llu belongs to no attribute; freed", (unsigned long long)x->ino);
                rp_free_obj(x);
            }
            continue;
        }
        int detached = 0;
        for (long q = 0; q < ndetach; q++) if (detach[q] == x->ino) detached = 1;
        if (x->links == 0 && !detached) {
            if (x->in.nlink == 0 && !isdir) {
                RFIX("object %llu: unlinked and never closed; freed", (unsigned long long)x->ino);
                rp_free_obj(x);
                continue;
            }
            detached = 1;
        }
        if (detached) {
            if (!lf) lf = lost_found();
            if (!lf) { fprintf(stderr, "  cannot make /lost+found\n"); return -1; }
            char nm[32];
            snprintf(nm, sizeof nm, "#%llu", (unsigned long long)x->ino);
            if (schfs_dir_add(&VOL, lf, nm, (unsigned)strlen(nm), x->ino, schfs_itype(&x->in)) == 0) {
                RFIX("object %llu named by nothing: now /lost+found/%s", (unsigned long long)x->ino, nm);
                x->links++;
                if (isdir) x->parent = lf;
            }
        }
    }
    if (lf) {
        // lost+found's own count, now that it has children.
        struct schfs_inode in;
        struct schfs_cursor c;
        uint32_t sub = 0;
        for (long i = 0; i < NRI; i++)
            if (RI[i].parent == lf && schfs_itype(&RI[i].in) == SCHFS_T_DIR) sub++;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        if (schfs_inode_get(&VOL, &c, lf, &in) == 0 && in.nlink != 2 + sub) {
            in.nlink = 2 + sub;
            schfs_inode_put(&VOL, lf, &in);
        }
    }
    if (VOL.next_objectid <= maxino) {
        RFIX("next object id %llu would reuse %llu; moved past it",
             (unsigned long long)VOL.next_objectid, (unsigned long long)maxino);
        VOL.next_objectid = maxino + 1;
    }

    // -- inodes: links, parents, block counts -----------------------------
    for (long i = 0; i < NRI; i++) {
        struct r_ino *x = &RI[i];
        if (!x->ok) continue;
        if (x->in.flags & SCHFS_I_XVALUE) continue;
        struct schfs_inode in;
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        if (schfs_inode_get(&VOL, &c, x->ino, &in) != 0) continue;
        int isdir = schfs_itype(&in) == SCHFS_T_DIR;
        uint32_t want = isdir ? 2 + x->subdirs : x->links;
        if (x->ino == lf) want = in.nlink;
        uint64_t blocks = 0;
        for (long q = 0; q < NRX; q++) if (RX[q].ino == x->ino && !RX[q].drop) blocks += RX[q].n;
        int dirty = 0;
        if (in.nlink != want && !(x->links == 0 && in.nlink == 0)) {
            RFIX("object %llu: link count %u, should be %u", (unsigned long long)x->ino, in.nlink, want);
            in.nlink = want;
            dirty = 1;
        }
        uint64_t par = x->ino == VOL.root_objectid ? 0 : x->parent;
        if (isdir && par && in.parent != par) {
            RFIX("directory %llu: '..' named %llu, should be %llu", (unsigned long long)x->ino,
                 (unsigned long long)in.parent, (unsigned long long)par);
            in.parent = par;
            dirty = 1;
        }
        if (in.blocks != blocks) {
            RFIX("object %llu: block count %llu, should be %llu", (unsigned long long)x->ino,
                 (unsigned long long)in.blocks, (unsigned long long)blocks);
            in.blocks = blocks;
            dirty = 1;
        }
        if (dirty)
            schfs_inode_put(&VOL, x->ino, &in);
    }

    // -- data checksums ----------------------------------------------------
    // Every block a live extent reaches has a record; no record outlives its
    // block. A block that disagrees with its record is reported, not "fixed":
    // rewriting the record would bless whatever the disk returned.
    uint64_t *live = NULL;
    long nlive = 0, clive = 0;
    for (long i = 0; i < NRX; i++) {
        if (RX[i].drop) continue;
        for (uint64_t b = 0; b < RX[i].n; b++) PUSH(live, nlive, clive, RX[i].disk + b);
    }
    if (nlive) qsort(live, (size_t)nlive, sizeof *live, cmp_u64);
    static char blk[SCHFS_BLKSIZE];
    long added = 0, removed = 0;
    for (long i = 0; i < nlive; i++) {
        if (i && live[i] == live[i - 1]) continue;
        uint32_t want;
        if (rp_read(&IMG, live[i], blk) != 0) continue;
        if (!csum_have(live[i], &want)) {
            csum_put(&VOL, live[i], blk);
            added++;
        } else if (schfs_crc32c(0, blk, SCHFS_BLKSIZE) != want) {
            RP_DATA_BAD++;
            if (RP_VERBOSE) {
                for (long q = 0; q < NRX; q++)
                    if (!RX[q].drop && live[i] >= RX[q].disk && live[i] < RX[q].disk + RX[q].n) {
                        printf("  damaged: object %llu, bytes %llu..%llu (block %llu) fail their checksum\n",
                               (unsigned long long)RX[q].ino,
                               (unsigned long long)(RX[q].fblk + live[i] - RX[q].disk) * SCHFS_BLKSIZE,
                               (unsigned long long)(RX[q].fblk + live[i] - RX[q].disk + 1) * SCHFS_BLKSIZE - 1,
                               (unsigned long long)live[i]);
                        break;
                    }
            }
        }
    }
    for (long i = 0; i < NRC; i++) {
        long lo = 0, hi = nlive - 1, found = 0;
        while (lo <= hi) {
            long m = (lo + hi) / 2;
            if (live[m] == RC[i].blk) { found = 1; break; }
            if (live[m] < RC[i].blk) lo = m + 1; else hi = m - 1;
        }
        if (!found) {
            csum_del(&VOL, RC[i].blk);
            removed++;
        }
    }
    if (added) RFIX("%ld data block%s had no checksum; recorded", added, added == 1 ? "" : "s");
    if (removed) RFIX("%ld checksum record%s named blocks no file holds; removed", removed, removed == 1 ? "" : "s");

    free(live);
    free(by);
    free(dirs);
    free(detach);
    return RP_FIXES - before;
}

static int
do_repair(const char *imgpath, int quiet, int dry)
{
    RP_VERBOSE = !quiet;
    RP_DRY = dry;
    RP_FIXES = RP_DATA_BAD = RP_LOST = 0;
    FILE *f = fopen(imgpath, dry ? "rb" : "r+b");
    if (!f) { perror(imgpath); return 4; }
    if (fseeko(f, 0, SEEK_END) != 0) { perror(imgpath); return 4; }
    IMG.f = f;
    IMG.nblocks = (uint64_t)ftello(f) / SCHFS_BLKSIZE;
    // A block device reports no size through ftello.
    if (IMG.nblocks == 0) {
        int fd = open(imgpath, O_RDONLY);
        off_t end = fd >= 0 ? lseek(fd, 0, SEEK_END) : 0;
        if (fd >= 0) close(fd);
        IMG.nblocks = (uint64_t)end / SCHFS_BLKSIZE;
    }

    struct schfs_bdev bd;
    rp_bdev(&bd);
    if (!dry)
        printf("repairing %s\n", imgpath);
    int r = schfs_vol_open(&VOL, &bd, &CTX, img_palloc, img_pfree);
    if (r == -3) {
        fprintf(stderr, "  written by a newer SchFS than this tool; not touched\n");
        return 4;
    }
    if (r == -1) {
        fprintf(stderr, "  not a SchFS volume\n");
        return 4;
    }
    if (r == 0 && VOL.readonly) {
        fprintf(stderr, "  carries features this tool does not know; not touched\n");
        return 4;
    }
    // A mount steps over a damaged newest tree to the newest whole one, which
    // on a young volume may be nearly empty. Salvaging the newest tree keeps
    // everything but what lay under its damaged nodes; whichever keeps more
    // records is the one repaired.
    if (r == 0 && VOL.recovered) {
        static struct schfs_uberblock nu;
        int slot;
        long adopted = 0, newest = 0;
        rp_walk(VOL.tree.root, VOL.tree.root_crc, count_leaf, NULL, &adopted);
        if (newest_uber(~0ULL, &nu, &slot) == 0) {
            rp_walk(nu.root, nu.root_crc, count_leaf, NULL, &newest);
            if (newest > adopted) {
                printf("  generation %llu is damaged but holds %ld records to the %ld of the "
                       "newest whole one; salvaging it\n", (unsigned long long)nu.generation,
                       newest, adopted);
                schfs_space_release(&VOL.space);
                r = 1;
            }
        }
    }
    // A tree whose every node checks out may still break the separator rule
    // between them -- a leaf filed under the wrong parent range, which a
    // lookup then never finds. Rebuilding it in key order is the cure.
    if (r == 0 && schfs_btree_check(&VOL.tree) != 0) {
        printf("  the tree's nodes read back but are out of order between them; rebuilding it\n");
        schfs_space_release(&VOL.space);
        r = 1;
    }
    if (r == 0) {
        if (VOL.recovered) {
            RFIX("the %d newest transaction group%s did not read back; the volume is "
                 "rolled back to generation %llu", VOL.recovered,
                 VOL.recovered == 1 ? "" : "s", (unsigned long long)VOL.generation);
        }
        for (int i = 0; i < VOL.norphans; i++) {
            RFIX("object %llu: unlinked and never closed; freed", (unsigned long long)VOL.orphans[i]);
            schfs_object_free(&VOL, VOL.orphans[i]);
        }
    } else if (open_damaged(&bd, r == 1) != 0) {
        fprintf(stderr, "  the volume could not be opened for repair\n");
        return 4;
    }

    long n;
    int pass = 0;
    do {
        n = repair_pass();
        if (n < 0) return 4;
        if (dry)
            break;
        if (schfs_vol_commit(&VOL) != 0) {
            fprintf(stderr, "  the commit failed\n");
            return 4;
        }
        // Blocks the pass let go of are free only once the map is derived
        // again, which is also what makes the uberblock's count right.
        if (schfs_vol_rederive(&VOL) != 0 || schfs_vol_commit(&VOL) != 0) {
            fprintf(stderr, "  the free map could not be derived again\n");
            return 4;
        }
        pass++;
        if (n && RP_DATA_BAD) RP_DATA_BAD = 0;     /* counted again on the clean pass */
    } while (n > 0 && pass < 6 && !dry);

    if (dry)
        ;
    else if (RP_FIXES == 0)
        printf("  nothing to repair\n");
    else
        printf("  %ld fix%s in %d pass%s\n", RP_FIXES, RP_FIXES == 1 ? "" : "es", pass, pass == 1 ? "" : "es");
    if (RP_DATA_BAD)
        printf("  %ld data block%s cannot be repaired: a single disk holds no second copy\n",
               RP_DATA_BAD, RP_DATA_BAD == 1 ? "" : "s");
    fclose(f);
    // fsck's convention: 0 clean, 1 errors corrected, 4 left uncorrected.
    if (RP_DATA_BAD || n > 0) return 4;
    return RP_FIXES ? 1 : 0;
}
