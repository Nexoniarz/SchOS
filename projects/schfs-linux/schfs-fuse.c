// SPDX-License-Identifier: GPL-2.0-or-later
//
// schfs-fuse -- SchFS on Linux, through FUSE.
//
//   schfs-fuse DEVICE MOUNTPOINT [-o OPTIONS] [-f] [-d]
//
// DEVICE is a block device or an image file holding a SchFS volume (format 2;
// docs/architecture/schfs-format.md). The filesystem logic is not here: this
// file compiles the very sources SchOS's kernel and its host tools compile --
// lib/schfs/{btree,space,vol,obj,objw,attr,maint}.c -- and only translates
// between FUSE's low-level operations and that library. There is one
// implementation of the format, whichever system mounts it.
//
// What the translation has to supply, because the library leaves it to its
// caller:
//
//   * Link counting and object lifetime. A name removed from a file that is
//     still open must not free the object; the last FUSE "forget" does. An
//     object left nameless by a crash is freed by the next mount, from the
//     orphan list the mount scan collects -- as SchOS does.
//   * Times, as Linux's VFS sets them: data changes move mtime and ctime,
//     metadata changes ctime, directory changes both of the directory's.
//   * Transaction groups. Changes collect in memory and commit every five
//     seconds, on fsync, and on unmount -- SchOS's own rule (SCHFS_COMMIT_TICKS).
//     A crash loses at most that window and never leaves a half-written tree.
//
// One lock serialises every operation. The library is not thread-safe, and a
// filesystem this young is better correct than parallel.

#define FUSE_USE_VERSION 35
#define _GNU_SOURCE
#define SCHFS_HOSTED 1

#include <fuse_lowlevel.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>
#include <linux/stat.h>

#include "../../lib/schfs/btree.c"
#include "../../lib/schfs/space.c"
#include "../../lib/schfs/vol.c"
#include "../../lib/schfs/obj.c"
#include "../../lib/schfs/objw.c"
#include "../../lib/schfs/attr.c"
#include "../../lib/schfs/maint.c"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE  (1 << 1)
#endif

/* ------------------------------------------------------------------ */
/* The volume                                                          */
/* ------------------------------------------------------------------ */

static struct schfs_vol VOL;
static char CTX_A[SCHFS_BLKSIZE], CTX_B[SCHFS_BLKSIZE], CTX_C[SCHFS_BLKSIZE];
static struct schfs_ctx CTX = { CTX_A, CTX_B, CTX_C };
static char CURBLK[SCHFS_BLKSIZE];
static char DATABLK[SCHFS_BLKSIZE];

// libfuse 3.18 has a statx operation, which is how a birth time reaches
// Linux; 3.17 does not, and builds without it.
#if FUSE_MAJOR_VERSION > 3 || (FUSE_MAJOR_VERSION == 3 && FUSE_MINOR_VERSION >= 18)
#define HAVE_STATX 1
#endif

static int      DEVFD = -1;
static const char *SNAPSHOT;   /* -o snapshot=NAME: mount that one, read-only */
static int NOSUBTYPE;
static struct fuse_session *SE;  /* for telling the kernel its cache is stale */          /* -o nosubtype: the type is "fuse", for xfstests */
static uint64_t DEVBLOCKS;
static int      READONLY;
static int      DIRTY;
static int      STOP;
static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/* The block cache                                                     */
/*                                                                     */
/* What SchOS's buffer cache does for its kernel: writes stay in memory */
/* until the commit drains them, so a block the tree rewrites ten times */
/* in a transaction group reaches the disk once, and everything reaches */
/* it in block order. Without it every node update was a pwrite, and a  */
/* sequential write ran at 10 MB/s.                                     */
/*                                                                     */
/* Writing a dirty block out early is always safe -- copy-on-write only */
/* ever writes blocks no committed root can reach -- so when too much   */
/* is dirty, the oldest goes out. Order matters at one point only: the  */
/* uberblock is written by commit after bflush, and bflush drains       */
/* everything first.                                                    */
/* ------------------------------------------------------------------ */

#define CACHE_BLOCKS  65536            /* 256 MiB, clean and dirty together */
#define DIRTY_LIMIT   32768            /* 128 MiB written before a commit */

struct cblk {
    uint64_t      blk;                 /* ~0 when free */
    size_t        dirty;               /* index in DIRTY_BLOCKS plus one */
    struct cblk  *prev, *next;         /* LRU, most recent at head */
    struct cblk  *hnext;               /* hash chain */
    char          data[SCHFS_BLKSIZE];
};

static struct cblk  *CACHE;
static struct cblk **HASH;
static struct cblk  *LRU_HEAD, *LRU_TAIL;
static struct cblk  *DIRTY_BLOCKS[CACHE_BLOCKS];
static size_t        NDIRTY;
static int           CACHE_WRITE_FAILED;
#define HASH_SIZE (CACHE_BLOCKS * 2)

static size_t hslot(uint64_t b) { return (size_t)((b * 0x9e3779b97f4a7c15ULL) >> 20) % HASH_SIZE; }

static void
lru_unlink(struct cblk *c)
{
    if (c->prev) c->prev->next = c->next; else LRU_HEAD = c->next;
    if (c->next) c->next->prev = c->prev; else LRU_TAIL = c->prev;
    c->prev = c->next = NULL;
}

static void
lru_front(struct cblk *c)
{
    c->next = LRU_HEAD;
    c->prev = NULL;
    if (LRU_HEAD) LRU_HEAD->prev = c;
    LRU_HEAD = c;
    if (!LRU_TAIL) LRU_TAIL = c;
}

static struct cblk *
cache_find(uint64_t b)
{
    for (struct cblk *c = HASH[hslot(b)]; c; c = c->hnext)
        if (c->blk == b)
            return c;
    return NULL;
}

static void
hash_remove(struct cblk *c)
{
    struct cblk **pp = &HASH[hslot(c->blk)];
    while (*pp != c)
        pp = &(*pp)->hnext;
    *pp = c->hnext;
}

static int
raw_write(uint64_t b, const void *buf)
{
    return pwrite(DEVFD, buf, SCHFS_BLKSIZE, (off_t)b * SCHFS_BLKSIZE)
           == SCHFS_BLKSIZE ? 0 : -1;
}

static int
cmp_blk(const void *a, const void *b)
{
    uint64_t x = (*(struct cblk *const *)a)->blk, y = (*(struct cblk *const *)b)->blk;
    return x < y ? -1 : x > y;
}

// Every dirty block to the device, in block order. Returns 0 or -1.
static int
cache_drain(void)
{
    if (!NDIRTY)
        return 0;
    qsort(DIRTY_BLOCKS, NDIRTY, sizeof *DIRTY_BLOCKS, cmp_blk);
    size_t remaining = 0;
    for (size_t i = 0; i < NDIRTY; i++) {
        struct cblk *c = DIRTY_BLOCKS[i];
        if (raw_write(c->blk, c->data) == 0) {
            c->dirty = 0;
        } else {
            DIRTY_BLOCKS[remaining++] = c;
            c->dirty = remaining;
        }
    }
    NDIRTY = remaining;
    return remaining ? -1 : 0;
}

// A slot for block b: the least recently used one, written out first if
// it is dirty.
static struct cblk *
cache_slot(uint64_t b)
{
    struct cblk *c = LRU_TAIL;
    if (c->dirty) {
        if (!CACHE_WRITE_FAILED && raw_write(c->blk, c->data) == 0) {
            size_t i = c->dirty - 1;
            struct cblk *last = DIRTY_BLOCKS[--NDIRTY];
            DIRTY_BLOCKS[i] = last;
            last->dirty = i + 1;
            c->dirty = 0;
        } else {
            // The dirty block remains authoritative until it is written.
            do {
                c = c->prev;
            } while (c && c->dirty);
            if (!c)
                return NULL;
        }
    }
    if (c->blk != ~0ULL) {
        hash_remove(c);
    }
    lru_unlink(c);
    c->blk = b;
    c->dirty = 0;
    c->hnext = HASH[hslot(b)];
    HASH[hslot(b)] = c;
    lru_front(c);
    return c;
}

static int
cache_init(void)
{
    CACHE = calloc(CACHE_BLOCKS, sizeof *CACHE);
    HASH = calloc(HASH_SIZE, sizeof *HASH);
    if (!CACHE || !HASH) {
        free(CACHE);
        free(HASH);
        return -1;
    }
    for (size_t i = 0; i < CACHE_BLOCKS; i++) {
        CACHE[i].blk = ~0ULL;
        lru_front(&CACHE[i]);
    }
    return 0;
}

static int
dev_read(void *ctx, uint64_t b, void *buf)
{
    (void)ctx;
    if (b >= DEVBLOCKS)
        return -1;
    struct cblk *c = cache_find(b);
    if (c) {
        lru_unlink(c);
        lru_front(c);
        memcpy(buf, c->data, SCHFS_BLKSIZE);
        return 0;
    }
    if (pread(DEVFD, buf, SCHFS_BLKSIZE, (off_t)b * SCHFS_BLKSIZE) != SCHFS_BLKSIZE)
        return -1;
    c = cache_slot(b);
    if (c)
        memcpy(c->data, buf, SCHFS_BLKSIZE);
    return 0;
}

static int
dev_write(void *ctx, uint64_t b, const void *buf)
{
    (void)ctx;
    if (b >= DEVBLOCKS || READONLY || CACHE_WRITE_FAILED)
        return -1;
    struct cblk *c = cache_find(b);
    if (c) {
        lru_unlink(c);
        lru_front(c);
    } else {
        c = cache_slot(b);
        if (!c) {
            // A mutation can already have changed other nodes before this
            // write failed. Never publish that transaction.
            CACHE_WRITE_FAILED = 1;
            return -1;
        }
    }
    memcpy(c->data, buf, SCHFS_BLKSIZE);
    if (!c->dirty) {
        DIRTY_BLOCKS[NDIRTY++] = c;
        c->dirty = NDIRTY;
        if (NDIRTY == DIRTY_LIMIT)
            cache_drain();      /* failures stay cached for the commit barrier */
    }
    return 0;
}

// The commit barrier: every cached write on the medium before the uberblock
// that names it, and the uberblock on the medium before commit returns.
static int
dev_flush(void *ctx)
{
    (void)ctx;
    if (CACHE_WRITE_FAILED || cache_drain() != 0)
        return -1;
    int r;
    do {
        r = fdatasync(DEVFD);
    } while (r != 0 && errno == EINTR);
    // The host can report a writeback error once without retrying the failed
    // write on the next sync. Some blocks have already left our cache, so a
    // successful retry would no longer prove that the whole root is durable.
    if (r != 0)
        CACHE_WRITE_FAILED = 1;
    return r;
}

static uint64_t dev_alloc(void *ctx) { (void)ctx; return schfs_vol_alloc(&VOL); }
static uint64_t dev_alloc_run(void *ctx, uint64_t n) { (void)ctx; return schfs_vol_alloc_run(&VOL, n); }
static void dev_free(void *ctx, uint64_t b, uint64_t gen) { (void)ctx; schfs_vol_free(&VOL, b, gen); }
static void *page_alloc(void) { return calloc(1, SCHFS_BLKSIZE); }

// Publish the open transaction group. Caller holds LOCK.
static int
commit_locked(void)
{
    if (CACHE_WRITE_FAILED || VOL.tree.write_failed)
        return -2;
    if ((!DIRTY && !VOL.space.pending) || READONLY)
        return 0;
    int r = schfs_vol_commit(&VOL);
    if (r == 0)
        DIRTY = 0;
    return r;
}

// Commit now if waiting would cost room. Blocks a group frees are unusable
// until it commits -- the committed tree still reaches them -- so a long
// operation that rewrites the tree, like filling a large fallocate, ties up
// space that is really free. Once that is a quarter of what is left, commit,
// as SchOS's kernel does (kdirty_locked). Caller holds LOCK.
static void
commit_if_tied_up(void)
{
    if (VOL.space.nblocks && VOL.space.pending > VOL.space.free_blocks / 4)
        commit_locked();
}

static void *
committer(void *arg)
{
    (void)arg;
    while (!STOP) {
        sleep(5);
        pthread_mutex_lock(&LOCK);
        commit_locked();
        pthread_mutex_unlock(&LOCK);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Inode numbers, references, small helpers                            */
/* ------------------------------------------------------------------ */

// FUSE calls the root 1; SchFS calls it root_objectid (16). Every other
// object keeps its own id, and nothing real is ever numbered below 16.
static uint64_t
to_obj(fuse_ino_t ino)
{
    return ino == FUSE_ROOT_ID ? VOL.root_objectid : (uint64_t)ino;
}

static fuse_ino_t
to_ino(uint64_t obj)
{
    return obj == VOL.root_objectid ? FUSE_ROOT_ID : (fuse_ino_t)obj;
}

// How many lookups the kernel holds on each object, so that one whose last
// name is gone lives until the kernel forgets it. Open addressing; the table
// holds only objects the kernel currently knows.
struct ref { uint64_t obj; uint64_t n; };
static struct ref *REFS;
static size_t NREFS, CAPREFS;

static struct ref *
ref_slot(uint64_t obj, int create)
{
    if (create && (NREFS + 1) * 2 > CAPREFS) {
        size_t ncap = CAPREFS ? CAPREFS * 2 : 1024;
        struct ref *n = calloc(ncap, sizeof *n);
        for (size_t i = 0; i < CAPREFS; i++)
            if (REFS[i].obj) {
                size_t h = (REFS[i].obj * 0x9e3779b97f4a7c15ULL) & (ncap - 1);
                while (n[h].obj) h = (h + 1) & (ncap - 1);
                n[h] = REFS[i];
            }
        free(REFS);
        REFS = n;
        CAPREFS = ncap;
    }
    if (!CAPREFS)
        return NULL;
    size_t h = (obj * 0x9e3779b97f4a7c15ULL) & (CAPREFS - 1);
    while (REFS[h].obj && REFS[h].obj != obj)
        h = (h + 1) & (CAPREFS - 1);
    if (REFS[h].obj == obj)
        return &REFS[h];
    if (!create)
        return NULL;
    REFS[h].obj = obj;
    REFS[h].n = 0;
    NREFS++;
    return &REFS[h];
}

static void
ref_drop(uint64_t obj)
{
    // Backward-shift deletion keeps every probe chain whole.
    size_t h = (obj * 0x9e3779b97f4a7c15ULL) & (CAPREFS - 1);
    while (REFS[h].obj != obj)
        h = (h + 1) & (CAPREFS - 1);
    REFS[h].obj = 0;
    NREFS--;
    size_t j = h;
    for (;;) {
        j = (j + 1) & (CAPREFS - 1);
        if (!REFS[j].obj)
            break;
        size_t want = (REFS[j].obj * 0x9e3779b97f4a7c15ULL) & (CAPREFS - 1);
        if ((j > h && (want <= h || want > j)) || (j < h && want <= h && want > j)) {
            REFS[h] = REFS[j];
            REFS[j].obj = 0;
            h = j;
        }
    }
}

static int
iget(uint64_t obj, struct schfs_inode *in)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    return schfs_inode_get(&VOL, &c, obj, in);
}

static int
iput_(uint64_t obj, const struct schfs_inode *in)
{
    DIRTY = 1;
    return schfs_inode_put(&VOL, obj, in);
}

static struct schfs_timespec
now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct schfs_timespec t = { ts.tv_sec, (uint32_t)ts.tv_nsec, 0 };
    return t;
}

static struct timespec
ts_of(const struct schfs_timespec *t)
{
    struct timespec r = { t->sec, t->nsec };
    return r;
}

static void
fill_stat(uint64_t obj, const struct schfs_inode *in, struct stat *st)
{
    memset(st, 0, sizeof *st);
    st->st_ino     = to_ino(obj);
    st->st_mode    = in->mode;
    st->st_nlink   = in->nlink;
    st->st_uid     = in->uid;
    st->st_gid     = in->gid;
    st->st_size    = (off_t)in->size;
    st->st_blocks  = (blkcnt_t)(in->blocks * (SCHFS_BLKSIZE / 512));
    st->st_blksize = SCHFS_BLKSIZE;
    st->st_rdev    = makedev(in->rdev_major, in->rdev_minor);
    st->st_atim    = ts_of(&in->atime);
    st->st_mtim    = ts_of(&in->mtime);
    st->st_ctim    = ts_of(&in->ctime);
}

// Library error codes to errno. See the top of objw.c.
static int
err_of(int r)
{
    switch (r) {
    case -1: return ENOENT;
    case -3: return ENOSPC;
    case -4: return ENOSPC;      /* a hash-collision list that is full */
    case -5: return ENOTEMPTY;
    default: return EIO;
    }
}

static int
low_space(unsigned div, uint64_t want)
{
    return schfs_space_low(&VOL.space, div, want);
}

// Before failing a data write for lack of space, publish frees from recent
// unlinks or truncations if they cover the request. A failed barrier is EIO.
static int
data_space_error(uint64_t want)
{
    if (!low_space(1, want))
        return 0;
    if (VOL.space.free_blocks + VOL.space.pending < VOL.space.reserve + want)
        return ENOSPC;
    if (commit_locked() != 0)
        return EIO;
    return low_space(1, want) ? ENOSPC : 0;
}

static void
touch(uint64_t obj, int m, int c)
{
    struct schfs_inode in;
    if (iget(obj, &in) != 0)
        return;
    struct schfs_timespec t = now();
    if (m) in.mtime = t;
    if (c) in.ctime = t;
    iput_(obj, &in);
}

// Free an object whose last name is gone, unless the kernel still holds it.
static void
maybe_free(uint64_t obj)
{
    struct schfs_inode in;
    if (iget(obj, &in) != 0 || in.nlink != 0)
        return;
    struct ref *r = ref_slot(obj, 0);
    if (r && r->n)
        return;
    // In steps, as the kernel does: a very large file freed in one go can use
    // the whole metadata reserve before anything is released.
    // Each step from wherever the data now ends, not from the size: a sparse
    // file eight exabytes long stepped down from its size was 2^37 steps over
    // nothing, and the daemon spun while every other request waited
    // (xfstests generic/564).
    for (;;) {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        uint64_t end = schfs_file_data_end(&VOL, &c, obj);
        if (end <= 64ull << 20)
            break;
        if (schfs_file_truncate(&VOL, obj, end - (64ull << 20), DATABLK) != 0)
            break;
    }
    schfs_object_free(&VOL, obj);
    DIRTY = 1;
}

static void
reply_entry(fuse_req_t req, uint64_t obj, const struct schfs_inode *in)
{
    struct fuse_entry_param e;
    memset(&e, 0, sizeof e);
    e.ino = to_ino(obj);
    e.generation = 1;
    fill_stat(obj, in, &e.attr);
    e.attr_timeout = 1.0;
    e.entry_timeout = 1.0;
    struct ref *r = ref_slot(obj, 1);
    r->n++;
    fuse_reply_entry(req, &e);
}

/* ------------------------------------------------------------------ */
/* POSIX ACLs                                                          */
/*                                                                     */
/* With FUSE_CAP_POSIX_ACL the kernel enforces ACLs itself, reading     */
/* them through getxattr. What it leaves to the filesystem is what      */
/* SchOS's kernel/fs/acl.c does: keep the mode's group bits and the     */
/* ACL's mask one thing, store nothing for an ACL no richer than the    */
/* mode, and hand a directory's default ACL to what is created in it.   */
/* The format is Linux's: version 2, then {u16 tag, u16 perm, u32 id}.  */
/* ------------------------------------------------------------------ */

#define ACL_USER_OBJ  0x01
#define ACL_USER      0x02
#define ACL_GROUP_OBJ 0x04
#define ACL_GROUP     0x08
#define ACL_MASK      0x10
#define ACL_OTHER     0x20
#define ACL_MAX       64

static const char ACL_ACCESS[]  = "system.posix_acl_access";
static const char ACL_DEFAULT[] = "system.posix_acl_default";
static int POSIX_ACL;

struct aclent { uint16_t tag, perm; uint32_t id; };
struct acl { int n; struct aclent e[ACL_MAX]; };

static int
acl_parse(const void *buf, size_t len, struct acl *a)
{
    const uint8_t *p = buf;
    uint32_t ver;
    if (len < 4 || (len - 4) % 8)
        return -1;
    memcpy(&ver, p, 4);
    a->n = (int)((len - 4) / 8);
    if (ver != 2 || a->n > ACL_MAX)
        return -1;
    int uo = 0, go = 0, o = 0, m = 0, named = 0;
    for (int i = 0; i < a->n; i++) {
        memcpy(&a->e[i].tag, p + 4 + 8 * i, 2);
        memcpy(&a->e[i].perm, p + 6 + 8 * i, 2);
        memcpy(&a->e[i].id, p + 8 + 8 * i, 4);
        if (a->e[i].perm & ~7)
            return -1;
        switch (a->e[i].tag) {
        case ACL_USER_OBJ: uo++; break;
        case ACL_GROUP_OBJ: go++; break;
        case ACL_OTHER: o++; break;
        case ACL_MASK: m++; break;
        case ACL_USER: case ACL_GROUP: named++; break;
        default: return -1;
        }
    }
    return (uo == 1 && go == 1 && o == 1 && m <= 1 && (!named || m)) ? 0 : -1;
}

static size_t
acl_encode(const struct acl *a, uint8_t *buf)
{
    uint32_t ver = 2;
    memcpy(buf, &ver, 4);
    for (int i = 0; i < a->n; i++) {
        memcpy(buf + 4 + 8 * i, &a->e[i].tag, 2);
        memcpy(buf + 6 + 8 * i, &a->e[i].perm, 2);
        memcpy(buf + 8 + 8 * i, &a->e[i].id, 4);
    }
    return 4 + 8 * (size_t)a->n;
}

static struct aclent *
acl_tag(struct acl *a, int tag)
{
    for (int i = 0; i < a->n; i++)
        if (a->e[i].tag == tag)
            return &a->e[i];
    return NULL;
}

static struct aclent *
acl_groupbits(struct acl *a)
{
    struct aclent *m = acl_tag(a, ACL_MASK);
    return m ? m : acl_tag(a, ACL_GROUP_OBJ);
}

static int
acl_load(uint64_t obj, const char *name, struct acl *a)
{
    uint8_t buf[4 + 8 * ACL_MAX];
    unsigned len = 0;
    if (schfs_attr_get(&VOL, obj, name, (unsigned)strlen(name), buf, sizeof buf,
                       &len, NULL) != 1)
        return -1;
    return acl_parse(buf, len, a);
}

static int
acl_store(uint64_t obj, const char *name, const struct acl *a)
{
    uint8_t buf[4 + 8 * ACL_MAX];
    size_t len = acl_encode(a, buf);
    DIRTY = 1;
    return schfs_attr_set(&VOL, obj, name, (unsigned)strlen(name), buf,
                          (unsigned)len, SCHFS_ATTR_RAW, DATABLK);
}

// setxattr of an access ACL: the mode follows it. Returns 1 when the ACL
// says no more than the mode and so is not stored, 0 to store it, or -errno.
static int
acl_set_access(uint64_t obj, struct schfs_inode *in, const void *val, size_t len)
{
    struct acl a;
    if (acl_parse(val, len, &a))
        return -EINVAL;
    in->mode = (in->mode & ~0777u) | (uint32_t)acl_tag(&a, ACL_USER_OBJ)->perm << 6
             | (uint32_t)acl_groupbits(&a)->perm << 3 | acl_tag(&a, ACL_OTHER)->perm;
    in->flags &= ~SCHFS_I_ACL_ACCESS;
    if (a.n == 3) {
        schfs_attr_del(&VOL, obj, ACL_ACCESS, sizeof ACL_ACCESS - 1);
        return 1;
    }
    in->flags |= SCHFS_I_ACL_ACCESS;
    return 0;
}

// chmod: the three entries the mode stands for take the new bits.
static void
acl_chmod(uint64_t obj, const struct schfs_inode *in)
{
    struct acl a;
    if (!(in->flags & SCHFS_I_ACL_ACCESS) || acl_load(obj, ACL_ACCESS, &a))
        return;
    acl_tag(&a, ACL_USER_OBJ)->perm = (in->mode >> 6) & 7;
    acl_groupbits(&a)->perm         = (in->mode >> 3) & 7;
    acl_tag(&a, ACL_OTHER)->perm    = in->mode & 7;
    acl_store(obj, ACL_ACCESS, &a);
}

// A new object in a directory with a default ACL inherits it in place of the
// umask (posix_acl_create). Returns the permission bits it gets; stores the
// ACLs once the object exists, through *pending.
static uint32_t
acl_inherit(uint64_t dir, uint32_t mode, uint32_t umask, int isdir,
            struct acl *pending_access, struct acl *pending_default,
            int *have_access, int *have_default)
{
    struct acl a;
    *have_access = *have_default = 0;
    if (!POSIX_ACL || acl_load(dir, ACL_DEFAULT, &a))
        return mode & ~umask;
    if (isdir) {
        *pending_default = a;
        *have_default = 1;
    }
    struct aclent *u = acl_tag(&a, ACL_USER_OBJ), *g = acl_groupbits(&a),
                  *o = acl_tag(&a, ACL_OTHER);
    u->perm &= (mode >> 6) & 7;
    g->perm &= (mode >> 3) & 7;
    o->perm &= mode & 7;
    if (a.n > 3) {
        *pending_access = a;
        *have_access = 1;
    }
    return (mode & ~0777u) | (uint32_t)u->perm << 6 | (uint32_t)g->perm << 3 | o->perm;
}

// Is the caller in group `gid`? Its primary group, or one of the rest, which
// FUSE fetches from /proc.
static int
in_group(fuse_req_t req, uint32_t gid)
{
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    if (ctx->gid == gid)
        return 1;
    gid_t g[64];
    int n = fuse_req_getgroups(req, 64, g);
    for (int i = 0; i < n && i < 64; i++)
        if (g[i] == gid)
            return 1;
    return 0;
}

// What a write, truncate or fallocate by anyone but root takes away, as
// Linux's setattr_should_drop_suidgid has it: set-user-id always, and
// set-group-id if the group may execute or the writer is not in the group.
// Under FUSE the kernel leaves this to the filesystem.
static void
kill_priv(fuse_req_t req, struct schfs_inode *in)
{
    if (fuse_req_ctx(req)->uid == 0 || schfs_itype(in) != SCHFS_T_FILE)
        return;
    in->mode &= ~S_ISUID;
    if ((in->mode & S_ISGID) && ((in->mode & S_IXGRP) || !in_group(req, in->gid)))
        in->mode &= ~S_ISGID;
}

#define LOCKED(body) do { pthread_mutex_lock(&LOCK); body; pthread_mutex_unlock(&LOCK); } while (0)

/* ------------------------------------------------------------------ */
/* Operations                                                          */
/* ------------------------------------------------------------------ */

static void
op_init(void *ud, struct fuse_conn_info *conn)
{
    (void)ud;
    // Large writes in one call: each one is a single trip into the tree.
    // No writeback cache: with it the kernel keeps size and times itself, and
    // append-only and SchFS's own times would be second-guessed.
    conn->want &= ~FUSE_CAP_WRITEBACK_CACHE;
    conn->max_write = 1 << 20;
    // ACLs enforced by the kernel, as for a local filesystem; the umask then
    // arrives with each create and is ours to apply (acl_inherit).
    // File handles: the kernel encodes an object id, and resolves it again
    // through lookups of "." and ".." (op_lookup).
    if (conn->capable & FUSE_CAP_EXPORT_SUPPORT)
        conn->want |= FUSE_CAP_EXPORT_SUPPORT;
    if (conn->capable & FUSE_CAP_POSIX_ACL) {
        conn->want |= FUSE_CAP_POSIX_ACL;
        POSIX_ACL = 1;
        // And the mode unmasked: a directory's default ACL replaces the umask
        // (acl_inherit), which the kernel cannot know if it masks first.
        if (conn->capable & FUSE_CAP_DONT_MASK)
            conn->want |= FUSE_CAP_DONT_MASK;
    }
}

static void
op_destroy(void *ud)
{
    (void)ud;
    pthread_mutex_lock(&LOCK);
    commit_locked();
    pthread_mutex_unlock(&LOCK);
}

static void
op_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    pthread_mutex_lock(&LOCK);
    size_t nl = strlen(name);
    if (nl > SCHFS_NAME_MAX) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, ENAMETOOLONG);
        return;
    }
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    uint64_t obj;
    struct schfs_inode in;
    int r;
    // "." and "..": how the kernel turns a file handle back into an object
    // (open_by_handle_at, NFS export) when it has forgotten it -- the handle
    // carries the object id, so "." of that id is the object itself and ".."
    // is the directory its inode names.
    if (!strcmp(name, ".") || !strcmp(name, "..")) {
        obj = to_obj(parent);
        r = iget(obj, &in);
        if (r == 0 && name[1] == '.') {
            obj = in.parent ? in.parent : VOL.root_objectid;
            r = iget(obj, &in);
        }
        if (r == 0 && in.nlink == 0 && !ref_slot(obj, 0)) r = -1;   /* gone */
        if (r != 0) {
            pthread_mutex_unlock(&LOCK);
            fuse_reply_err(req, r == -1 ? ESTALE : EIO);
            return;
        }
        reply_entry(req, obj, &in);
        pthread_mutex_unlock(&LOCK);
        return;
    }
    r = schfs_dir_lookup(&VOL, &c, to_obj(parent), name, (unsigned)nl, &obj, NULL);
    if (r == 0)
        r = iget(obj, &in);
    if (r != 0) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, r == -1 ? ENOENT : EIO);
        return;
    }
    reply_entry(req, obj, &in);
    pthread_mutex_unlock(&LOCK);
}

static void
forget_one(uint64_t obj, uint64_t n)
{
    struct ref *r = ref_slot(obj, 0);
    if (!r)
        return;
    r->n = r->n > n ? r->n - n : 0;
    if (r->n == 0) {
        ref_drop(obj);
        maybe_free(obj);
    }
}

static void
op_forget(fuse_req_t req, fuse_ino_t ino, uint64_t n)
{
    LOCKED(forget_one(to_obj(ino), n));
    fuse_reply_none(req);
}

static void
op_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data *f)
{
    pthread_mutex_lock(&LOCK);
    for (size_t i = 0; i < count; i++)
        forget_one(to_obj(f[i].ino), f[i].nlookup);
    pthread_mutex_unlock(&LOCK);
    fuse_reply_none(req);
}

static void
op_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)fi;
    struct schfs_inode in;
    struct stat st;
    int r;
    LOCKED(r = iget(to_obj(ino), &in); if (r == 0) fill_stat(to_obj(ino), &in, &st));
    if (r != 0)
        fuse_reply_err(req, err_of(r));
    else
        fuse_reply_attr(req, &st, 1.0);
}

static void
op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int to_set,
           struct fuse_file_info *fi)
{
    (void)fi;
    uint64_t obj = to_obj(ino);
    pthread_mutex_lock(&LOCK);
    struct schfs_inode in;
    int r = iget(obj, &in);
    int e = 0;
    if (r != 0) { e = err_of(r); goto out; }
    if (READONLY) { e = EROFS; goto out; }
    struct schfs_timespec t = now();
    if ((in.flags & SCHFS_I_IMMUTABLE) ||
        ((in.flags & SCHFS_I_APPEND) && (to_set & (FUSE_SET_ATTR_SIZE |
            FUSE_SET_ATTR_MODE | FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)))) {
        e = EPERM;
        goto out;
    }
    if (to_set & FUSE_SET_ATTR_SIZE) {
        if (schfs_itype(&in) != SCHFS_T_FILE) { e = EINVAL; goto out; }
        if ((uint64_t)attr->st_size > in.size) {
            e = data_space_error(0);
            if (e) goto out;
        }
        r = schfs_file_truncate(&VOL, obj, (uint64_t)attr->st_size, DATABLK);
        if (r != 0) { e = err_of(r); goto out; }
        DIRTY = 1;
        iget(obj, &in);
        in.mtime = t;
        kill_priv(req, &in);
    }
    if (to_set & FUSE_SET_ATTR_MODE) {
        in.mode = (in.mode & SCHFS_S_IFMT) | (attr->st_mode & 07777);
        // chmod by someone outside the file's group cannot leave it
        // set-group-id (Linux's setattr_copy, which FUSE leaves to us).
        if ((in.mode & S_ISGID) && fuse_req_ctx(req)->uid != 0 &&
            !in_group(req, (to_set & FUSE_SET_ATTR_GID) ? (uint32_t)attr->st_gid : in.gid))
            in.mode &= ~S_ISGID;
        acl_chmod(obj, &in);
    }
    if (to_set & FUSE_SET_ATTR_UID)
        in.uid = attr->st_uid;
    if (to_set & FUSE_SET_ATTR_GID)
        in.gid = attr->st_gid;
    if (to_set & FUSE_SET_ATTR_ATIME_NOW)
        in.atime = t;
    else if (to_set & FUSE_SET_ATTR_ATIME)
        in.atime = (struct schfs_timespec){ attr->st_atim.tv_sec,
                                            (uint32_t)attr->st_atim.tv_nsec, 0 };
    if (to_set & FUSE_SET_ATTR_MTIME_NOW)
        in.mtime = t;
    else if (to_set & FUSE_SET_ATTR_MTIME)
        in.mtime = (struct schfs_timespec){ attr->st_mtim.tv_sec,
                                            (uint32_t)attr->st_mtim.tv_nsec, 0 };
    if (to_set & FUSE_SET_ATTR_CTIME)
        in.ctime = (struct schfs_timespec){ attr->st_ctim.tv_sec,
                                            (uint32_t)attr->st_ctim.tv_nsec, 0 };
    else
        in.ctime = t;
    r = iput_(obj, &in);
    if (r != 0) { e = err_of(r); goto out; }
out:
    if (e) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, e);
        return;
    }
    struct stat st;
    fill_stat(obj, &in, &st);
    pthread_mutex_unlock(&LOCK);
    fuse_reply_attr(req, &st, 1.0);
}

static void
op_readlink(fuse_req_t req, fuse_ino_t ino)
{
    char buf[4097];
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    int r = iget(obj, &in);
    long got = -1;
    if (r == 0 && schfs_itype(&in) == SCHFS_T_SYMLINK && in.size < sizeof buf) {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        got = schfs_file_read(&VOL, &c, obj, 0, buf, (unsigned)in.size, DATABLK);
    }
    pthread_mutex_unlock(&LOCK);
    if (got < 0) {
        fuse_reply_err(req, r ? err_of(r) : EINVAL);
        return;
    }
    buf[got] = 0;
    fuse_reply_readlink(req, buf);
}

// Make an object and its name. Caller holds LOCK. Returns 0 or an errno.
static int
make_node(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
          dev_t rdev, const char *target, uint64_t *out, struct schfs_inode *oin)
{
    uint64_t dir = to_obj(parent);
    size_t nl = strlen(name);
    if (READONLY)
        return EROFS;
    if (nl > SCHFS_NAME_MAX)
        return ENAMETOOLONG;
    struct schfs_inode pin;
    int r = iget(dir, &pin);
    if (r != 0)
        return err_of(r);
    if (schfs_itype(&pin) != SCHFS_T_DIR)
        return ENOTDIR;
    if (pin.flags & SCHFS_I_IMMUTABLE)
        return EPERM;
    {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        uint64_t ex;
        if (schfs_dir_lookup(&VOL, &c, dir, name, (unsigned)nl, &ex, NULL) == 0)
            return EEXIST;
    }
    if (low_space(2, 0))
        return ENOSPC;

    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    struct schfs_timespec t = now();
    uint16_t type = (uint16_t)((mode >> 12) & 15);
    struct acl pa, pd;
    int have_pa = 0, have_pd = 0;
    if (type != SCHFS_T_SYMLINK && POSIX_ACL)
        mode = acl_inherit(dir, mode, ctx->umask, type == SCHFS_T_DIR,
                           &pa, &pd, &have_pa, &have_pd);
    struct schfs_inode in;
    memset(&in, 0, sizeof in);
    in.mode   = mode;
    if (have_pa) in.flags |= SCHFS_I_ACL_ACCESS;
    if (have_pd) in.flags |= SCHFS_I_ACL_DEFAULT;
    in.uid    = ctx->uid;
    in.gid    = ctx->gid;
    // A setgid directory hands on its group, and to subdirectories the bit.
    if (pin.mode & S_ISGID) {
        in.gid = pin.gid;
        if (type == SCHFS_T_DIR)
            in.mode |= S_ISGID;
    }
    in.nlink  = type == SCHFS_T_DIR ? 2 : 1;
    in.parent = dir;
    in.rdev_major = major(rdev);
    in.rdev_minor = minor(rdev);
    in.atime = in.mtime = in.ctime = in.btime = t;
    in.gen    = VOL.tree.generation;

    uint64_t obj = schfs_alloc_objectid(&VOL);
    DIRTY = 1;
    r = schfs_inode_put(&VOL, obj, &in);
    if (r == 0 && target) {
        long w = schfs_file_write(&VOL, obj, 0, target, (unsigned)strlen(target), DATABLK);
        if (w != (long)strlen(target))
            r = w < 0 ? (int)w : -3;
    }
    if (r == 0 && have_pa)
        r = acl_store(obj, ACL_ACCESS, &pa);
    if (r == 0 && have_pd)
        r = acl_store(obj, ACL_DEFAULT, &pd);
    if (r == 0)
        r = schfs_dir_add(&VOL, dir, name, (unsigned)nl, obj, type);
    if (r != 0) {
        schfs_object_free(&VOL, obj);
        return err_of(r);
    }
    iget(dir, &pin);
    if (type == SCHFS_T_DIR)
        pin.nlink++;
    pin.mtime = pin.ctime = t;
    iput_(dir, &pin);
    iget(obj, oin);
    *out = obj;
    return 0;
}

static void
reply_made(fuse_req_t req, int e, uint64_t obj, struct schfs_inode *in)
{
    if (e)
        fuse_reply_err(req, e);
    else
        reply_entry(req, obj, in);
}

static void
op_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t rdev)
{
    uint64_t obj; struct schfs_inode in;
    pthread_mutex_lock(&LOCK);
    int e = make_node(req, parent, name, mode, rdev, NULL, &obj, &in);
    reply_made(req, e, obj, &in);
    pthread_mutex_unlock(&LOCK);
}

static void
op_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode)
{
    uint64_t obj; struct schfs_inode in;
    pthread_mutex_lock(&LOCK);
    int e = make_node(req, parent, name, (mode & 07777) | S_IFDIR, 0, NULL, &obj, &in);
    reply_made(req, e, obj, &in);
    pthread_mutex_unlock(&LOCK);
}

static void
op_symlink(fuse_req_t req, const char *link, fuse_ino_t parent, const char *name)
{
    uint64_t obj; struct schfs_inode in;
    pthread_mutex_lock(&LOCK);
    int e = strlen(link) > 4095 ? ENAMETOOLONG
          : make_node(req, parent, name, S_IFLNK | 0777, 0, link, &obj, &in);
    reply_made(req, e, obj, &in);
    pthread_mutex_unlock(&LOCK);
}

static void
op_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode,
          struct fuse_file_info *fi)
{
    uint64_t obj; struct schfs_inode in;
    pthread_mutex_lock(&LOCK);
    int e = make_node(req, parent, name, (mode & 07777) | S_IFREG, 0, NULL, &obj, &in);
    if (e) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, e);
        return;
    }
    struct fuse_entry_param ep;
    memset(&ep, 0, sizeof ep);
    ep.ino = to_ino(obj);
    ep.generation = 1;
    fill_stat(obj, &in, &ep.attr);
    ep.attr_timeout = ep.entry_timeout = 1.0;
    ref_slot(obj, 1)->n++;
    pthread_mutex_unlock(&LOCK);
    fuse_reply_create(req, &ep, fi);
}

// Remove one name. Caller holds LOCK. `want_dir` is 1 for rmdir, 0 for
// unlink, -1 for "either" (a rename replacing its target).
static int
remove_name(uint64_t dir, const char *name, int want_dir)
{
    size_t nl = strlen(name);
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    uint64_t obj;
    int r = schfs_dir_lookup(&VOL, &c, dir, name, (unsigned)nl, &obj, NULL);
    if (r != 0)
        return r == -1 ? ENOENT : EIO;
    struct schfs_inode in, pin;
    if (iget(obj, &in) != 0 || iget(dir, &pin) != 0)
        return EIO;
    int isdir = schfs_itype(&in) == SCHFS_T_DIR;
    if (want_dir == 1 && !isdir) return ENOTDIR;
    if (want_dir == 0 && isdir)  return EISDIR;
    if ((in.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) ||
        (pin.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)))
        return EPERM;
    if (isdir) {
        int empty = schfs_dir_empty(&VOL, obj);
        if (empty == -2) return EIO;
        if (!empty) return ENOTEMPTY;
    }
    r = schfs_dir_del(&VOL, dir, name, (unsigned)nl);
    if (r != 0)
        return err_of(r);
    DIRTY = 1;
    struct schfs_timespec t = now();
    iget(dir, &pin);
    if (isdir && pin.nlink > 2)
        pin.nlink--;
    pin.mtime = pin.ctime = t;
    iput_(dir, &pin);
    iget(obj, &in);
    in.nlink = isdir ? 0 : (in.nlink ? in.nlink - 1 : 0);
    in.ctime = t;
    iput_(obj, &in);
    maybe_free(obj);
    return 0;
}

static void
op_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    int e;
    LOCKED(e = READONLY ? EROFS : remove_name(to_obj(parent), name, 0));
    fuse_reply_err(req, e);
}

static void
op_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    int e;
    LOCKED(e = READONLY ? EROFS : remove_name(to_obj(parent), name, 1));
    fuse_reply_err(req, e);
}

static int
do_rename(uint64_t od, const char *on, uint64_t nd, const char *nn, unsigned flags)
{
    size_t onl = strlen(on), nnl = strlen(nn);
    if (nnl > SCHFS_NAME_MAX)
        return ENAMETOOLONG;
    if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
        return EINVAL;
    struct schfs_cursor c;
    uint64_t src, dst = 0;
    uint16_t sty, dty = 0;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    if (schfs_dir_lookup(&VOL, &c, od, on, (unsigned)onl, &src, &sty) != 0)
        return ENOENT;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    int have = schfs_dir_lookup(&VOL, &c, nd, nn, (unsigned)nnl, &dst, &dty) == 0;
    if (have && dst == src)
        return 0;
    if ((flags & RENAME_NOREPLACE) && have)
        return EEXIST;
    if ((flags & RENAME_EXCHANGE) && !have)
        return ENOENT;

    struct schfs_inode sin, odin, ndin;
    if (iget(src, &sin) || iget(od, &odin) || iget(nd, &ndin))
        return EIO;
    if ((sin.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) ||
        (odin.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) ||
        (ndin.flags & SCHFS_I_IMMUTABLE))
        return EPERM;
    struct schfs_timespec t = now();
    int r;

    if (flags & RENAME_EXCHANGE) {
        r = schfs_dir_del(&VOL, od, on, (unsigned)onl);
        if (!r) r = schfs_dir_del(&VOL, nd, nn, (unsigned)nnl);
        if (!r) r = schfs_dir_add(&VOL, od, on, (unsigned)onl, dst, dty);
        if (!r) r = schfs_dir_add(&VOL, nd, nn, (unsigned)nnl, src, sty);
        if (r) return err_of(r);
        DIRTY = 1;
        if (od != nd) {
            struct schfs_inode a, b;
            iget(src, &a); iget(dst, &b);
            if (sty == SCHFS_T_DIR) a.parent = nd;
            if (dty == SCHFS_T_DIR) b.parent = od;
            a.ctime = b.ctime = t;
            iput_(src, &a); iput_(dst, &b);
            int moved = (sty == SCHFS_T_DIR) - (dty == SCHFS_T_DIR);
            iget(od, &odin); odin.nlink -= moved; odin.mtime = odin.ctime = t; iput_(od, &odin);
            iget(nd, &ndin); ndin.nlink += moved; ndin.mtime = ndin.ctime = t; iput_(nd, &ndin);
        } else {
            touch(od, 1, 1);
            touch(src, 0, 1);
            touch(dst, 0, 1);
        }
        return 0;
    }

    if (have) {
        int sdir = sty == SCHFS_T_DIR, ddir = dty == SCHFS_T_DIR;
        if (sdir && !ddir) return ENOTDIR;
        if (!sdir && ddir) return EISDIR;
        int e = remove_name(nd, nn, -1);
        if (e) return e;
    }
    r = schfs_dir_add(&VOL, nd, nn, (unsigned)nnl, src, sty);
    if (!r) r = schfs_dir_del(&VOL, od, on, (unsigned)onl);
    if (r) return err_of(r);
    DIRTY = 1;
    iget(src, &sin);
    sin.ctime = t;
    if (sty == SCHFS_T_DIR && od != nd) {
        sin.parent = nd;
        iget(od, &odin); odin.nlink--; iput_(od, &odin);
        iget(nd, &ndin); ndin.nlink++; iput_(nd, &ndin);
    }
    iput_(src, &sin);
    touch(od, 1, 1);
    if (nd != od)
        touch(nd, 1, 1);
    return 0;
}

static void
op_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
          fuse_ino_t newparent, const char *newname, unsigned int flags)
{
    int e;
    LOCKED(e = READONLY ? EROFS
             : do_rename(to_obj(parent), name, to_obj(newparent), newname, flags));
    fuse_reply_err(req, e);
}

static void
op_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname)
{
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino), dir = to_obj(newparent);
    size_t nl = strlen(newname);
    struct schfs_inode in, pin;
    int e = 0;
    if (READONLY) e = EROFS;
    else if (nl > SCHFS_NAME_MAX) e = ENAMETOOLONG;
    else if (iget(obj, &in) || iget(dir, &pin)) e = EIO;
    else if (schfs_itype(&in) == SCHFS_T_DIR) e = EPERM;
    else if ((in.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) ||
             (pin.flags & SCHFS_I_IMMUTABLE)) e = EPERM;
    else if (in.nlink >= 65000) e = EMLINK;
    else if (low_space(2, 0)) e = ENOSPC;
    else {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        uint64_t ex;
        if (schfs_dir_lookup(&VOL, &c, dir, newname, (unsigned)nl, &ex, NULL) == 0)
            e = EEXIST;
        else {
            int r = schfs_dir_add(&VOL, dir, newname, (unsigned)nl, obj, schfs_itype(&in));
            if (r) e = err_of(r);
            else {
                DIRTY = 1;
                struct schfs_timespec t = now();
                iget(obj, &in);
                in.nlink++;
                in.ctime = t;
                iput_(obj, &in);
                touch(dir, 1, 1);
                iget(obj, &in);
            }
        }
    }
    if (e) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, e);
        return;
    }
    reply_entry(req, obj, &in);
    pthread_mutex_unlock(&LOCK);
}

static void
op_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    pthread_mutex_lock(&LOCK);
    struct schfs_inode in;
    int r = iget(to_obj(ino), &in);
    int e = r ? err_of(r) : 0;
    int acc = fi->flags & O_ACCMODE;
    if (!e && acc != O_RDONLY) {
        if (READONLY)
            e = EROFS;
        else if (in.flags & SCHFS_I_IMMUTABLE)
            e = EPERM;
        else if ((in.flags & SCHFS_I_APPEND) &&
                 (!(fi->flags & O_APPEND) || (fi->flags & O_TRUNC)))
            e = EPERM;
    }
    // libfuse asks for atomic O_TRUNC, so the kernel leaves the truncation
    // to open -- which used to ignore it, and a file opened with O_TRUNC kept
    // what it held (xfstests generic/130).
    if (!e && (fi->flags & O_TRUNC) && acc != O_RDONLY &&
        schfs_itype(&in) == SCHFS_T_FILE && in.size) {
        uint64_t obj = to_obj(ino);
        int r = schfs_file_truncate(&VOL, obj, 0, DATABLK);
        if (r) e = err_of(r);
        else {
            DIRTY = 1;
            iget(obj, &in);
            in.mtime = in.ctime = now();
            kill_priv(req, &in);
            iput_(obj, &in);
        }
    }
    pthread_mutex_unlock(&LOCK);
    if (e)
        fuse_reply_err(req, e);
    else
        fuse_reply_open(req, fi);
}

static void
op_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
        struct fuse_file_info *fi)
{
    (void)fi;
    char *buf = malloc(size ? size : 1);
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    size_t done = 0;
    long r = 0;
    while (done < size) {
        unsigned want = size - done > (1u << 20) ? (1u << 20) : (unsigned)(size - done);
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        r = schfs_file_read(&VOL, &c, obj, (uint64_t)off + done, buf + done, want, DATABLK);
        if (r <= 0)
            break;
        done += (size_t)r;
        if ((unsigned)r < want)
            break;
    }
    pthread_mutex_unlock(&LOCK);
    if (r < 0 && done == 0)
        fuse_reply_err(req, err_of((int)r));
    else
        fuse_reply_buf(req, buf, done);
    free(buf);
}

static void
op_write(fuse_req_t req, fuse_ino_t ino, const char *buf, size_t size,
         off_t off, struct fuse_file_info *fi)
{
    (void)fi;
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    int e = 0;
    if (READONLY) e = EROFS;
    else if ((uint64_t)off + size > (uint64_t)INT64_MAX) e = EFBIG;  /* past Linux's largest file */
    else if (iget(obj, &in)) e = EIO;
    else if (in.flags & SCHFS_I_IMMUTABLE) e = EPERM;
    else if ((in.flags & SCHFS_I_APPEND) && (uint64_t)off != in.size) e = EPERM;
    else e = data_space_error((size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE);
    size_t done = 0;
    while (!e && done < size) {
        unsigned want = size - done > (1u << 20) ? (1u << 20) : (unsigned)(size - done);
        long w = schfs_file_write(&VOL, obj, (uint64_t)off + done, buf + done, want, DATABLK);
        if (w <= 0) {
            if (done == 0)
                e = w == -3 ? ENOSPC : EIO;
            break;
        }
        done += (size_t)w;
        DIRTY = 1;
        commit_if_tied_up();
    }
    if (done) {
        DIRTY = 1;
        iget(obj, &in);
        in.mtime = in.ctime = now();
        // A write by anyone clears set-user-id, and set-group-id where the
        // group may execute, as Linux's file_remove_privs does.
        kill_priv(req, &in);
        iput_(obj, &in);
    }
    pthread_mutex_unlock(&LOCK);
    if (e)
        fuse_reply_err(req, e);
    else
        fuse_reply_write(req, done);
}

static void
op_fsync(fuse_req_t req, fuse_ino_t ino, int datasync, struct fuse_file_info *fi)
{
    (void)ino; (void)datasync; (void)fi;
    int r;
    LOCKED(r = commit_locked());
    fuse_reply_err(req, r ? EIO : 0);
}

static void
op_flush(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino; (void)fi;
    fuse_reply_err(req, 0);
}

static void
op_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino; (void)fi;
    fuse_reply_err(req, 0);
}

static void
op_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    struct schfs_inode in;
    int r;
    uint64_t next = 0;
    // Where the directory's entries end as it is opened. Readdir stops there,
    // so a name renamed or created while a reader walks the directory -- which
    // takes a new, higher index -- is not met a second time and a walk always
    // ends, as btrfs does it (xfstests generic/736). A rewind looks again.
    LOCKED(r = iget(to_obj(ino), &in); if (!r) dirindex_next(&VOL, to_obj(ino), &next));
    // Per open, in memory the handle points at: the copy of fi readdir is
    // given is not kept, so a limit refreshed by rewinddir has to live here.
    uint64_t *lim = malloc(sizeof *lim);
    *lim = next;
    fi->fh = (uint64_t)(uintptr_t)lim;
    if (r)
        fuse_reply_err(req, err_of(r));
    else if (schfs_itype(&in) != SCHFS_T_DIR)
        fuse_reply_err(req, ENOTDIR);
    else
        fuse_reply_open(req, fi);
}

static void
op_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
    (void)ino;
    free((void *)(uintptr_t)fi->fh);
    fuse_reply_err(req, 0);
}

struct rd {
    fuse_req_t req;
    char      *buf;
    size_t     size, used;
    uint64_t   limit;      /* first index past what was there at opendir */
};

static int
rd_one(uint64_t obj, uint16_t type, const char *name, unsigned namelen,
       uint64_t index, void *arg)
{
    struct rd *d = arg;
    if (d->limit && index >= d->limit)
        return 1;
    char nm[SCHFS_NAME_MAX + 1];
    memcpy(nm, name, namelen);
    nm[namelen] = 0;
    struct stat st;
    memset(&st, 0, sizeof st);
    st.st_ino = to_ino(obj);
    st.st_mode = (mode_t)type << 12;
    size_t need = fuse_add_direntry(d->req, d->buf + d->used, d->size - d->used,
                                    nm, &st, (off_t)(index + 1));
    if (need > d->size - d->used)
        return 1;
    d->used += need;
    return 0;
}

// Offsets are directory indexes (SCHFS_KEY_DIRINDEX): 0 is ".", 1 is "..",
// and each real entry's d_off is its index plus one. They never move, so a
// listing resumed anywhere continues at exactly the next entry.
static void
op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
           struct fuse_file_info *fi)
{
    uint64_t *lim = fi && fi->fh ? (uint64_t *)(uintptr_t)fi->fh : NULL;
    struct rd d = { req, malloc(size), size, 0, lim ? *lim : 0 };
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    // rewinddir: what was added since opendir is seen from here on
    // (xfstests generic/471), as btrfs refreshes its last index there.
    if (off == 0 && lim) {
        uint64_t next = 0;
        if (dirindex_next(&VOL, obj, &next) == 0)
            d.limit = *lim = next;
    }
    struct schfs_inode in;
    int r = iget(obj, &in);
    if (r == 0) {
        struct stat st;
        memset(&st, 0, sizeof st);
        st.st_mode = S_IFDIR;
        if (off < 1) {
            st.st_ino = ino;
            size_t need = fuse_add_direntry(req, d.buf, d.size, ".", &st, 1);
            if (need <= d.size) { d.used += need; off = 1; }
        }
        if (off < 2 && off >= 1) {
            st.st_ino = to_ino(in.parent ? in.parent : obj);
            size_t need = fuse_add_direntry(req, d.buf + d.used, d.size - d.used,
                                            "..", &st, 2);
            if (need <= d.size - d.used) { d.used += need; off = 2; }
        }
        if (off >= 2) {
            struct schfs_cursor c;
            schfs_cursor_init(&c, &VOL.tree, CURBLK);
            r = schfs_dir_iterate_from(&VOL, &c, obj, (uint64_t)off, rd_one, &d);
            if (r == 1)
                r = 0;
        }
    }
    pthread_mutex_unlock(&LOCK);
    if (r < 0)
        fuse_reply_err(req, EIO);
    else
        fuse_reply_buf(req, d.buf, d.used);
    free(d.buf);
}

static void
op_statfs(fuse_req_t req, fuse_ino_t ino)
{
    (void)ino;
    struct statvfs s;
    memset(&s, 0, sizeof s);
    pthread_mutex_lock(&LOCK);
    uint64_t freeb = VOL.space.nblocks ? VOL.space.free_blocks : VOL.free_blocks;
    uint64_t avail = READONLY ? 0 : schfs_space_avail(&VOL.space, freeb);
    s.f_bsize   = SCHFS_BLKSIZE;
    s.f_frsize  = SCHFS_BLKSIZE;
    s.f_blocks  = VOL.total_blocks;
    s.f_bfree   = freeb;
    s.f_bavail  = avail;
    // Objects cost tree records, not a fixed table, so the honest count of
    // free inodes is "as many as there is room for".
    s.f_files   = VOL.next_objectid + avail;
    s.f_ffree   = avail;
    s.f_favail  = avail;
    s.f_namemax = SCHFS_NAME_MAX;
    pthread_mutex_unlock(&LOCK);
    fuse_reply_statfs(req, &s);
}

static void
op_setxattr(fuse_req_t req, fuse_ino_t ino, const char *name, const char *value,
            size_t size, int flags)
{
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    size_t nl = strlen(name);
    struct schfs_inode in;
    int e = 0;
    if (READONLY) e = EROFS;
    else if (nl == 0 || nl > SCHFS_ATTR_NAME_MAX) e = ERANGE;
    else if (size > SCHFS_ATTR_VALUE_MAX) e = E2BIG;
    else if (iget(obj, &in)) e = EIO;
    else if (in.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) e = EPERM;
    else if (low_space(2, (size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE)) e = ENOSPC;
    else {
        unsigned have = 0;
        int g = schfs_attr_get(&VOL, obj, name, (unsigned)nl, NULL, 0, &have, NULL);
        if ((flags & XATTR_CREATE) && g == 1) e = EEXIST;
        else if ((flags & XATTR_REPLACE) && g != 1) e = ENODATA;
        else {
            int absorbed = 0;
            if (!strcmp(name, ACL_ACCESS)) {
                int a = acl_set_access(obj, &in, value, size);
                if (a < 0) e = -a;
                absorbed = a == 1;
                // Setting an access ACL is a chmod, and drops set-group-id
                // for a caller outside the group (posix_acl_update_mode).
                if (!e && (in.mode & S_ISGID) && fuse_req_ctx(req)->uid != 0 &&
                    !in_group(req, in.gid))
                    in.mode &= ~S_ISGID;
                if (!e) { in.ctime = now(); iput_(obj, &in); }
            } else if (!strcmp(name, ACL_DEFAULT)) {
                struct acl d;
                if (schfs_itype(&in) != SCHFS_T_DIR) e = EACCES;
                else if (acl_parse(value, size, &d)) e = EINVAL;
                else { in.flags |= SCHFS_I_ACL_DEFAULT; iput_(obj, &in); }
            }
            if (!e && !absorbed) {
                int r = schfs_attr_set(&VOL, obj, name, (unsigned)nl, value,
                                       (unsigned)size, SCHFS_ATTR_RAW, DATABLK);
                if (r) e = r == -3 ? ENOSPC : EIO;
            }
            if (!e) {
                DIRTY = 1;
                touch(obj, 0, 1);
            }
        }
    }
    pthread_mutex_unlock(&LOCK);
    fuse_reply_err(req, e);
}

static void
op_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size)
{
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    size_t nl = strlen(name);
    unsigned vl = 0;
    int g = nl && nl <= SCHFS_ATTR_NAME_MAX
          ? schfs_attr_get(&VOL, obj, name, (unsigned)nl, NULL, 0, &vl, NULL) : 0;
    if (g != 1) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, g == 0 ? ENODATA : EIO);
        return;
    }
    if (size == 0) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_xattr(req, vl);
        return;
    }
    if (size < vl) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, ERANGE);
        return;
    }
    char *buf = malloc(vl ? vl : 1);
    g = schfs_attr_get(&VOL, obj, name, (unsigned)nl, buf, vl, &vl, NULL);
    pthread_mutex_unlock(&LOCK);
    if (g != 1)
        fuse_reply_err(req, EIO);
    else
        fuse_reply_buf(req, buf, vl);
    free(buf);
}

struct lx { char *buf; size_t used, cap; };

static int
lx_one(const char *name, unsigned namelen, const void *val, unsigned vallen,
       uint16_t type, void *arg)
{
    struct lx *l = arg;
    (void)val; (void)vallen; (void)type;
    if (l->used + namelen + 1 > l->cap) {
        l->cap = (l->used + namelen + 1) * 2;
        l->buf = realloc(l->buf, l->cap);
    }
    memcpy(l->buf + l->used, name, namelen);
    l->buf[l->used + namelen] = 0;
    l->used += namelen + 1;
    return 0;
}

static void
op_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size)
{
    struct lx l = { NULL, 0, 0 };
    pthread_mutex_lock(&LOCK);
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    int r = schfs_attr_iterate(&VOL, &c, to_obj(ino), lx_one, &l);
    pthread_mutex_unlock(&LOCK);
    if (r < 0)
        fuse_reply_err(req, EIO);
    else if (size == 0)
        fuse_reply_xattr(req, l.used);
    else if (size < l.used)
        fuse_reply_err(req, ERANGE);
    else
        fuse_reply_buf(req, l.buf, l.used);
    free(l.buf);
}

static void
op_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name)
{
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    size_t nl = strlen(name);
    struct schfs_inode in;
    unsigned vl;
    int e = 0;
    if (READONLY) e = EROFS;
    else if (iget(obj, &in)) e = EIO;
    else if (in.flags & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) e = EPERM;
    else if (nl == 0 || nl > SCHFS_ATTR_NAME_MAX ||
             schfs_attr_get(&VOL, obj, name, (unsigned)nl, NULL, 0, &vl, NULL) != 1)
        e = ENODATA;
    else if (schfs_attr_del(&VOL, obj, name, (unsigned)nl)) e = EIO;
    else {
        DIRTY = 1;
        iget(obj, &in);
        if (!strcmp(name, ACL_ACCESS))  in.flags &= ~SCHFS_I_ACL_ACCESS;
        if (!strcmp(name, ACL_DEFAULT)) in.flags &= ~SCHFS_I_ACL_DEFAULT;
        in.ctime = now();
        iput_(obj, &in);
    }
    pthread_mutex_unlock(&LOCK);
    fuse_reply_err(req, e);
}

// Only growing the file: SchFS reads an unwritten range as zeros, so a hole
// up to the new size is exactly what fallocate's mode 0 promises to read back.
// Punching and collapsing are refused rather than half done.
static int data_from(uint64_t obj, uint64_t fblk, uint64_t *start, uint64_t *n);

// fallocate's mode 0 and KEEP_SIZE: the blocks really allocated, so a later
// write into the range cannot fail for want of space or change how much the
// file holds (xfstests generic/568). SchFS has no unwritten extents, so a hole
// in the range is filled with written zeros. Past the end of the file KEEP_SIZE
// allocates nothing: an extent beyond the size is damage to the format.
// Punching and collapsing are refused rather than half done.
static void
op_fallocate(fuse_req_t req, fuse_ino_t ino, int mode, off_t off, off_t len,
             struct fuse_file_info *fi)
{
    (void)fi;
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    int e = 0;
    if (mode & ~FALLOC_FL_KEEP_SIZE) e = EOPNOTSUPP;
    else if (off < 0 || len <= 0) e = EINVAL;
    else if ((uint64_t)off + (uint64_t)len > (uint64_t)INT64_MAX) e = EFBIG;
    else if (READONLY) e = EROFS;
    else if (iget(obj, &in)) e = EIO;
    else if (in.flags & SCHFS_I_IMMUTABLE) e = EPERM;
    else if ((in.flags & SCHFS_I_APPEND) && !(mode & FALLOC_FL_KEEP_SIZE)) e = EPERM;
    else e = data_space_error(((uint64_t)len + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE);
    if (!e) {
        uint64_t end = (uint64_t)off + (uint64_t)len;
        if (!(mode & FALLOC_FL_KEEP_SIZE) && end > in.size) {
            int r = schfs_file_truncate(&VOL, obj, end, DATABLK);
            if (r) e = err_of(r);
            else { DIRTY = 1; iget(obj, &in); }
        }
        uint64_t lim = end < in.size ? end : in.size;
        static char zero[1 << 20];
        uint64_t b = (uint64_t)off / SCHFS_BLKSIZE;
        uint64_t last = (lim + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;
        while (!e && b < last) {
            uint64_t st, n;
            struct schfs_extent x;
            int m = extent_find(&VOL, obj, b, &st, &x);
            if (m < 0) { e = EIO; break; }
            if (m == 1) { b = st + x.nblocks; continue; }
            // A hole from b: up to the next extent, the range's end, or 1 MiB.
            uint64_t hole_end = last;
            if (data_from(obj, b, &st, &n) == 1 && st < hole_end) hole_end = st;
            uint64_t cnt = hole_end - b;
            if (cnt > sizeof zero / SCHFS_BLKSIZE) cnt = sizeof zero / SCHFS_BLKSIZE;
            uint64_t at = b * SCHFS_BLKSIZE;
            uint64_t bytes = cnt * SCHFS_BLKSIZE;
            if (at + bytes > in.size) bytes = in.size - at;      /* never past the size */
            long w = schfs_file_write(&VOL, obj, at, zero, (unsigned)bytes, DATABLK);
            if (w <= 0) { e = w == -3 ? ENOSPC : EIO; break; }
            DIRTY = 1;
            b += cnt;
            commit_if_tied_up();
        }
        if (!e) {
            iget(obj, &in);
            in.ctime = now();
            if (!(mode & FALLOC_FL_KEEP_SIZE)) in.mtime = in.ctime;
            kill_priv(req, &in);
            iput_(obj, &in);
        }
    }
    pthread_mutex_unlock(&LOCK);
    fuse_reply_err(req, e);
}

// chattr and lsattr: FS_IOC_GETFLAGS / SETFLAGS, whose values are Linux's
// FS_*_FL and what SchFS stores. And FS_IOC_FSGETXATTR / FSSETXATTR, the
// newer struct fsxattr form, which is what Linux's FUSE asks for when it
// reads the current flags before changing them -- without it chattr gets
// "Operation not supported". Its xflags use other bit values.
static const struct { unsigned fl, xfl; } XFLAG_MAP[] = {
    { SCHFS_I_IMMUTABLE, FS_XFLAG_IMMUTABLE },
    { SCHFS_I_APPEND,    FS_XFLAG_APPEND },
    { SCHFS_I_SYNC,      FS_XFLAG_SYNC },
    { SCHFS_I_NOATIME,   FS_XFLAG_NOATIME },
    { SCHFS_I_NODUMP,    FS_XFLAG_NODUMP },
};

static int
set_flags(fuse_req_t req, uint64_t obj, struct schfs_inode *in, unsigned want)
{
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    if (READONLY) return EROFS;
    if (want & ~SCHFS_I_USER_MASK) return EOPNOTSUPP;
    if (ctx->uid != 0 && ctx->uid != in->uid) return EPERM;
    // Immutable and append-only are root's to change, as on Linux.
    if (((want ^ in->flags) & (SCHFS_I_IMMUTABLE | SCHFS_I_APPEND)) && ctx->uid != 0)
        return EPERM;
    in->flags = (in->flags & ~SCHFS_I_USER_MASK) | want;
    in->ctime = now();
    iput_(obj, in);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Snapshots and scrub: include/uapi/schfs.h, what `schfs` sends       */
/* ------------------------------------------------------------------ */

// Scrub reads the medium, not the cache: a block the cache holds clean says
// nothing about what is on the disk. One it holds dirty has not reached the
// disk yet and is the truth.
static int
scrub_read(void *ctx, uint64_t b, void *buf)
{
    (void)ctx;
    if (b >= DEVBLOCKS)
        return -1;
    struct cblk *c = cache_find(b);
    if (c && c->dirty) {
        memcpy(buf, c->data, SCHFS_BLKSIZE);
        return 0;
    }
    return pread(DEVFD, buf, SCHFS_BLKSIZE, (off_t)b * SCHFS_BLKSIZE)
           == SCHFS_BLKSIZE ? 0 : -1;
}

static int
maint_err(int r)
{
    switch (r) {
    case -1: return ENOENT;
    case -3: return ENOSPC;
    case -6: return EROFS;
    case -7: return EINVAL;
    case -8: return EEXIST;
    default: return EIO;
    }
}

static int
fsnap_one(uint64_t id, const struct schfs_snap *sn, void *arg)
{
    struct schfs_ioc_snaplist *l = arg;
    if (l->count >= SCHFS_IOC_SNAPS_PER_CALL) {
        l->more = 1;
        return 1;
    }
    struct schfs_ioc_snap *e = &l->snap[l->count++];
    e->id = id;
    e->created = sn->created;
    memcpy(e->name, sn->name, SCHFS_SNAP_NAME_MAX);
    e->name[SCHFS_SNAPNAME_MAX - 1] = 0;
    return 0;
}

static void
schfs_ioctl(fuse_req_t req, unsigned cmd, const void *in_buf, size_t in_size)
{
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    static char NB[SCHFS_BLKSIZE], DB[SCHFS_BLKSIZE];
    int e = 0;

    if (cmd == SCHFS_IOC_INFO) {
        struct schfs_ioc_info in;
        LOCKED(schfs_vol_info(&VOL, &in));
        if (SNAPSHOT)
            in.readonly = 1;
        fuse_reply_ioctl(req, 0, &in, sizeof in);
        return;
    }
    if (cmd == SCHFS_IOC_SNAP_LIST) {
        struct schfs_ioc_snaplist *l = calloc(1, sizeof *l);
        if (in_size >= sizeof l->after)
            memcpy(&l->after, in_buf, sizeof l->after);
        struct schfs_cursor c;
        int r;
        LOCKED(schfs_cursor_init(&c, &VOL.tree, CURBLK);
               r = schfs_snap_iterate(&VOL, &c, l->after, fsnap_one, l));
        if (r < 0)
            fuse_reply_err(req, EIO);
        else
            fuse_reply_ioctl(req, 0, l, sizeof *l);
        free(l);
        return;
    }
    // Root's, or whoever mounted it: the daemon runs as them and the volume
    // is theirs to manage.
    if (ctx->uid != 0 && ctx->uid != getuid()) {
        fuse_reply_err(req, EPERM);
        return;
    }
    if (cmd == SCHFS_IOC_SCRUB) {
        struct schfs_ioc_scrub s;
        memset(&s, 0, sizeof s);
        memcpy(&s, in_buf, in_size < sizeof s ? in_size : sizeof s);
        int r;
        pthread_mutex_lock(&LOCK);
        int (*rd)(void *, uint64_t, void *) = VOL.dev.bread;
        VOL.dev.bread = scrub_read;
        r = schfs_scrub_step(&VOL, &s, 512, NB, DB);
        VOL.dev.bread = rd;
        pthread_mutex_unlock(&LOCK);
        if (r < 0)
            fuse_reply_err(req, r == -7 ? EINVAL : EIO);
        else
            fuse_reply_ioctl(req, 0, &s, sizeof s);
        return;
    }
    if (cmd != SCHFS_IOC_SNAP_CREATE && cmd != SCHFS_IOC_SNAP_DELETE) {
        fuse_reply_err(req, ENOTTY);
        return;
    }
    struct schfs_ioc_snap sn;
    memset(&sn, 0, sizeof sn);
    memcpy(&sn, in_buf, in_size < sizeof sn ? in_size : sizeof sn);
    sn.name[SCHFS_SNAPNAME_MAX - 1] = 0;
    unsigned nl = (unsigned)strlen(sn.name);
    pthread_mutex_lock(&LOCK);
    if (READONLY) {
        e = EROFS;
    } else {
        // The snapshot holds the committed tree, so what is written so far
        // goes into it: commit, take it, commit again.
        DIRTY = 1;
        int r = commit_locked();
        if (r == 0 && cmd == SCHFS_IOC_SNAP_CREATE) {
            uint64_t id = 0;
            r = schfs_snap_take(&VOL, sn.name, nl, &id);
            sn.id = id;
            sn.created = VOL.tree.generation;
        } else if (r == 0) {
            r = schfs_snap_remove(&VOL, sn.name, nl);
        }
        if (r == 0) {
            DIRTY = 1;
            r = commit_locked();
        }
        // A deleted snapshot's blocks are free now, not at the next mount.
        if (r == 0 && cmd == SCHFS_IOC_SNAP_DELETE)
            r = schfs_vol_rederive(&VOL);
        if (r)
            e = maint_err(r);
    }
    pthread_mutex_unlock(&LOCK);
    if (e)
        fuse_reply_err(req, e);
    else if (cmd == SCHFS_IOC_SNAP_CREATE)
        fuse_reply_ioctl(req, 0, &sn, sizeof sn);
    else
        fuse_reply_ioctl(req, 0, NULL, 0);
}

static void
op_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void *arg,
         struct fuse_file_info *fi, unsigned flags, const void *in_buf,
         size_t in_size, size_t out_size)
{
    (void)arg; (void)fi; (void)flags; (void)out_size;
    if (((cmd >> 8) & 0xff) == SCHFS_IOC_MAGIC) {
        schfs_ioctl(req, cmd, in_buf, in_size);
        return;
    }
    if (cmd != (unsigned)FS_IOC_GETFLAGS && cmd != (unsigned)FS_IOC_SETFLAGS &&
        cmd != (unsigned)FS_IOC_FSGETXATTR && cmd != (unsigned)FS_IOC_FSSETXATTR) {
        fuse_reply_err(req, ENOTTY);
        return;
    }
    pthread_mutex_lock(&LOCK);
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    if (iget(obj, &in)) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, EIO);
        return;
    }
    if (cmd == (unsigned)FS_IOC_GETFLAGS) {
        int v = (int)(in.flags & SCHFS_I_USER_MASK);
        pthread_mutex_unlock(&LOCK);
        fuse_reply_ioctl(req, 0, &v, sizeof v);
        return;
    }
    if (cmd == (unsigned)FS_IOC_FSGETXATTR) {
        struct fsxattr fx;
        memset(&fx, 0, sizeof fx);
        for (unsigned k = 0; k < sizeof XFLAG_MAP / sizeof XFLAG_MAP[0]; k++)
            if (in.flags & XFLAG_MAP[k].fl)
                fx.fsx_xflags |= XFLAG_MAP[k].xfl;
        pthread_mutex_unlock(&LOCK);
        fuse_reply_ioctl(req, 0, &fx, sizeof fx);
        return;
    }
    unsigned want = 0;
    int e = 0;
    if (cmd == (unsigned)FS_IOC_SETFLAGS) {
        int v = 0;
        if (in_size >= sizeof v)
            memcpy(&v, in_buf, sizeof v);
        want = (unsigned)v;
    } else {
        struct fsxattr fx;
        memset(&fx, 0, sizeof fx);
        memcpy(&fx, in_buf, in_size < sizeof fx ? in_size : sizeof fx);
        unsigned known = 0;
        for (unsigned k = 0; k < sizeof XFLAG_MAP / sizeof XFLAG_MAP[0]; k++) {
            known |= XFLAG_MAP[k].xfl;
            if (fx.fsx_xflags & XFLAG_MAP[k].xfl)
                want |= XFLAG_MAP[k].fl;
        }
        if (fx.fsx_xflags & ~known)
            e = EOPNOTSUPP;
        want |= in.flags & SCHFS_I_DIRSYNC;   /* not expressible as an xflag */
    }
    if (!e)
        e = set_flags(req, obj, &in, want);
    pthread_mutex_unlock(&LOCK);
    if (e) {
        fuse_reply_err(req, e);
        return;
    }
    fuse_reply_ioctl(req, 0, NULL, 0);
    // The kernel keeps the attributes it last saw and an ioctl does not tell
    // it they changed: without this, stat showed the old ctime (xfstests
    // generic/277). After the reply, so the caller is not waiting on it.
    if (SE)
        fuse_lowlevel_notify_inval_inode(SE, ino, -1, 0);
}

/* ------------------------------------------------------------------ */
/* O_TMPFILE, copy_file_range, SEEK_DATA/SEEK_HOLE, statx              */
/* ------------------------------------------------------------------ */

// An object with no name. The kernel holds it as an open file; linkat gives
// it one, and if it never gets one the last forget frees it -- or, after a
// crash, the next mount's orphan scan does.
static void
op_tmpfile(fuse_req_t req, fuse_ino_t parent, mode_t mode, struct fuse_file_info *fi)
{
    pthread_mutex_lock(&LOCK);
    uint64_t dir = to_obj(parent);
    struct schfs_inode pin, in;
    int e = 0;
    if (READONLY) e = EROFS;
    else if (iget(dir, &pin)) e = EIO;
    else if (schfs_itype(&pin) != SCHFS_T_DIR) e = ENOTDIR;
    else if (low_space(2, 0)) e = ENOSPC;
    if (e) {
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, e);
        return;
    }
    const struct fuse_ctx *ctx = fuse_req_ctx(req);
    struct acl pa, pd;
    int have_pa = 0, have_pd = 0;
    mode = (mode & 07777) | S_IFREG;
    if (POSIX_ACL)
        mode = acl_inherit(dir, mode, ctx->umask, 0, &pa, &pd, &have_pa, &have_pd);
    memset(&in, 0, sizeof in);
    in.mode = mode;
    in.uid = ctx->uid;
    in.gid = (pin.mode & S_ISGID) ? pin.gid : ctx->gid;
    in.nlink = 0;
    in.parent = dir;
    in.atime = in.mtime = in.ctime = in.btime = now();
    in.gen = VOL.tree.generation;
    if (have_pa) in.flags |= SCHFS_I_ACL_ACCESS;
    uint64_t obj = schfs_alloc_objectid(&VOL);
    DIRTY = 1;
    int r = schfs_inode_put(&VOL, obj, &in);
    if (r == 0 && have_pa)
        r = acl_store(obj, ACL_ACCESS, &pa);
    if (r != 0) {
        schfs_object_free(&VOL, obj);
        pthread_mutex_unlock(&LOCK);
        fuse_reply_err(req, err_of(r));
        return;
    }
    struct fuse_entry_param ep;
    memset(&ep, 0, sizeof ep);
    ep.ino = to_ino(obj);
    ep.generation = 1;
    fill_stat(obj, &in, &ep.attr);
    ep.attr_timeout = ep.entry_timeout = 1.0;
    ref_slot(obj, 1)->n++;
    pthread_mutex_unlock(&LOCK);
    fuse_reply_create(req, &ep, fi);
}

// A copy of a whole file into an empty or shorter one shares its blocks, as
// btrfs and XFS do: `cp` asks for exactly this, and FUSE does not pass FICLONE
// to a filesystem. Anything else is copied, up to 16 MiB a call -- the
// caller loops on a short count, as copy_file_range promises it may.
static void
op_copy_file_range(fuse_req_t req, fuse_ino_t ino_in, off_t off_in,
                   struct fuse_file_info *fi_in, fuse_ino_t ino_out, off_t off_out,
                   struct fuse_file_info *fi_out, size_t len, int flags)
{
    (void)fi_in; (void)fi_out;
    uint64_t src = to_obj(ino_in), dst = to_obj(ino_out);
    struct schfs_inode si, di;
    int e = 0;
    size_t done = 0;
    if (flags) {
        fuse_reply_err(req, EINVAL);
        return;
    }
    pthread_mutex_lock(&LOCK);
    if (READONLY) e = EROFS;
    else if ((uint64_t)off_out > (uint64_t)INT64_MAX - len) e = EFBIG;  /* past Linux's largest file */
    else if (iget(src, &si) || iget(dst, &di)) e = EIO;
    else if (schfs_itype(&si) != SCHFS_T_FILE || schfs_itype(&di) != SCHFS_T_FILE) e = EINVAL;
    else if (di.flags & SCHFS_I_IMMUTABLE) e = EPERM;
    else if ((di.flags & SCHFS_I_APPEND) && (uint64_t)off_out != di.size) e = EPERM;
    else if (src == dst && off_in < off_out + (off_t)len && off_out < off_in + (off_t)len) e = EINVAL;
    if (!e && (uint64_t)off_in >= si.size)
        goto out;
    if (!e && src != dst && off_in == 0 && off_out == 0 && len >= si.size &&
        di.size <= si.size && !(di.flags & SCHFS_I_APPEND)) {
        int r = schfs_file_reflink(&VOL, src, dst);
        if (r) {
            e = err_of(r);
        } else {
            DIRTY = 1;
            done = (size_t)si.size;
            iget(dst, &di);
            di.mtime = di.ctime = now();
            iput_(dst, &di);
        }
        goto out;
    }
    if (!e) {
        size_t want = len;
        if ((uint64_t)off_in + want > si.size)
            want = (size_t)(si.size - (uint64_t)off_in);
        if (want > (16u << 20))
            want = 16u << 20;
        e = data_space_error((want + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE);
        if (e)
            goto out;
        char *buf = malloc(1u << 20);
        while (done < want) {
            unsigned n = want - done > (1u << 20) ? (1u << 20) : (unsigned)(want - done);
            struct schfs_cursor c;
            schfs_cursor_init(&c, &VOL.tree, CURBLK);
            long got = schfs_file_read(&VOL, &c, src, (uint64_t)off_in + done, buf, n, DATABLK);
            if (got <= 0) {
                if (!done) e = got < 0 ? EIO : 0;
                break;
            }
            long w = schfs_file_write(&VOL, dst, (uint64_t)off_out + done, buf, (unsigned)got, DATABLK);
            if (w <= 0) {
                if (!done) e = w == -3 ? ENOSPC : EIO;
                break;
            }
            DIRTY = 1;
            done += (size_t)w;
            if (w < got)
                break;
        }
        free(buf);
        if (done) {
            iget(dst, &di);
            di.mtime = di.ctime = now();
            kill_priv(req, &di);
            iput_(dst, &di);
        }
    }
out:
    pthread_mutex_unlock(&LOCK);
    if (e)
        fuse_reply_err(req, e);
    else
        fuse_reply_write(req, done);
}

// The extent covering file block `fblk`, or else the first one after it.
// 1 and *start/*n, 0 if there is none, -2 on corruption.
static int
data_from(uint64_t obj, uint64_t fblk, uint64_t *start, uint64_t *n)
{
    struct schfs_extent e;
    uint64_t st;
    int m = extent_find(&VOL, obj, fblk, &st, &e);
    if (m < 0)
        return m;
    if (m == 1) {
        *start = st;
        *n = e.nblocks;
        return 1;
    }
    struct schfs_cursor c;
    struct schfs_key k;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    schfs_mkkey(&k, obj, SCHFS_KEY_EXTENT, fblk);
    int r = schfs_cursor_seek(&c, &k);
    if (r == -2)
        return -2;
    const struct schfs_key *got = r == 0 ? schfs_cursor_key(&c) : NULL;
    unsigned len;
    const struct schfs_extent *x = got ? schfs_cursor_val(&c, &len) : NULL;
    if (!got || got->objectid != obj || got->type != SCHFS_KEY_EXTENT || !x ||
        len != sizeof *x)
        return 0;
    *start = got->offset;
    *n = x->nblocks;
    return 1;
}

static void
op_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence, struct fuse_file_info *fi)
{
    (void)fi;
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    off_t res = -1;
    int e = 0;
    pthread_mutex_lock(&LOCK);
    if (iget(obj, &in)) e = EIO;
    else if (whence != SEEK_DATA && whence != SEEK_HOLE) e = EINVAL;
    else if (off < 0) e = ENXIO;
    else if ((uint64_t)off >= in.size) e = ENXIO;
    else {
        uint64_t fblk = (uint64_t)off / SCHFS_BLKSIZE, st = 0, n = 0;
        if (whence == SEEK_DATA) {
            int m = data_from(obj, fblk, &st, &n);
            if (m < 0) e = EIO;
            else if (m == 0) e = ENXIO;
            else {
                uint64_t at = st * SCHFS_BLKSIZE;
                res = (off_t)(at > (uint64_t)off ? at : (uint64_t)off);
                if ((uint64_t)res >= in.size) e = ENXIO;
            }
        } else {
            for (;;) {
                int m = data_from(obj, fblk, &st, &n);
                if (m < 0) { e = EIO; break; }
                if (m == 0 || st > fblk)
                    break;                 /* fblk is in a hole */
                fblk = st + n;
                if (fblk * SCHFS_BLKSIZE >= in.size)
                    break;
            }
            uint64_t at = fblk * SCHFS_BLKSIZE;
            if (at < (uint64_t)off) at = (uint64_t)off;
            if (at > in.size) at = in.size;
            res = (off_t)at;
        }
    }
    pthread_mutex_unlock(&LOCK);
    if (e)
        fuse_reply_err(req, e);
    else
        fuse_reply_lseek(req, res);
}

#ifdef HAVE_STATX
static void
op_statx(fuse_req_t req, fuse_ino_t ino, int flags, int mask, struct fuse_file_info *fi)
{
    (void)flags; (void)mask; (void)fi;
    uint64_t obj = to_obj(ino);
    struct schfs_inode in;
    int r;
    LOCKED(r = iget(obj, &in));
    if (r) {
        fuse_reply_err(req, err_of(r));
        return;
    }
    struct statx x;
    memset(&x, 0, sizeof x);
    x.stx_mask = STATX_BASIC_STATS | STATX_BTIME;
    x.stx_blksize = SCHFS_BLKSIZE;
    x.stx_nlink = in.nlink;
    x.stx_uid = in.uid;
    x.stx_gid = in.gid;
    x.stx_mode = (uint16_t)in.mode;
    x.stx_ino = to_ino(obj);
    x.stx_size = in.size;
    x.stx_blocks = in.blocks * (SCHFS_BLKSIZE / 512);
    x.stx_atime.tv_sec = in.atime.sec; x.stx_atime.tv_nsec = in.atime.nsec;
    x.stx_btime.tv_sec = in.btime.sec; x.stx_btime.tv_nsec = in.btime.nsec;
    x.stx_ctime.tv_sec = in.ctime.sec; x.stx_ctime.tv_nsec = in.ctime.nsec;
    x.stx_mtime.tv_sec = in.mtime.sec; x.stx_mtime.tv_nsec = in.mtime.nsec;
    x.stx_rdev_major = in.rdev_major;
    x.stx_rdev_minor = in.rdev_minor;
    if (in.flags & SCHFS_I_IMMUTABLE) x.stx_attributes |= STATX_ATTR_IMMUTABLE;
    if (in.flags & SCHFS_I_APPEND)    x.stx_attributes |= STATX_ATTR_APPEND;
    if (in.flags & SCHFS_I_NODUMP)    x.stx_attributes |= STATX_ATTR_NODUMP;
    x.stx_attributes_mask = STATX_ATTR_IMMUTABLE | STATX_ATTR_APPEND | STATX_ATTR_NODUMP;
    fuse_reply_statx(req, 0, &x, 1.0);
}
#endif

static const struct fuse_lowlevel_ops OPS = {
    .init         = op_init,
    .destroy      = op_destroy,
    .lookup       = op_lookup,
    .forget       = op_forget,
    .forget_multi = op_forget_multi,
    .getattr      = op_getattr,
    .setattr      = op_setattr,
    .readlink     = op_readlink,
    .mknod        = op_mknod,
    .mkdir        = op_mkdir,
    .unlink       = op_unlink,
    .rmdir        = op_rmdir,
    .symlink      = op_symlink,
    .rename       = op_rename,
    .link         = op_link,
    .open         = op_open,
    .read         = op_read,
    .write        = op_write,
    .flush        = op_flush,
    .release      = op_release,
    .fsync        = op_fsync,
    .opendir      = op_opendir,
    .readdir      = op_readdir,
    .releasedir   = op_releasedir,
    .fsyncdir     = op_fsync,
    .statfs       = op_statfs,
    .setxattr     = op_setxattr,
    .getxattr     = op_getxattr,
    .listxattr    = op_listxattr,
    .removexattr  = op_removexattr,
    .create       = op_create,
    .fallocate    = op_fallocate,
    .ioctl        = op_ioctl,
    .tmpfile      = op_tmpfile,
    .copy_file_range = op_copy_file_range,
    .lseek        = op_lseek,
#ifdef HAVE_STATX
    .statx        = op_statx,
#endif
};

/* ------------------------------------------------------------------ */
/* Mounting                                                            */
/* ------------------------------------------------------------------ */

static int
open_volume(const char *path)
{
    if (cache_init() != 0) {
        fprintf(stderr, "schfs-fuse: cannot allocate the block cache\n");
        return -1;
    }
    // A block device is opened exclusively, so two mounts of one volume are
    // impossible -- including the moment after an unmount, when the previous
    // daemon is still writing its final commit: this one waits for it (up to
    // a minute) instead of reading a volume that is being written.
    struct stat pst;
    int flags = READONLY ? O_RDONLY : O_RDWR;
    if (stat(path, &pst) == 0 && S_ISBLK(pst.st_mode) && !SNAPSHOT)
        flags |= O_EXCL;
    for (int tries = 0; ; tries++) {
        DEVFD = open(path, flags);
        if (DEVFD >= 0 || errno != EBUSY || tries >= 600)
            break;
        usleep(100000);
    }
    if (DEVFD < 0) {
        perror(path);
        return -1;
    }
    struct stat st;
    fstat(DEVFD, &st);
    uint64_t bytes = (uint64_t)st.st_size;
    if (S_ISBLK(st.st_mode))
        ioctl(DEVFD, BLKGETSIZE64, &bytes);
    DEVBLOCKS = bytes / SCHFS_BLKSIZE;

    struct schfs_bdev bd;
    memset(&bd, 0, sizeof bd);
    bd.bread = dev_read;
    bd.bwrite = dev_write;
    bd.balloc = dev_alloc;
    bd.balloc_run = dev_alloc_run;
    bd.bfree = dev_free;
    bd.bflush = dev_flush;
    int r = schfs_vol_open(&VOL, &bd, &CTX, page_alloc, free);
    if (r == -1) {
        fprintf(stderr, "schfs-fuse: %s: not a SchFS volume\n", path);
        return -1;
    }
    if (r == -3) {
        fprintf(stderr, "schfs-fuse: %s: written by a newer SchFS than this one\n", path);
        return -1;
    }
    if (r != 0) {
        fprintf(stderr, "schfs-fuse: %s: cannot be read (%d)\n", path, r);
        return -1;
    }
    if (VOL.readonly)
        READONLY = 1;
    // A snapshot: the same volume, its tree pointed at the retained root.
    // Read-only, and never the orphan sweep below -- that is the live
    // volume's to do.
    if (SNAPSHOT) {
        struct schfs_cursor c;
        struct schfs_snap sn;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        if (schfs_snap_lookup(&VOL, &c, SNAPSHOT, (unsigned)strlen(SNAPSHOT), NULL, &sn) != 0) {
            fprintf(stderr, "schfs-fuse: %s: no snapshot named '%s'\n", path, SNAPSHOT);
            return -1;
        }
        VOL.tree.root     = sn.root;
        VOL.tree.root_crc = sn.root_crc;
        VOL.tree.root_gen = sn.root_generation;
        VOL.readonly      = 1;
        READONLY          = 1;
        schfs_cache_invalidate();
        return 0;
    }
    if (VOL.recovered)
        fprintf(stderr, "schfs-fuse: %s: %d newer transaction group(s) were "
                "unreadable; mounted the newest intact one\n", path, VOL.recovered);
    // Objects that lost their last name while open, before the machine
    // stopped: nothing can reach them, so they go now.
    if (VOL.norphans && !READONLY) {
        for (int i = 0; i < VOL.norphans; i++)
            schfs_object_free(&VOL, VOL.orphans[i]);
        DIRTY = 1;
        commit_locked();
    }
    return 0;
}

int
main(int argc, char *argv[])
{
    struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
    const char *device = NULL, *mountpoint = NULL;
    int foreground = 0;

    fuse_opt_add_arg(&args, argv[0]);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            char opts[4096];
            snprintf(opts, sizeof opts, "%s", argv[i + 1]);
            // snapshot=NAME is ours; the rest goes to FUSE, which refuses
            // an option it does not know.
            char pass[4096] = "";
            for (char *t = strtok(opts, ","); t; t = strtok(NULL, ",")) {
                if (strcmp(t, "ro") == 0)
                    READONLY = 1;
                // Report the type as plain "fuse", not "fuse.schfs": what
                // xfstests insists on, as it compares df's type with FSTYP.
                if (strcmp(t, "nosubtype") == 0) {
                    NOSUBTYPE = 1;
                    continue;
                }
                if (strncmp(t, "snapshot=", 9) == 0) {
                    SNAPSHOT = strdup(t + 9);
                    READONLY = 1;
                    continue;
                }
                if (pass[0])
                    strncat(pass, ",", sizeof pass - strlen(pass) - 1);
                strncat(pass, t, sizeof pass - strlen(pass) - 1);
            }
            i++;
            if (pass[0]) {
                fuse_opt_add_arg(&args, "-o");
                fuse_opt_add_arg(&args, pass);
            }
        } else if (strcmp(argv[i], "-f") == 0) {
            foreground = 1;
        } else if (strcmp(argv[i], "-d") == 0) {
            foreground = 1;
            fuse_opt_add_arg(&args, "-d");
        } else if (!device) {
            device = argv[i];
        } else if (!mountpoint) {
            mountpoint = argv[i];
        } else {
            fprintf(stderr, "schfs-fuse: too many arguments\n");
            return 1;
        }
    }
    if (!device || !mountpoint) {
        fprintf(stderr, "usage: schfs-fuse DEVICE MOUNTPOINT [-o ro,snapshot=NAME,...] [-f] [-d]\n");
        return 1;
    }
    // The kernel checks permissions from the mode bits it was given, as for
    // any local filesystem.
    // fsname is the device: what df and /proc/mounts show.
    char opt[4200];
    snprintf(opt, sizeof opt, NOSUBTYPE ? "default_permissions,fsname=%s"
                                        : "default_permissions,fsname=%s,subtype=schfs", device);
    fuse_opt_add_arg(&args, "-o");
    fuse_opt_add_arg(&args, opt);

    if (open_volume(device) != 0)
        return 1;

    struct fuse_session *se = fuse_session_new(&args, &OPS, sizeof OPS, NULL);
    if (!se)
        return 1;
    SE = se;
    if (fuse_set_signal_handlers(se) != 0 || fuse_session_mount(se, mountpoint) != 0)
        return 1;
    fuse_daemonize(foreground);

    pthread_t th;
    pthread_create(&th, NULL, committer, NULL);
    int r = fuse_session_loop(se);
    STOP = 1;

    fuse_session_unmount(se);
    fuse_remove_signal_handlers(se);
    fuse_session_destroy(se);
    pthread_mutex_lock(&LOCK);
    int commit_status = commit_locked();
    pthread_mutex_unlock(&LOCK);
    int sync_status = fsync(DEVFD);
    if (commit_status || sync_status)
        fprintf(stderr, "schfs-fuse: could not sync changes on unmount\n");
    close(DEVFD);
    fuse_opt_free_args(&args);
    return r || commit_status || sync_status ? 1 : 0;
}
