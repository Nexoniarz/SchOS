// SPDX-License-Identifier: GPL-2.0-or-later
//
// schfs_damage -- break a SchFS image in one precise way, for the repair test.
//
//   schfs_damage IMG nlink PATH N        wrong link count
//   schfs_damage IMG drop-inode PATH     a name whose object is gone
//   schfs_damage IMG drop-index PATH     the readdir half of an entry gone
//   schfs_damage IMG unname PATH         an object nothing names, links intact
//   schfs_damage IMG drop-csum PATH      a data block with no checksum record
//   schfs_damage IMG crosslink SRC DST   DST's first run is SRC's, uncounted
//   schfs_damage IMG loop DIR SUB        SUB (under DIR) gets an entry naming DIR
//   schfs_damage IMG next-oid            the next object id points back at the root
//   schfs_damage IMG leaf PATH           print the block of the leaf holding PATH's inode
//   schfs_damage IMG flip BLOCK          garble a block on the disk, checksums untouched
//
// Everything but flip goes through the library and commits, so each image is
// a sound copy-on-write tree that merely says something untrue -- the damage
// a bug leaves, rather than the damage a disk does, which flip is for.

#define _FILE_OFFSET_BITS 64
#define SCHFS_HOSTED 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "../lib/schfs/btree.c"
#include "../lib/schfs/space.c"
#include "../lib/schfs/vol.c"
#include "../lib/schfs/obj.c"
#include "../lib/schfs/objw.c"
#include "../lib/schfs/attr.c"
#include "../lib/schfs/maint.c"

static FILE *IMGF;
static uint64_t NBLK;
static struct schfs_vol VOL;
static char A[SCHFS_BLKSIZE], B[SCHFS_BLKSIZE], C[SCHFS_BLKSIZE], CUR[SCHFS_BLKSIZE], DAT[SCHFS_BLKSIZE];
static struct schfs_ctx CTX = { A, B, C };

static int
rd(void *x, uint64_t b, void *buf)
{
    (void)x;
    if (b >= NBLK || fseeko(IMGF, (off_t)b * SCHFS_BLKSIZE, SEEK_SET)) return -1;
    return fread(buf, 1, SCHFS_BLKSIZE, IMGF) == SCHFS_BLKSIZE ? 0 : -1;
}
static int
wr(void *x, uint64_t b, const void *buf)
{
    (void)x;
    if (b >= NBLK || fseeko(IMGF, (off_t)b * SCHFS_BLKSIZE, SEEK_SET)) return -1;
    return fwrite(buf, 1, SCHFS_BLKSIZE, IMGF) == SCHFS_BLKSIZE ? 0 : -1;
}
static uint64_t al(void *x) { (void)x; return schfs_vol_alloc(&VOL); }
static uint64_t alr(void *x, uint64_t n) { (void)x; return schfs_vol_alloc_run(&VOL, n); }
static void fr(void *x, uint64_t b, uint64_t g) { (void)x; schfs_vol_free(&VOL, b, g); }
static void *pa(void) { return calloc(1, SCHFS_BLKSIZE); }

static void
die(const char *m) { fprintf(stderr, "schfs_damage: %s\n", m); exit(1); }

static uint64_t
look(const char *path)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    uint64_t ino = schfs_path_lookup(&VOL, &c, path);
    if (!ino) die("no such path");
    return ino;
}

// The directory and last component of a path.
static uint64_t
parent_of(const char *path, const char **name)
{
    static char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    char *s = strrchr(buf, '/');
    if (!s) die("path must be absolute");
    *name = path + (s - buf) + 1;
    if (s == buf) return VOL.root_objectid;
    *s = 0;
    return look(buf);
}

static void
ino_rw(uint64_t ino, struct schfs_inode *in, int put)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    if (put) { if (schfs_inode_put(&VOL, ino, in)) die("inode put"); }
    else if (schfs_inode_get(&VOL, &c, ino, in)) die("inode get");
}

static int
first_extent(uint64_t ino, struct schfs_extent *e)
{
    struct schfs_key k;
    unsigned len = sizeof *e;
    schfs_mkkey(&k, ino, SCHFS_KEY_EXTENT, 0);
    return schfs_btree_lookup(&VOL.tree, &VOL.ctx, &k, e, &len) == 0 && len == sizeof *e;
}

static uint64_t leaf_found;

int
main(int argc, char **argv)
{
    if (argc < 3) die("usage: schfs_damage IMG WHAT [ARGS]");
    const char *what = argv[2];
    IMGF = fopen(argv[1], "r+b");
    if (!IMGF) die("cannot open image");
    fseeko(IMGF, 0, SEEK_END);
    NBLK = (uint64_t)ftello(IMGF) / SCHFS_BLKSIZE;

    if (!strcmp(what, "flip")) {
        if (argc < 4) die("flip BLOCK");
        uint64_t b = strtoull(argv[3], 0, 0);
        if (rd(0, b, DAT)) die("read");
        for (int i = 64; i < 96; i++) DAT[i] ^= 0x5a;
        if (wr(0, b, DAT)) die("write");
        fclose(IMGF);
        return 0;
    }

    struct schfs_bdev bd;
    memset(&bd, 0, sizeof bd);
    bd.bread = rd; bd.bwrite = wr; bd.balloc = al; bd.balloc_run = alr; bd.bfree = fr;
    if (schfs_vol_open(&VOL, &bd, &CTX, pa, free) != 0) die("cannot open volume");

    if (!strcmp(what, "leaf") && argc >= 4) {
        uint64_t ino = look(argv[3]);
        struct schfs_key k;
        struct schfs_cursor c;
        schfs_mkkey(&k, ino, SCHFS_KEY_INODE, 0);
        schfs_cursor_init(&c, &VOL.tree, CUR);
        if (schfs_cursor_seek(&c, &k) != 0) die("seek");
        leaf_found = c.path[c.depth].blocknr;
        printf("%llu\n", (unsigned long long)leaf_found);
        return 0;
    }
    if (!strcmp(what, "nlink") && argc >= 5) {
        struct schfs_inode in;
        uint64_t ino = look(argv[3]);
        ino_rw(ino, &in, 0);
        in.nlink = (uint32_t)atoi(argv[4]);
        ino_rw(ino, &in, 1);
    } else if (!strcmp(what, "drop-inode") && argc >= 4) {
        struct schfs_key k;
        schfs_mkkey(&k, look(argv[3]), SCHFS_KEY_INODE, 0);
        if (schfs_btree_delete(&VOL.tree, &VOL.ctx, &k)) die("delete");
    } else if (!strcmp(what, "drop-index") && argc >= 4) {
        const char *name;
        uint64_t dir = parent_of(argv[3], &name), ino = look(argv[3]);
        struct schfs_key k;
        struct schfs_cursor c;
        schfs_mkkey(&k, dir, SCHFS_KEY_DIRINDEX, 0);
        schfs_cursor_init(&c, &VOL.tree, CUR);
        int r = schfs_cursor_seek(&c, &k), done = 0;
        while (r == 0) {
            const struct schfs_key *got = schfs_cursor_key(&c);
            unsigned len;
            const struct schfs_dirent_rec *d = schfs_cursor_val(&c, &len);
            if (!got || got->objectid != dir || got->type != SCHFS_KEY_DIRINDEX) break;
            if (d->objectid == ino) {
                k = *got;
                if (schfs_btree_delete(&VOL.tree, &VOL.ctx, &k)) die("delete");
                done = 1;
                break;
            }
            r = schfs_cursor_next(&c);
        }
        if (!done) die("no index entry");
    } else if (!strcmp(what, "unname") && argc >= 4) {
        const char *name;
        uint64_t dir = parent_of(argv[3], &name);
        if (schfs_dir_del(&VOL, dir, name, (unsigned)strlen(name))) die("dir_del");
    } else if (!strcmp(what, "drop-csum") && argc >= 4) {
        struct schfs_extent e;
        if (!first_extent(look(argv[3]), &e)) die("no extent");
        struct schfs_key k;
        schfs_mkkey(&k, SCHFS_CSUM_OBJECTID, SCHFS_KEY_CSUM, e.disk_block);
        if (schfs_btree_delete(&VOL.tree, &VOL.ctx, &k)) die("delete");
    } else if (!strcmp(what, "crosslink") && argc >= 5) {
        struct schfs_extent s, d;
        uint64_t dst = look(argv[4]);
        if (!first_extent(look(argv[3]), &s) || !first_extent(dst, &d)) die("no extent");
        d.disk_block = s.disk_block;
        if (d.nblocks > s.nblocks) d.nblocks = s.nblocks;
        d.refs = 1;
        struct schfs_key k;
        schfs_mkkey(&k, dst, SCHFS_KEY_EXTENT, 0);
        if (schfs_btree_insert(&VOL.tree, &VOL.ctx, &k, &d, sizeof d)) die("insert");
    } else if (!strcmp(what, "loop") && argc >= 5) {
        uint64_t top = look(argv[3]), sub = look(argv[4]);
        if (schfs_dir_add(&VOL, sub, "back", 4, top, SCHFS_T_DIR)) die("dir_add");
    } else if (!strcmp(what, "next-oid")) {
        VOL.next_objectid = VOL.root_objectid;
    } else {
        die("unknown damage");
    }
    if (schfs_vol_commit(&VOL)) die("commit");
    fclose(IMGF);
    return 0;
}
