// SPDX-License-Identifier: GPL-2.0-or-later
//
// Attributes, and the index over them.
//
// An attribute is a named value on an object -- Linux's extended attribute,
// with Linux's limits (names to 255 bytes, values to 64 KiB). Small values sit
// in the record; a large one is the data of a value object of its own, which
// is how ext4 stores one too. The interesting part is not
// storing them -- that is another key type in a tree that already exists -- but
// the index: an indexed attribute gets a second set of records keyed by *value*
// rather than by object, so "every object whose `tag` is `holiday`" is a range
// scan of a few keys instead of a walk of the whole filesystem.
//
// That is the whole of what "a filesystem you can query" means here, and the
// reason the design was one B-tree with many key types from the start. There is
// no query engine, no parser and no planner; there is an index, which is the
// part that actually makes the question fast. See docs/architecture/schfs.md §6.
//
// ---------------------------------------------------------------------------
// Packed lists, again
//
// Attributes are keyed (ino, ATTR, hash-of-name) and index entries
// (name-hash, INDEX, hash-of-value). Both hash something that can collide, so
// both store a *packed list* of records rather than a single one -- the same
// shape directory entries use, for the same reason. A 64-bit hash makes a
// collision vanishingly unlikely and "vanishingly unlikely" is not "impossible".

#include "schfs_int.h"

#ifdef SCHFS_HOSTED
#include <string.h>
#else
#include "core/types.h"
#include "core/defs.h"
#endif

/* ------------------------------------------------------------------ */
/* The packed list under one name hash                                 */
/* ------------------------------------------------------------------ */

// Is the record at `off` whole and sane? Checked before anything in it is
// read: a corrupt length would otherwise walk past the end of the block.
static int
rec_ok(const char *list, unsigned off, unsigned len)
{
    if (len - off < sizeof(struct schfs_attr_rec))
        return 0;
    const struct schfs_attr_rec *a = (const struct schfs_attr_rec *)(list + off);
    if (a->namelen == 0 || a->namelen > SCHFS_ATTR_NAME_MAX)
        return 0;
    if (a->valuelen > SCHFS_ATTR_VALUE_MAX)
        return 0;
    if (!(a->flags & SCHFS_ATTR_F_OBJECT) && a->valuelen > SCHFS_ATTR_INLINE_MAX)
        return 0;
    if (off + SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a)) > len)
        return 0;
    return 1;
}

static uint64_t
rec_object(const struct schfs_attr_rec *a)
{
    uint64_t id;
    memmove(&id, (const char *)a + sizeof(*a) + a->namelen, sizeof(id));
    return id;
}

// Load the list `name` hashes to into v->dirbuf. Returns its length, 0 if
// there is none, or negative.
static int
list_load(struct schfs_vol *v, uint64_t ino, const char *name,
          unsigned namelen, struct schfs_key *k)
{
    schfs_mkkey(k, ino, SCHFS_KEY_ATTR, schfs_namehash(v, name, namelen));
    unsigned len = SCHFS_MAX_INLINE;
    int r = schfs_btree_lookup(&v->tree, &v->ctx, k, v->dirbuf, &len);
    if (r == -1)
        return 0;
    if (r != 0)
        return r;
    if (len > SCHFS_MAX_INLINE)
        return -2;
    return (int)len;
}

// Offset of `name` in the list in v->dirbuf, -1 if absent, -2 if malformed.
static int
list_find(struct schfs_vol *v, unsigned len, const char *name, unsigned namelen)
{
    unsigned off = 0;
    while (off < len) {
        if (!rec_ok(v->dirbuf, off, len))
            return -2;
        const struct schfs_attr_rec *a =
            (const struct schfs_attr_rec *)(v->dirbuf + off);
        if (a->namelen == namelen &&
            memcmp((const char *)a + sizeof(*a), name, namelen) == 0)
            return (int)off;
        off += SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a));
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Reading                                                             */
/* ------------------------------------------------------------------ */

// Where one attribute lives: its inline bytes are copied to `inl` (which must
// hold SCHFS_ATTR_INLINE_MAX), or its value object's id is returned in *obj.
// Returns 1 if present, 0 if absent, -2 on corruption.
static int
attr_find(struct schfs_vol *v, uint64_t ino, const char *name, unsigned namelen,
          void *inl, unsigned *valuelen, uint16_t *type, uint64_t *obj)
{
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX)
        return 0;
    struct schfs_key k;
    int len = list_load(v, ino, name, namelen, &k);
    if (len <= 0)
        return len;
    int at = list_find(v, (unsigned)len, name, namelen);
    if (at == -2)
        return -2;
    if (at < 0)
        return 0;
    const struct schfs_attr_rec *a = (const struct schfs_attr_rec *)(v->dirbuf + at);
    if (valuelen) *valuelen = a->valuelen;
    if (type)     *type     = a->type;
    *obj = 0;
    if (a->flags & SCHFS_ATTR_F_OBJECT)
        *obj = rec_object(a);
    else if (inl)
        memmove(inl, (const char *)a + sizeof(*a) + a->namelen, a->valuelen);
    return 1;
}

// Read `n` bytes of a value from `off`. Returns the count, or negative.
int
schfs_attr_read(struct schfs_vol *v, uint64_t ino, const char *name,
                unsigned namelen, unsigned off, void *out, unsigned n)
{
    unsigned vl = 0;
    uint64_t obj = 0;
    char *inl = v->dirbuf + SCHFS_MAX_INLINE - SCHFS_ATTR_INLINE_MAX;
    // `inl` is the tail of dirbuf, where the list itself sits. attr_find
    // copies the value there with memmove once it is done with the list, so
    // an overlap between the record and its destination is harmless.
    int r = attr_find(v, ino, name, namelen, 0, &vl, 0, &obj);
    if (r != 1)
        return r == 0 ? -1 : r;
    if (off >= vl)
        return 0;
    if (n > vl - off)
        n = vl - off;
    if (obj) {
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        long got = schfs_file_read(v, &c, obj, off, out, n, v->ctx.b);
        return got < 0 ? (int)got : (int)got;
    }
    r = attr_find(v, ino, name, namelen, inl, &vl, 0, &obj);
    if (r != 1)
        return -2;
    memmove(out, inl + off, n);
    return (int)n;
}

// Find one attribute. Returns 1 and fills the caller's buffers if present, 0
// if absent, -3 if `out` is too small (the length is still reported), -2 on
// corruption. `*valuelen` is set to the value's true length even when the
// buffer is too small, so a caller can size a second call -- which is what
// getxattr(2) promises.
int
schfs_attr_get(struct schfs_vol *v, uint64_t ino, const char *name,
               unsigned namelen, void *out, unsigned cap, unsigned *valuelen,
               uint16_t *type)
{
    unsigned vl = 0;
    uint64_t obj = 0;
    int r = attr_find(v, ino, name, namelen, 0, &vl, type, &obj);
    if (r != 1)
        return r;
    if (valuelen)
        *valuelen = vl;
    if (!out)
        return 1;
    if (cap < vl)
        return -3;
    int got = schfs_attr_read(v, ino, name, namelen, 0, out, vl);
    if (got < 0)
        return got;
    return (unsigned)got == vl ? 1 : -2;
}

// Hand every attribute on an object to a callback, in the order they are
// stored. Used by listxattr and by schfs_attr_drop_all.
int
schfs_attr_iterate(struct schfs_vol *v, struct schfs_cursor *c, uint64_t ino,
                   int (*fn)(const char *name, unsigned namelen,
                             const void *val, unsigned vallen,
                             uint16_t type, void *arg),
                   void *arg)
{
    struct schfs_key start;
    schfs_mkkey(&start, ino, SCHFS_KEY_ATTR, 0);

    // Re-point at the volume's current tree. The root moves on every commit
    // under copy-on-write, so a cursor is bound per operation rather than once.
    schfs_cursor_init(c, &v->tree, c->blk);
    if (schfs_cursor_seek(c, &start) != 0)
        return 0;

    for (;;) {
        const struct schfs_key *k = schfs_cursor_key(c);
        if (!k || k->objectid != ino || k->type != SCHFS_KEY_ATTR)
            return 0;

        unsigned len;
        const char *val = (const char *)schfs_cursor_val(c, &len);
        if (!val || len > SCHFS_MAX_INLINE)
            return -2;

        // Copied out before the callback runs: the callback may look something
        // up, and that reuses the very buffer this points into. The same trap
        // that once reparented directories under their own children.
        memmove(v->dirbuf, val, len);

        unsigned off = 0;
        while (off < len) {
            if (!rec_ok(v->dirbuf, off, len))
                return -2;
            const struct schfs_attr_rec *a =
                (const struct schfs_attr_rec *)(v->dirbuf + off);
            const char *nm = (const char *)a + sizeof(*a);
            const void *vp = (a->flags & SCHFS_ATTR_F_OBJECT) ? 0 : nm + a->namelen;
            int stop = fn(nm, a->namelen, vp, a->valuelen, a->type, arg);
            if (stop)
                return 0;
            off += SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a));
        }

        if (schfs_cursor_next(c) != 0)
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* The index                                                           */
/*                                                                     */
/* Which attributes are indexed is one record, and it is consulted on   */
/* every attribute write -- so it is read into the volume rather than   */
/* fetched each time. See schfs_index_reload.                          */
/* ------------------------------------------------------------------ */

// Is `name` an indexed attribute?
//
// Answered from the cached list rather than the tree. setxattr asks this every
// time, and the answer is almost always no; a tree descent to say so would make
// every attribute write pay for a feature it is not using.
static int
index_wanted(struct schfs_vol *v, const char *name, unsigned namelen)
{
    unsigned off = 0;
    while (off + 1 <= v->idxnames_len) {
        unsigned l = (unsigned char)v->idxnames[off];
        if (l == 0 || off + 1 + l > v->idxnames_len)
            return 0;
        if (l == namelen && memcmp(v->idxnames + off + 1, name, namelen) == 0)
            return 1;
        off += 1 + l;
    }
    return 0;
}

// Read the indexed-attribute list off the disk into the volume.
//
// Called at mount and after any change to the list. A volume with no indexes --
// which is every volume until somebody asks for one -- ends up with an empty
// list and index_wanted answers no without touching anything.
int
schfs_index_reload(struct schfs_vol *v)
{
    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_INDEX_OBJECTID, SCHFS_KEY_INDEX, SCHFS_INDEX_LIST_OFF);

    unsigned len = sizeof(v->idxnames);
    int r = schfs_btree_lookup(&v->tree, &v->ctx, &k, v->idxnames, &len);
    if (r == -1) {
        v->idxnames_len = 0;
        return 0;
    }
    if (r != 0)
        return r;
    v->idxnames_len = len;
    return 0;
}

// Add one object to the index for (attribute name, value).
static int
index_add(struct schfs_vol *v, const char *name, unsigned namelen,
          const void *val, unsigned vallen, uint64_t ino)
{
    struct schfs_key k;
    schfs_mkkey(&k, schfs_namehash(v, name, namelen), SCHFS_KEY_INDEX,
                schfs_namehash(v, (const char *)val, vallen));

    unsigned len = SCHFS_MAX_INLINE;
    int r = schfs_btree_lookup(&v->tree, &v->ctx, &k, v->dirbuf, &len);
    if (r == -1)
        len = 0;
    else if (r != 0)
        return r;

    // Already listed? An object that sets the same value twice must not appear
    // twice, or a query would return it twice.
    unsigned off = 0;
    while (off + sizeof(struct schfs_index_rec) <= len) {
        const struct schfs_index_rec *ir =
            (const struct schfs_index_rec *)(v->dirbuf + off);
        unsigned step = SCHFS_INDEX_LEN(ir->valuelen);
        if (off + step > len)
            return -2;
        if (ir->objectid == ino)
            return 0;
        off += step;
    }

    unsigned add = SCHFS_INDEX_LEN(vallen);
    if (len + add > SCHFS_MAX_INLINE)
        return -3;                   /* too many objects share this value */

    struct schfs_index_rec ir;
    memset(&ir, 0, sizeof(ir));
    ir.objectid = ino;
    ir.valuelen = vallen;
    memmove(v->dirbuf + len, &ir, sizeof(ir));
    memmove(v->dirbuf + len + sizeof(ir), val, vallen);
    // The padding is zeroed rather than left as whatever was in the buffer, so
    // two identical filesystems produce byte-identical images.
    memset(v->dirbuf + len + sizeof(ir) + vallen, 0,
           add - sizeof(ir) - vallen);

    return schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len + add);
}

// Remove one object from the index for (attribute name, value).
static int
index_del(struct schfs_vol *v, const char *name, unsigned namelen,
          const void *val, unsigned vallen, uint64_t ino)
{
    struct schfs_key k;
    schfs_mkkey(&k, schfs_namehash(v, name, namelen), SCHFS_KEY_INDEX,
                schfs_namehash(v, (const char *)val, vallen));

    unsigned len = SCHFS_MAX_INLINE;
    int r = schfs_btree_lookup(&v->tree, &v->ctx, &k, v->dirbuf, &len);
    if (r == -1)
        return 0;
    if (r != 0)
        return r;

    unsigned off = 0;
    while (off + sizeof(struct schfs_index_rec) <= len) {
        struct schfs_index_rec *ir = (struct schfs_index_rec *)(v->dirbuf + off);
        unsigned step = SCHFS_INDEX_LEN(ir->valuelen);
        if (off + step > len)
            return -2;
        if (ir->objectid == ino) {
            memmove(v->dirbuf + off, v->dirbuf + off + step, len - off - step);
            len -= step;
            if (len == 0)
                return schfs_btree_delete(&v->tree, &v->ctx, &k);
            return schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len);
        }
        off += step;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Writing                                                             */
/* ------------------------------------------------------------------ */

// A fresh value object for a large value of `owner`'s: a file with no name,
// marked so that nothing mistakes it for one. Its parent field names the
// owner, which is what lets fsck tell a value object from a lost file.
int
schfs_xvalue_new(struct schfs_vol *v, uint64_t owner, uint64_t *out)
{
    schfs_cache_invalidate();
    struct schfs_inode in;
    memset(&in, 0, sizeof(in));
    in.mode   = SCHFS_MODE(SCHFS_T_FILE, 0);
    in.nlink  = 1;
    in.flags  = SCHFS_I_XVALUE;
    in.parent = owner;
    in.gen    = v->tree.generation;
    uint64_t id = schfs_alloc_objectid(v);
    int r = schfs_inode_put(v, id, &in);
    if (r == 0)
        *out = id;
    return r;
}

// Replace the record for `name` with `rec` (the header) followed by the
// payload. The old record's value object, if it had one, is returned in
// *oldobj for the caller to free once the new record is in.
static int
attr_store(struct schfs_vol *v, uint64_t ino, const char *name, unsigned namelen,
           const struct schfs_attr_rec *rec, const void *payload, unsigned plen,
           uint64_t *oldobj)
{
    struct schfs_key k;
    int got = list_load(v, ino, name, namelen, &k);
    if (got < 0)
        return got;
    unsigned len = (unsigned)got;
    *oldobj = 0;

    // Drop any record with this name; what remains is everything that merely
    // hashed the same.
    int at = list_find(v, len, name, namelen);
    if (at == -2)
        return -2;
    if (at >= 0) {
        struct schfs_attr_rec *a = (struct schfs_attr_rec *)(v->dirbuf + at);
        unsigned step = SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a));
        if (a->flags & SCHFS_ATTR_F_OBJECT)
            *oldobj = rec_object(a);
        memmove(v->dirbuf + at, v->dirbuf + at + step, len - (unsigned)at - step);
        len -= step;
    }

    unsigned add = SCHFS_ATTR_LEN(namelen, plen);
    if (len + add > SCHFS_MAX_INLINE)
        return -3;

    memmove(v->dirbuf + len, rec, sizeof(*rec));
    memmove(v->dirbuf + len + sizeof(*rec), name, namelen);
    memmove(v->dirbuf + len + sizeof(*rec) + namelen, payload, plen);
    // Zeroed padding, so two identical filesystems are identical images.
    memset(v->dirbuf + len + sizeof(*rec) + namelen + plen, 0,
           add - sizeof(*rec) - namelen - plen);

    return schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len + add);
}

// The indexed value an object carries now, if any, so it can leave the index.
static int
old_indexed(struct schfs_vol *v, uint64_t ino, const char *name,
            unsigned namelen, char *oldval, unsigned *oldlen)
{
    unsigned vl = 0;
    uint64_t obj = 0;
    int g = attr_find(v, ino, name, namelen, oldval, &vl, 0, &obj);
    if (g != 1 || obj || vl > SCHFS_INDEX_VALUE_MAX)
        return 0;
    *oldlen = vl;
    return 1;
}

// Point `name` at an already-written value object. The large-value half of
// schfs_attr_set, and what the kernel uses directly: it fills the object a
// page at a time from user memory, having no 64 KiB buffer to hold a value in.
int
schfs_attr_set_object(struct schfs_vol *v, uint64_t ino, const char *name,
                      unsigned namelen, uint64_t obj, unsigned vallen,
                      uint16_t type)
{
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX)
        return -1;
    if (vallen > SCHFS_ATTR_VALUE_MAX)
        return -1;
    // An indexed value has to be short enough to live in the index too.
    if (index_wanted(v, name, namelen))
        return -1;

    schfs_cache_invalidate();

    struct schfs_attr_rec a;
    memset(&a, 0, sizeof(a));
    a.namelen  = (uint16_t)namelen;
    a.valuelen = vallen;
    a.type     = type;
    a.flags    = SCHFS_ATTR_F_OBJECT;
    uint64_t oldobj;
    int r = attr_store(v, ino, name, namelen, &a, &obj, sizeof(obj), &oldobj);
    if (r != 0)
        return r;
    return oldobj ? schfs_object_free(v, oldobj) : 0;
}

// Set an attribute, replacing any previous value of the same name.
//
// The index is kept in step here rather than by a separate pass, because an
// index that can be out of date is worse than none: a query would answer
// confidently and wrongly. `dblk` is a SCHFS_BLKSIZE scratch block, needed only
// for a value too large to sit in the record.
int
schfs_attr_set(struct schfs_vol *v, uint64_t ino, const char *name,
               unsigned namelen, const void *val, unsigned vallen,
               uint16_t type, void *dblk)
{
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX)
        return -1;
    if (vallen > SCHFS_ATTR_VALUE_MAX)
        return -1;

    schfs_cache_invalidate();

    if (vallen > SCHFS_ATTR_INLINE_MAX) {
        if (!dblk)
            return -1;
        uint64_t obj;
        int r = schfs_xvalue_new(v, ino, &obj);
        if (r != 0)
            return r;
        long w = schfs_file_write(v, obj, 0, val, vallen, dblk);
        if (w != (long)vallen) {
            schfs_object_free(v, obj);
            return w < 0 ? (int)w : -3;
        }
        r = schfs_attr_set_object(v, ino, name, namelen, obj, vallen, type);
        if (r != 0)
            schfs_object_free(v, obj);
        return r;
    }

    // The old value has to come out of the index before the new one goes in,
    // and it has to be read before the record is overwritten.
    int indexed = index_wanted(v, name, namelen);
    if (indexed && vallen > SCHFS_INDEX_VALUE_MAX)
        return -1;
    char oldval[SCHFS_INDEX_VALUE_MAX];
    unsigned oldlen = 0;
    int had_old = indexed && old_indexed(v, ino, name, namelen, oldval, &oldlen);

    struct schfs_attr_rec a;
    memset(&a, 0, sizeof(a));
    a.namelen  = (uint16_t)namelen;
    a.valuelen = vallen;
    a.type     = type;
    uint64_t oldobj;
    int r = attr_store(v, ino, name, namelen, &a, val, vallen, &oldobj);
    if (r != 0)
        return r;
    if (oldobj) {
        r = schfs_object_free(v, oldobj);
        if (r != 0)
            return r;
    }

    if (indexed) {
        if (had_old) {
            r = index_del(v, name, namelen, oldval, oldlen, ino);
            if (r != 0)
                return r;
        }
        r = index_add(v, name, namelen, val, vallen, ino);
        if (r != 0)
            return r;
    }
    return 0;
}

// Remove an attribute. Absent is not a failure.
int
schfs_attr_del(struct schfs_vol *v, uint64_t ino, const char *name,
               unsigned namelen)
{
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX)
        return -1;

    schfs_cache_invalidate();

    int indexed = index_wanted(v, name, namelen);
    char oldval[SCHFS_INDEX_VALUE_MAX];
    unsigned oldlen = 0;
    int had_old = indexed && old_indexed(v, ino, name, namelen, oldval, &oldlen);

    struct schfs_key k;
    int got = list_load(v, ino, name, namelen, &k);
    if (got <= 0)
        return got;
    unsigned len = (unsigned)got;
    int at = list_find(v, len, name, namelen);
    if (at == -2)
        return -2;
    if (at < 0)
        return 0;

    struct schfs_attr_rec *a = (struct schfs_attr_rec *)(v->dirbuf + at);
    unsigned step = SCHFS_ATTR_LEN(a->namelen, schfs_attr_payload(a));
    uint64_t obj = (a->flags & SCHFS_ATTR_F_OBJECT) ? rec_object(a) : 0;
    memmove(v->dirbuf + at, v->dirbuf + at + step, len - (unsigned)at - step);
    len -= step;

    int r = (len == 0) ? schfs_btree_delete(&v->tree, &v->ctx, &k)
                       : schfs_btree_insert(&v->tree, &v->ctx, &k, v->dirbuf, len);
    if (r != 0)
        return r;
    if (obj) {
        r = schfs_object_free(v, obj);
        if (r != 0)
            return r;
    }

    if (had_old)
        return index_del(v, name, namelen, oldval, oldlen, ino);
    return 0;
}

// Remove every attribute of an object, one at a time through schfs_attr_del
// so that value objects and index entries go the same way they always do.
// Each round copies the first name aside before deleting it, because the
// delete reuses the buffer the name was found in.
int
schfs_attr_drop_all(struct schfs_vol *v, uint64_t ino)
{
    char name[SCHFS_ATTR_NAME_MAX];

    for (;;) {
        struct schfs_key start;
        schfs_mkkey(&start, ino, SCHFS_KEY_ATTR, 0);
        struct schfs_cursor c;
        schfs_cursor_init(&c, &v->tree, v->ctx.a);
        int r = schfs_cursor_seek(&c, &start);
        if (r == -2)
            return -2;
        if (r != 0)
            return 0;
        const struct schfs_key *k = schfs_cursor_key(&c);
        if (!k || k->objectid != ino || k->type != SCHFS_KEY_ATTR)
            return 0;
        unsigned len;
        const char *val = (const char *)schfs_cursor_val(&c, &len);
        if (!val || len > SCHFS_MAX_INLINE || !rec_ok(val, 0, len))
            return -2;
        const struct schfs_attr_rec *a = (const struct schfs_attr_rec *)val;
        unsigned namelen = a->namelen;
        memmove(name, val + sizeof(*a), namelen);

        r = schfs_attr_del(v, ino, name, namelen);
        if (r != 0)
            return r;
    }
}

/* ------------------------------------------------------------------ */
/* Declaring an index, and querying it                                 */
/* ------------------------------------------------------------------ */

// Start indexing an attribute.
//
// Only affects values written *after* this: there is no reindexing pass, and
// pretending otherwise would be the kind of half-truth that makes a query
// answer confidently and wrongly. A caller that wants existing objects in the
// index rewrites their attributes.
int
schfs_index_create(struct schfs_vol *v, const char *name, unsigned namelen)
{
    // The list stores each name's length in one byte.
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX || namelen > 255)
        return -1;

    schfs_cache_invalidate();

    if (index_wanted(v, name, namelen))
        return 0;                    /* already indexed */

    if (v->idxnames_len + 1 + namelen > sizeof(v->idxnames))
        return -3;

    v->idxnames[v->idxnames_len] = (char)namelen;
    memmove(v->idxnames + v->idxnames_len + 1, name, namelen);
    v->idxnames_len += 1 + namelen;

    struct schfs_key k;
    schfs_mkkey(&k, SCHFS_INDEX_OBJECTID, SCHFS_KEY_INDEX, SCHFS_INDEX_LIST_OFF);
    return schfs_btree_insert(&v->tree, &v->ctx, &k, v->idxnames,
                              v->idxnames_len);
}

// Every object whose `name` attribute equals `val`.
//
// One tree descent, whatever the size of the filesystem -- which is the entire
// point. Returns how many object ids were written to `out`, or negative on
// error. A caller with a full buffer gets `cap` and no way to ask for more,
// which is a limit worth having rather than an unbounded kernel allocation.
int
schfs_query_equal(struct schfs_vol *v, const char *name, unsigned namelen,
                  const void *val, unsigned vallen, uint64_t *out, int cap)
{
    if (namelen == 0 || namelen > SCHFS_ATTR_NAME_MAX)
        return -1;
    if (!index_wanted(v, name, namelen))
        return -1;                   /* not indexed: there is nothing to scan */

    struct schfs_key k;
    schfs_mkkey(&k, schfs_namehash(v, name, namelen), SCHFS_KEY_INDEX,
                schfs_namehash(v, (const char *)val, vallen));

    unsigned len = SCHFS_MAX_INLINE;
    int r = schfs_btree_lookup(&v->tree, &v->ctx, &k, v->dirbuf, &len);
    if (r == -1)
        return 0;                    /* no object carries that value */
    if (r != 0)
        return r;

    int n = 0;
    unsigned off = 0;
    while (off + sizeof(struct schfs_index_rec) <= len && n < cap) {
        const struct schfs_index_rec *ir =
            (const struct schfs_index_rec *)(v->dirbuf + off);
        unsigned step = SCHFS_INDEX_LEN(ir->valuelen);
        if (off + step > len)
            return -2;

        // The value is stored, not just its hash, and this is why: two values
        // can hash alike, and a query that returned the wrong file would be a
        // far worse failure than a slow one.
        if (ir->valuelen == vallen &&
            memcmp((const char *)ir + sizeof(*ir), val, vallen) == 0)
            out[n++] = ir->objectid;

        off += step;
    }
    return n;
}
