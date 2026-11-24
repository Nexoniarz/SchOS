// SPDX-License-Identifier: GPL-2.0-or-later
//
// schfs_fuzz -- feed damaged images to the mount and everything after it.
//
//   schfs_fuzz BASE.img ITERATIONS [SEED] [--fsck PATH] [--keep DIR]
//
// Each iteration takes the base image, damages its metadata, and then mounts
// it and uses it: every directory walked, every name looked up again, files
// read, attributes listed, links read, and then written to -- files created,
// written, truncated, renamed and removed, and the result committed and
// mounted again. A damaged volume may be refused, and any call may fail; what
// must never happen is a crash, a sanitizer report or a hang. Each iteration
// runs in a child with an alarm, so all three are caught and the seed that
// produced them is printed.
//
// The damage is re-sealed: after bytes in a node are changed, every checksum
// from that node up to the uberblock is recomputed. Without that, the first
// checksum catches everything and the structural checks behind it are never
// reached -- which are what this exists to test. Unsealed damage is mixed in
// too, so the checksum path is not neglected.
//
// With --fsck, every few iterations also run schfs_fsck --check and --repair
// on the damaged image, and a repair that says it succeeded must leave an
// image that --check passes.

#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#define SCHFS_HOSTED 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>

#include "../lib/schfs/btree.c"
#include "../lib/schfs/space.c"
#include "../lib/schfs/vol.c"
#include "../lib/schfs/obj.c"
#include "../lib/schfs/objw.c"
#include "../lib/schfs/attr.c"
#include "../lib/schfs/maint.c"

static unsigned char *BASE, *DISK;
static uint64_t NBLK;
static struct schfs_vol VOL;
static char A[SCHFS_BLKSIZE], B[SCHFS_BLKSIZE], C[SCHFS_BLKSIZE];
static char CUR[SCHFS_BLKSIZE], DAT[SCHFS_BLKSIZE];
static struct schfs_ctx CTX = { A, B, C };

static uint64_t rng;
static uint64_t
rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}

static int
md_read(void *x, uint64_t b, void *buf)
{
    (void)x;
    if (b >= NBLK) return -1;
    memcpy(buf, DISK + b * SCHFS_BLKSIZE, SCHFS_BLKSIZE);
    return 0;
}
static int
md_write(void *x, uint64_t b, const void *buf)
{
    (void)x;
    if (b >= NBLK) return -1;
    memcpy(DISK + b * SCHFS_BLKSIZE, buf, SCHFS_BLKSIZE);
    return 0;
}
static uint64_t md_alloc(void *x) { (void)x; return schfs_vol_alloc(&VOL); }
static uint64_t md_run(void *x, uint64_t n) { (void)x; return schfs_vol_alloc_run(&VOL, n); }
static void md_free(void *x, uint64_t b, uint64_t g) { (void)x; schfs_vol_free(&VOL, b, g); }
static void *md_palloc(void) { return calloc(1, SCHFS_BLKSIZE); }

#define BLK(b) (DISK + (uint64_t)(b) * SCHFS_BLKSIZE)

/* ------------------------------------------------------------------ */
/* Finding nodes, damaging one, sealing the path back up               */
/* ------------------------------------------------------------------ */

static uint64_t *NODES;
static int       NNODES, CNODES;
static unsigned char *SEEN;

static void
fz_collect(uint64_t b, int depth)
{
    if (b < SCHFS_FIRST_BLOCK || b >= NBLK || depth > SCHFS_MAX_LEVEL || SEEN[b])
        return;
    struct schfs_node_hdr *h = (struct schfs_node_hdr *)BLK(b);
    if (h->magic != SCHFS_NODE_MAGIC || h->blocknr != b)
        return;
    SEEN[b] = 1;
    if (NNODES == CNODES) {
        CNODES = CNODES ? CNODES * 2 : 256;
        NODES = realloc(NODES, (size_t)CNODES * sizeof *NODES);
    }
    NODES[NNODES++] = b;
    if (h->level && h->nritems <= SCHFS_MAX_KPTR)
        for (int i = 0; i < h->nritems; i++)
            fz_collect(SCHFS_KPTRS(h)[i].blocknr, depth + 1);
}

static int
newest_slot(void)
{
    int best = -1;
    uint64_t gen = 0;
    for (int i = 0; i < SCHFS_UBER_COUNT; i++) {
        struct schfs_uberblock *u = (struct schfs_uberblock *)BLK(SCHFS_UBER_START + i);
        if (u->magic != SCHFS_MAGIC) continue;
        if (best < 0 || u->generation > gen) { best = i; gen = u->generation; }
    }
    return best;
}

// Recompute every checksum below `b`, children first, so a parent records
// what its children now hold. Bounded by depth and by a visited map, because
// a damaged pointer may well point back up the tree.
static uint32_t
fz_seal(uint64_t b, int depth)
{
    if (b < SCHFS_FIRST_BLOCK || b >= NBLK || depth > SCHFS_MAX_LEVEL + 1)
        return 0;
    struct schfs_node_hdr *h = (struct schfs_node_hdr *)BLK(b);
    if (h->magic != SCHFS_NODE_MAGIC)
        return h->crc;
    if (SEEN[b] == 2)
        return h->crc;
    SEEN[b] = 2;
    if (h->level && h->nritems <= SCHFS_MAX_KPTR)
        for (int i = 0; i < h->nritems; i++) {
            struct schfs_kptr *k = &SCHFS_KPTRS(h)[i];
            uint32_t c = fz_seal(k->blocknr, depth + 1);
            if (c) k->crc = c;
        }
    h->crc = 0;
    h->crc = schfs_crc32c(0, h, SCHFS_BLKSIZE);
    return h->crc;
}

static void
seal_all(void)
{
    int s = newest_slot();
    if (s < 0) return;
    struct schfs_uberblock *u = (struct schfs_uberblock *)BLK(SCHFS_UBER_START + s);
    memset(SEEN, 0, NBLK);
    uint32_t c = fz_seal(u->root, 0);
    if (c) u->root_crc = c;
    u->crc = 0;
    u->crc = schfs_crc32c(0, u, sizeof *u);
}

static void
fz_damage(void)
{
    int kinds = 1 + (int)(rnd() % 3);
    for (int k = 0; k < kinds; k++) {
        uint64_t b = NODES[rnd() % (uint64_t)NNODES];
        unsigned char *p = BLK(b);
        struct schfs_node_hdr *h = (struct schfs_node_hdr *)p;
        switch (rnd() % 10) {
        case 0:                                    /* a few random bytes anywhere */
            for (int i = 0, n = 1 + (int)(rnd() % 8); i < n; i++)
                p[rnd() % SCHFS_BLKSIZE] ^= (unsigned char)(1u << (rnd() % 8));
            break;
        case 1:                                    /* the item count */
            h->nritems = (uint16_t)(rnd() % 4 == 0 ? rnd() : h->nritems + (rnd() % 5) - 2);
            break;
        case 2:                                    /* the level */
            h->level = (uint16_t)(rnd() % (SCHFS_MAX_LEVEL + 3));
            break;
        case 3:                                    /* one item's place or size */
            if (!h->level && h->nritems && h->nritems <= SCHFS_MAX_ITEMS) {
                struct schfs_item *it = &SCHFS_ITEMS(p)[rnd() % h->nritems];
                if (rnd() & 1) it->offset = (uint32_t)(rnd() % (SCHFS_BLKSIZE + 64));
                else it->size = (uint32_t)(rnd() % 2 ? rnd() % 64 : rnd() % 5000);
            }
            break;
        case 4:                                    /* one key */
            if (h->nritems && h->nritems <= SCHFS_MAX_ITEMS) {
                struct schfs_key *key = h->level
                    ? &SCHFS_KPTRS(p)[rnd() % h->nritems].key
                    : &SCHFS_ITEMS(p)[rnd() % h->nritems].key;
                switch (rnd() % 3) {
                case 0: key->type = (uint8_t)(rnd() % 12); break;
                case 1: key->objectid = rnd() % 64; break;
                default: key->offset = rnd() % 2 ? rnd() : rnd() % 64; break;
                }
            }
            break;
        case 5:                                    /* a child pointer */
            if (h->level && h->nritems && h->nritems <= SCHFS_MAX_KPTR) {
                struct schfs_kptr *kp = &SCHFS_KPTRS(p)[rnd() % h->nritems];
                kp->blocknr = rnd() % 3 ? NODES[rnd() % (uint64_t)NNODES] : rnd() % (NBLK + 8);
            }
            break;
        case 6:                                    /* inside one value */
        case 7:
        case 8:
            if (!h->level && h->nritems && h->nritems <= SCHFS_MAX_ITEMS) {
                struct schfs_item *it = &SCHFS_ITEMS(p)[rnd() % h->nritems];
                if (it->size && it->offset < SCHFS_BLKSIZE) {
                    unsigned span = it->size;
                    if (it->offset + span > SCHFS_BLKSIZE) span = SCHFS_BLKSIZE - it->offset;
                    for (int i = 0, n = 1 + (int)(rnd() % 4); i < n && span; i++) {
                        unsigned at = it->offset + (unsigned)(rnd() % span);
                        switch (rnd() % 3) {
                        case 0: p[at] ^= (unsigned char)(1u << (rnd() % 8)); break;
                        case 1: p[at] = 0xff; break;
                        default: p[at] = 0; break;
                        }
                    }
                }
            }
            break;
        default: {                                 /* the uberblock */
            int s = newest_slot();
            if (s < 0) break;
            struct schfs_uberblock *u = (struct schfs_uberblock *)BLK(SCHFS_UBER_START + s);
            switch (rnd() % 4) {
            case 0: u->root = NODES[rnd() % (uint64_t)NNODES]; break;
            case 1: u->total_blocks = rnd() % 2 ? u->total_blocks + rnd() % 1000 : rnd() % (NBLK + 1); break;
            case 2: u->next_objectid = rnd() % 32; break;
            default: u->root_objectid = rnd() % 64; break;
            }
            break;
        }
        }
    }
    // Usually sealed, so the structure checks are what meets the damage.
    if (rnd() % 8)
        seal_all();
}

/* ------------------------------------------------------------------ */
/* Using a volume                                                      */
/* ------------------------------------------------------------------ */

static long ops;

static int fz_walk(uint64_t dir, int depth);

struct fz_wctx { uint64_t dir; int depth; uint64_t kids[64]; uint16_t kt[64]; int n; };

static int
fz_walk_one(uint64_t ino, uint16_t type, const char *name, unsigned namelen,
         uint64_t index, void *arg)
{
    (void)index;
    struct fz_wctx *w = arg;
    if (++ops > 20000) return 1;
    struct schfs_cursor c;
    uint64_t again;
    uint16_t t;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    schfs_dir_lookup(&VOL, &c, w->dir, name, namelen, &again, &t);
    if (w->n < 64) { w->kids[w->n] = ino; w->kt[w->n] = type; w->n++; }
    return 0;
}

static void
use_object(uint64_t ino)
{
    struct schfs_cursor c;
    struct schfs_inode in;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    if (schfs_inode_get(&VOL, &c, ino, &in) != 0)
        return;
    static char buf[65536];
    schfs_cursor_init(&c, &VOL.tree, CUR);
    schfs_file_read(&VOL, &c, ino, 0, buf, sizeof buf, DAT);
    if (in.size > SCHFS_BLKSIZE) {
        schfs_cursor_init(&c, &VOL.tree, CUR);
        schfs_file_read(&VOL, &c, ino, in.size - 100, buf, 4096, DAT);
    }
    schfs_cursor_init(&c, &VOL.tree, CUR);
    schfs_file_read(&VOL, &c, ino, rnd() % (in.size + 1), buf, 8192, DAT);
    unsigned vl;
    schfs_attr_get(&VOL, ino, "user.k", 6, buf, sizeof buf, &vl, NULL);
    schfs_attr_get(&VOL, ino, "system.posix_acl_access", 23, buf, sizeof buf, &vl, NULL);
}

static int
attr_cb(const char *name, unsigned namelen, const void *val, unsigned vallen,
        uint16_t type, void *arg)
{
    (void)val; (void)vallen; (void)type;
    uint64_t ino = *(uint64_t *)arg;
    static char buf[65536];
    unsigned vl;
    char nm[256];
    if (namelen > 255) return 1;
    memcpy(nm, name, namelen);
    schfs_attr_get(&VOL, ino, nm, namelen, buf, sizeof buf, &vl, NULL);
    return ++ops > 20000;
}

static int
fz_walk(uint64_t dir, int depth)
{
    if (depth > 24 || ops > 20000) return 0;
    struct fz_wctx *w = calloc(1, sizeof *w);
    w->dir = dir;
    w->depth = depth;
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    schfs_dir_iterate_from(&VOL, &c, dir, 0, fz_walk_one, w);
    for (int i = 0; i < w->n; i++) {
        uint64_t ino = w->kids[i];
        use_object(ino);
        schfs_cursor_init(&c, &VOL.tree, CUR);
        schfs_attr_iterate(&VOL, &c, ino, attr_cb, &ino);
        if (w->kt[i] == SCHFS_T_DIR && ino != dir)
            fz_walk(ino, depth + 1);
    }
    free(w);
    return 0;
}

static void
write_some(void)
{
    struct schfs_timespec t = { 1, 0, 0 };
    uint64_t root = VOL.root_objectid, ino = 0;
    static char buf[20000];
    memset(buf, 'w', sizeof buf);
    if (schfs_create(&VOL, root, "fuzz-new", 8, SCHFS_MODE(SCHFS_T_FILE, 0644), 0, 0, &t, &ino) == 0) {
        schfs_file_write(&VOL, ino, 0, buf, sizeof buf, DAT);
        schfs_file_write(&VOL, ino, 70000, buf, 300, DAT);
        schfs_file_truncate(&VOL, ino, 5000, DAT);
        schfs_attr_set(&VOL, ino, "user.k", 6, "v", 1, SCHFS_ATTR_RAW, DAT);
        schfs_rename(&VOL, root, "fuzz-new", 8, root, "fuzz-moved", 10);
    }
    // And on whatever is already there: the first few names in the root.
    struct fz_wctx *w = calloc(1, sizeof *w);
    w->dir = root;
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CUR);
    schfs_dir_iterate_from(&VOL, &c, root, 0, fz_walk_one, w);
    for (int i = 0; i < w->n && i < 6; i++) {
        uint64_t x = w->kids[i];
        if (w->kt[i] == SCHFS_T_FILE) {
            schfs_file_write(&VOL, x, rnd() % 100000, buf, 1 + (unsigned)(rnd() % sizeof buf), DAT);
            schfs_file_truncate(&VOL, x, rnd() % 50000, DAT);
            schfs_attr_set(&VOL, x, "user.z", 6, buf, (unsigned)(rnd() % 2000), SCHFS_ATTR_RAW, DAT);
        }
        uint64_t y = 0;
        if (schfs_create(&VOL, x, "sub", 3, SCHFS_MODE(SCHFS_T_FILE, 0600), 0, 0, &t, &y) == 0)
            schfs_unlink(&VOL, x, "sub", 3);
    }
    free(w);
    schfs_file_reflink(&VOL, ino, ino + 1);
    schfs_unlink(&VOL, root, "fuzz-moved", 10);
    schfs_snap_take(&VOL, "fz", 2, NULL);
    struct schfs_ioc_scrub s;
    memset(&s, 0, sizeof s);
    for (int i = 0; i < 200 && schfs_scrub_step(&VOL, &s, 256, CUR, DAT) == 1; i++)
        ;
}

void __sanitizer_print_stack_trace(void);

static void
on_alarm(int sig)
{
    (void)sig;
    static const char m[] = "  hung here:\n";
    write(2, m, sizeof m - 1);
    __sanitizer_print_stack_trace();
    _exit(3);
}

static int
fz_one(void)
{
    struct schfs_bdev bd;
    memset(&bd, 0, sizeof bd);
    bd.bread = md_read; bd.bwrite = md_write; bd.balloc = md_alloc;
    bd.balloc_run = md_run; bd.bfree = md_free;

    memset(&VOL, 0, sizeof VOL);
    if (schfs_vol_open(&VOL, &bd, &CTX, md_palloc, free) != 0)
        return 0;                              /* refused: a correct answer */
    for (int i = 0; i < VOL.norphans; i++)
        schfs_object_free(&VOL, VOL.orphans[i]);
    fz_walk(VOL.root_objectid, 0);
    if (!VOL.readonly) {
        write_some();
        if (schfs_vol_commit(&VOL) == 0)
            schfs_vol_rederive(&VOL);
        schfs_vol_commit(&VOL);
        // And once more, from what that wrote.
        memset(&VOL, 0, sizeof VOL);
        if (schfs_vol_open(&VOL, &bd, &CTX, md_palloc, free) == 0) {
            ops = 0;
            fz_walk(VOL.root_objectid, 0);
        }
    }
    return 0;
}

static int
fz_run(const char *cmd)
{
    int r = system(cmd);
    if (r == -1) return -1;
    if (WIFSIGNALED(r)) return 128 + WTERMSIG(r);
    return WEXITSTATUS(r);
}

int
main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: schfs_fuzz BASE.img ITERATIONS [SEED] [--fsck PATH] [--keep DIR]\n");
        return 2;
    }
    long iters = atol(argv[2]);
    uint64_t seed0 = 0x5eed;
    const char *fsck = NULL, *keep = NULL;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--fsck") && i + 1 < argc) fsck = argv[++i];
        else if (!strcmp(argv[i], "--keep") && i + 1 < argc) keep = argv[++i];
        else seed0 = strtoull(argv[i], 0, 0);
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseeko(f, 0, SEEK_END);
    NBLK = (uint64_t)ftello(f) / SCHFS_BLKSIZE;
    rewind(f);
    BASE = malloc(NBLK * SCHFS_BLKSIZE);
    DISK = malloc(NBLK * SCHFS_BLKSIZE);
    SEEN = malloc(NBLK);
    if (fread(BASE, SCHFS_BLKSIZE, NBLK, f) != NBLK) { perror("read"); return 2; }
    fclose(f);

    memcpy(DISK, BASE, NBLK * SCHFS_BLKSIZE);
    memset(SEEN, 0, NBLK);
    {
        int s = newest_slot();
        if (s < 0) { fprintf(stderr, "no uberblock in the base image\n"); return 2; }
        fz_collect(((struct schfs_uberblock *)BLK(SCHFS_UBER_START + s))->root, 0);
    }
    if (NNODES < 2) { fprintf(stderr, "the base image has too few nodes to damage\n"); return 2; }

    char tmp[] = "/tmp/schfs-fuzz-XXXXXX";
    char *dir = mkdtemp(tmp);
    char img[256], cmd[1024];
    snprintf(img, sizeof img, "%s/img", dir);
    long bad = 0, refused = 0, repaired = 0;

    for (long it = 0; it < iters; it++) {
        uint64_t seed = seed0 * 1000003ULL + (uint64_t)it;
        rng = seed * 0x9e3779b97f4a7c15ULL | 1;
        memcpy(DISK, BASE, NBLK * SCHFS_BLKSIZE);
        fz_damage();

        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            signal(SIGALRM, on_alarm);
            alarm(20);
            ops = 0;
            fz_one();
            _exit(0);
        }
        int st;
        waitpid(pid, &st, 0);
        int failed = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
        if (failed) {
            bad++;
            printf("  FAIL: seed %llu (iteration %ld): %s %d\n", (unsigned long long)seed0, it,
                   WIFSIGNALED(st) ? "died of signal" : WEXITSTATUS(st) == 3 ? "hung; exited" : "exited", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
        }
        // Also schfs_fsck: on the image as damaged, never on what the child wrote.
        if (fsck && (it % 4 == 0 || failed)) {
            FILE *o = fopen(img, "wb");
            fwrite(DISK, SCHFS_BLKSIZE, NBLK, o);
            fclose(o);
            snprintf(cmd, sizeof cmd, "timeout 60 %s %s --check >/dev/null 2>&1", fsck, img);
            int c = fz_run(cmd);
            if (c > 4 && c != 1) {
                bad++;
                printf("  FAIL: iteration %ld: schfs_fsck --check ended with %d\n", it, c);
            }
            snprintf(cmd, sizeof cmd, "timeout 60 %s %s --repair -q >/dev/null 2>&1", fsck, img);
            int r = fz_run(cmd);
            if (r != 0 && r != 1 && r != 4) {
                bad++;
                failed = 1;
                printf("  FAIL: iteration %ld: schfs_fsck --repair ended with %d\n", it, r);
            } else if (r == 0 || r == 1) {
                snprintf(cmd, sizeof cmd, "timeout 60 %s %s --check >/dev/null 2>&1", fsck, img);
                if (fz_run(cmd) != 0) {
                    bad++;
                    failed = 1;
                    printf("  FAIL: iteration %ld: --repair said it succeeded, --check disagrees\n", it);
                } else {
                    repaired++;
                }
            } else {
                refused++;
            }
            if (failed && keep) {
                memcpy(DISK, BASE, NBLK * SCHFS_BLKSIZE);
                rng = seed * 0x9e3779b97f4a7c15ULL | 1;
                fz_damage();
                snprintf(cmd, sizeof cmd, "%s/fuzz-%ld.img", keep, it);
                FILE *k = fopen(cmd, "wb");
                if (k) { fwrite(DISK, SCHFS_BLKSIZE, NBLK, k); fclose(k); }
            }
        }
    }
    unlink(img);
    rmdir(dir);
    printf("%ld damaged images: %ld failure%s", iters, bad, bad == 1 ? "" : "s");
    if (fsck)
        printf("; schfs_fsck repaired %ld and declined %ld", repaired, refused);
    printf("\n");
    return bad ? 1 : 0;
}
