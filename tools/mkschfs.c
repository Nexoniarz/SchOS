// SPDX-License-Identifier: GPL-2.0-or-later
//
// mkschfs — build a SchFS image from a host directory tree.
//
// This is the tool that makes the on-disk format real: everything the kernel
// mounts in phase 2 is produced here. It deliberately shares the actual
// filesystem code (btree.c, vol.c, obj.c, objw.c) rather than reimplementing
// the layout, so a disagreement between writer and reader is impossible by
// construction — there is only one implementation, exercised on the host where
// a mistake costs a second instead of a boot.
//
//   mkschfs out.img --sysroot DIR [--size BLOCKS] [--label NAME] [--owners FILE]
//
// Two behaviours worth knowing about:
//
//   * Identical file contents are stored once and hard-linked. sysroot/bin
//     holds a full copy of the toybox binary per applet, so this is the
//     difference between a 190 MB image and a 6 MB one.
//   * Output is reproducible. Directory entries are sorted, the UUID is
//     derived rather than random, and timestamps come from the source files,
//     so building the same tree twice gives byte-identical images and a diff
//     means something actually changed.

#define _FILE_OFFSET_BITS 64
#define SCHFS_HOSTED 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__linux__) || defined(__SCHOS__)
#include <sys/ioctl.h>
#define BLKGETSIZE64_NR 0x80081272u      /* Linux's, and SchOS's */
#endif
/* major()/minor() for device nodes. glibc puts them here; mingw has no such
   header and no device numbers at all, because Windows has no mknod. On that
   host the macros are stubbed: a device node cannot exist in the source tree
   being imaged, so the values are never anything but zero, and stubbing is
   honest where pretending to read st_rdev would not be. */
#ifdef __MINGW32__
#define major(x) 0
#define minor(x) 0
/* Symlinks, likewise. Windows has no lstat/readlink and mingw exposes neither,
   so on this host a symlink cannot be encountered while walking the tree --
   lstat degrades to stat, nothing is ever S_ISLNK, and readlink can only be
   reached through a branch that is now unreachable. Verified rather than
   assumed: `find sysroot -type l` returns nothing.

   If symlinks are ever staged (procfs wants /proc/<pid>/exe to be one), this
   host stops being able to build a faithful image and the stub must become a
   real Win32 reparse-point read. Failing loudly then is the point of the
   abort() below. */
#define lstat(p, b)      stat((p), (b))
#define S_ISLNK(m)       0
static long readlink(const char *p, char *b, unsigned long n)
{ (void)p; (void)b; (void)n; return -1; }
#elif defined(__linux__)
/* glibc and musl both put major()/minor() here, and glibc warns and then
   errors if you take them from <sys/types.h> instead. Linux only: macOS and
   the BSDs have no <sys/sysmacros.h> at all and define both in <sys/types.h>,
   which is already included above -- including it unconditionally is a build
   failure on every non-Linux Unix. */
#include <sys/sysmacros.h>
#endif

/* The nanoseconds of a file's mtime, where the host keeps them. */
#if defined(__APPLE__)
#define ST_MTIME_NSEC(st) ((st)->st_mtimespec.tv_nsec)
#elif defined(__MINGW32__)
#define ST_MTIME_NSEC(st) 0
#else
#define ST_MTIME_NSEC(st) ((st)->st_mtim.tv_nsec)
#endif

#include "../lib/schfs/btree.c"
#include "../lib/schfs/space.c"
#include "../lib/schfs/vol.c"
#include "../lib/schfs/obj.c"
#include "../lib/schfs/objw.c"
#include "../lib/schfs/attr.c"

// .sip packages as a source (--sip): docs/architecture/sip.md. Not on the
// Windows host build, which has neither pread nor nanosecond mtimes to fill in.
#ifndef __MINGW32__
#define MKSCHFS_SIP 1
#include "../lib/sip/sha256.c"
#include "../lib/sip/sip.c"
#endif

/* ------------------------------------------------------------------ */
/* File-backed block device                                            */
/* ------------------------------------------------------------------ */

struct imgdev {
    FILE             *f;
    struct schfs_vol *vol;
    uint64_t          nblocks;
    long              reads, writes;
};

static struct imgdev IMG;

// A write-back cache of recent blocks, direct-mapped by block number.
//
// The tree reads a block back about ten times for every block it writes, and
// rewrites a block several times before a commit. On the build machine the
// page cache absorbs both; written to a disk device from SchOS's installer
// there is no cache at all, every one was a disk transfer, and a 450 MB install
// spent six minutes in them. A dirty block goes out when its slot is wanted for
// another block, and every dirty block goes out in img_flush -- which the
// commit calls before it writes the uberblock and again after, so the
// uberblock still cannot reach the disk ahead of the tree it names.
#define CACHE_SLOTS 8192                 /* 32 MB */
static unsigned char *cache_data;
static uint64_t      *cache_tag;         /* block + 1; 0 is empty */
static unsigned char *cache_dirty;

static int
raw_write(struct imgdev *d, uint64_t b, const void *buf)
{
    if (fseeko(d->f, (off_t)b * SCHFS_BLKSIZE, SEEK_SET) != 0)
        return -1;
    if (fwrite(buf, 1, SCHFS_BLKSIZE, d->f) != SCHFS_BLKSIZE)
        return -1;
    d->writes++;
    return 0;
}

static int
cache_writeback(struct imgdev *d)
{
    if (!cache_data)
        return 0;
    for (unsigned i = 0; i < CACHE_SLOTS; i++)
        if (cache_dirty[i]) {
            if (raw_write(d, cache_tag[i] - 1, cache_data + (size_t)i * SCHFS_BLKSIZE))
                return -1;
            cache_dirty[i] = 0;
        }
    return 0;
}

// Put a block in the cache; `dirty` when it is a write. Returns -1 only when
// writing out the block it displaces failed.
static int
cache_put(struct imgdev *d, uint64_t b, const void *buf, int dirty)
{
    static int tried;
    if (!cache_data && !tried) {
        tried = 1;
        cache_data  = malloc((size_t)CACHE_SLOTS * SCHFS_BLKSIZE);
        cache_tag   = calloc(CACHE_SLOTS, sizeof *cache_tag);
        cache_dirty = calloc(CACHE_SLOTS, 1);
        if (!cache_data || !cache_tag || !cache_dirty) {
            free(cache_data);
            free(cache_tag);
            free(cache_dirty);
            cache_data = NULL;
        }
    }
    if (!cache_data)
        return dirty ? raw_write(d, b, buf) : 0;
    unsigned i = (unsigned)(b % CACHE_SLOTS);
    unsigned char *slot = cache_data + (size_t)i * SCHFS_BLKSIZE;
    if (cache_dirty[i] && cache_tag[i] != b + 1 &&
        raw_write(d, cache_tag[i] - 1, slot) != 0)
        return -1;
    memcpy(slot, buf, SCHFS_BLKSIZE);
    cache_tag[i] = b + 1;
    cache_dirty[i] = (unsigned char)dirty;
    return 0;
}

static int
img_read(void *ctx, uint64_t b, void *buf)
{
    struct imgdev *d = ctx;
    if (b >= d->nblocks)
        return -1;
    if (cache_data && cache_tag[b % CACHE_SLOTS] == b + 1) {
        memcpy(buf, cache_data + (size_t)(b % CACHE_SLOTS) * SCHFS_BLKSIZE, SCHFS_BLKSIZE);
        return 0;
    }
    if (fseeko(d->f, (off_t)b * SCHFS_BLKSIZE, SEEK_SET) != 0)
        return -1;
    if (fread(buf, 1, SCHFS_BLKSIZE, d->f) != SCHFS_BLKSIZE)
        return -1;
    d->reads++;
    return cache_put(d, b, buf, 0);
}

static int
img_write(void *ctx, uint64_t b, const void *buf)
{
    struct imgdev *d = ctx;
    if (b >= d->nblocks)
        return -1;
    return cache_put(d, b, buf, 1);
}

// Make what has been written actually reach the file.
//
// The kernel's version of this hook drains the buffer cache and then tells the
// drive to commit its own cache; here the equivalent stages are stdio's buffer
// and the operating system's page cache. The image mkschfs is building is
// normally consumed by something else the moment it exits, so this is mostly
// belt and braces -- but the commit path calls it, and a hook that lies about
// having flushed is exactly the bug this whole change set is about.
static int out_is_dev;         /* writing a device rather than an image file */

static int
img_flush(void *ctx)
{
    struct imgdev *d = ctx;
    if (cache_writeback(d) != 0 || fflush(d->f) != 0)
        return -1;
    // On a device the commit's barrier has to reach the drive: the uberblock
    // must not land before the tree it points at.
    if (out_is_dev && fsync(fileno(d->f)) != 0)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Allocation                                                           */
/*                                                                      */
/* Straight through to the volume's space manager. An earlier version    */
/* kept a build-time free list of its own, because the bump allocator it */
/* replaced could only ever take back the block it handed out last and   */
/* a build otherwise leaked one root-to-leaf path per insert. Two things */
/* made that unnecessary: the space manager reuses any freed block, and  */
/* the tree now rewrites its own nodes in place within a transaction     */
/* group, so a build barely frees anything in the first place.           */
/* ------------------------------------------------------------------ */

static uint64_t
img_alloc(void *ctx)
{
    return schfs_vol_alloc(((struct imgdev *)ctx)->vol);
}

static uint64_t
img_alloc_run(void *ctx, uint64_t n)
{
    return schfs_vol_alloc_run(((struct imgdev *)ctx)->vol, n);
}

static void
img_free(void *ctx, uint64_t b, uint64_t gen)
{
    schfs_vol_free(((struct imgdev *)ctx)->vol, b, gen);
}

// Pages for the allocation bitmap. calloc rather than malloc so a bug that
// forgets to initialise one shows up as "everything is free" consistently
// rather than as whatever the heap happened to contain.
static void *
img_palloc(void)
{
    return calloc(1, SCHFS_BLKSIZE);
}

static void
img_pfree(void *p)
{
    free(p);
}

/* ------------------------------------------------------------------ */
/* Content dedup                                                       */
/*                                                                     */
/* sysroot/bin contains one independent ~800 KB copy of toybox per      */
/* applet name. Storing each separately is the difference between an    */
/* image that fits in RAM and one that does not, so identical content   */
/* becomes one object with several names -- a plain hard link, which    */
/* the format already supports through nlink.                          */
/* ------------------------------------------------------------------ */

struct dedup_ent {
    char     *path;
    dev_t     hdev;                    /* host device+inode: when these match, */
    ino_t     hino;                    /* it is literally the same file        */
    off_t     size;
    uint32_t  crc;
    uint64_t  ino;
};

static struct dedup_ent *dedup_tab;
static int               dedup_n, dedup_cap;

/* A file the host already told us is the same file.
 *
 * ports/toybox/Makefile hard-links its 236 applet names to one binary, so this
 * settles all but the first of them without reading anything: the content path
 * below reads the candidate to CRC it and then re-reads both files to confirm,
 * which is half a gigabyte of I/O for an answer fstat already has. */
static uint64_t
dedup_lookup_ino(dev_t hdev, ino_t hino)
{
    if (hino == 0)
        return 0;
    for (int i = 0; i < dedup_n; i++)
        if (dedup_tab[i].hdev == hdev && dedup_tab[i].hino == hino)
            return dedup_tab[i].ino;
    return 0;
}

static int
files_identical(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    if (!fa || !fb) { if (fa) fclose(fa); if (fb) fclose(fb); return 0; }
    int same = 1;
    for (;;) {
        char ba[8192], bb[8192];
        size_t na = fread(ba, 1, sizeof(ba), fa);
        size_t nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || memcmp(ba, bb, na) != 0) { same = 0; break; }
        if (na == 0) break;
    }
    fclose(fa); fclose(fb);
    return same;
}

// Size and CRC agreeing is not proof, so a candidate is confirmed byte by byte.
// Silently hard-linking two files that merely collide would corrupt the image
// in a way nothing downstream could detect.
static uint64_t
dedup_lookup(const char *path, off_t size, uint32_t crc)
{
    for (int i = 0; i < dedup_n; i++)
        if (dedup_tab[i].size == size && dedup_tab[i].crc == crc &&
            files_identical(dedup_tab[i].path, path))
            return dedup_tab[i].ino;
    return 0;
}

static void
dedup_remember(const char *path, const struct stat *st,
               off_t size, uint32_t crc, uint64_t ino)
{
    dev_t dedup_hdev = st->st_nlink > 1 ? st->st_dev : 0;
    ino_t dedup_hino = st->st_nlink > 1 ? st->st_ino : 0;

    if (dedup_n == dedup_cap) {
        dedup_cap = dedup_cap ? dedup_cap * 2 : 256;
        dedup_tab = realloc(dedup_tab, (size_t)dedup_cap * sizeof(*dedup_tab));
        if (!dedup_tab) { perror("realloc"); exit(1); }
    }
    dedup_tab[dedup_n].path = strdup(path);
    dedup_tab[dedup_n].hdev = dedup_hdev;
    dedup_tab[dedup_n].hino = dedup_hino;
    dedup_tab[dedup_n].size = size;
    dedup_tab[dedup_n].crc  = crc;
    dedup_tab[dedup_n].ino  = ino;
    dedup_n++;
}

/* ------------------------------------------------------------------ */

static struct schfs_vol VOL;
static char             DATABLK[SCHFS_BLKSIZE];
static char             CURBLK[SCHFS_BLKSIZE];

// The volume's three scratch blocks. Statics rather than locals because the
// same code runs in the kernel, where a 4096-byte local is the whole stack —
// keeping the shapes identical is what makes the host the place bugs are found.
static char             CTX_A[SCHFS_BLKSIZE];
static char             CTX_B[SCHFS_BLKSIZE];
static char             CTX_C[SCHFS_BLKSIZE];
static struct schfs_ctx CTX = { CTX_A, CTX_B, CTX_C };

static long nfiles, ndirs, nlinks, nsymlinks, ndevs, nshared;
static long long nbytes, ndeduped;

// For installing from a running system rather than building from a staged
// tree: the files' real owners, nothing below another mount (/proc, /dev and
// the rest are made as empty directories), and a line per file for a progress
// bar. See cmd/schinst.
static int         keep_owners, one_fs, progress;
static dev_t       root_dev;

static void
die(const char *what, int r)
{
    fprintf(stderr, "mkschfs: %s failed (%d)%s\n", what, r,
            r == -3 ? " -- image is full, try a larger --size" : "");
    exit(1);
}

/* Who owns what. The host's owners mean nothing inside the image -- every file
   came from whoever ran the build -- so everything is root's unless a rule in
   the --owners file says otherwise. One rule per line, `path uid gid [mode]`,
   with the path relative to the sysroot ("/home/schos"). uid and gid apply to
   the path and to everything below it; a mode, in octal, to that path alone.
   Later rules win. */
struct owner_rule { char *path; uint32_t uid, gid; int has_mode; uint32_t mode; };
static struct owner_rule *owner_rules;
static int nowner_rules;
static const char *cur_rel;       /* the entry being added, set by add_entry */

static void
load_owners(const char *file)
{
    FILE *f = fopen(file, "r");
    char line[1024];
    if (!f) { perror(file); exit(1); }
    while (fgets(line, sizeof line, f)) {
        char path[900];
        unsigned uid, gid, mode;
        int n;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        n = sscanf(line, "%899s %u %u %o", path, &uid, &gid, &mode);
        if (n < 3) { fprintf(stderr, "mkschfs: bad owners line: %s", line); exit(1); }
        owner_rules = realloc(owner_rules, (size_t)(nowner_rules + 1) * sizeof *owner_rules);
        owner_rules[nowner_rules].path = strdup(path);
        owner_rules[nowner_rules].uid = uid;
        owner_rules[nowner_rules].gid = gid;
        owner_rules[nowner_rules].has_mode = n == 4;
        owner_rules[nowner_rules].mode = mode;
        nowner_rules++;
    }
    fclose(f);
}

static void
apply_owners(struct schfs_inode *in)
{
    if (!cur_rel)
        return;
    for (int i = 0; i < nowner_rules; i++) {
        const char *r = owner_rules[i].path;
        size_t n;
        if (*r == '/')
            r++;                  /* cur_rel is relative: "home/schos" */
        n = strlen(r);
        int exact = strcmp(cur_rel, r) == 0;
        if (!exact && !(strncmp(cur_rel, r, n) == 0 && cur_rel[n] == '/'))
            continue;
        in->uid = owner_rules[i].uid;
        in->gid = owner_rules[i].gid;
        if (exact && owner_rules[i].has_mode)
            in->mode = owner_rules[i].mode;
    }
}

static void
inode_init(struct schfs_inode *in, const struct stat *st, uint16_t type,
           uint64_t parent)
{
    memset(in, 0, sizeof(*in));
    in->parent = parent;
    in->nlink  = 1;
    in->mode   = st ? (uint32_t)(st->st_mode & 07777)
                    : (type == SCHFS_T_DIR ? 0755u : 0644u);
    in->uid    = keep_owners && st ? (uint32_t)st->st_uid : 0;
    in->gid    = keep_owners && st ? (uint32_t)st->st_gid : 0;
    apply_owners(in);
    // The owner rules speak in permission bits; the type goes on afterwards.
    in->mode   = SCHFS_MODE(type, in->mode);
    if (st) {
        // All four come from mtime, deliberately.
        //
        // Copying the host's atime would make the output depend on when the
        // source files were last *read* -- and mkschfs reads every one of them,
        // so building the same tree twice produced two different images. ctime
        // is similar: it tracks host inode changes that mean nothing inside the
        // image. mtime is the only one that describes the content, which is the
        // only thing being copied.
        in->mtime.sec  = (int64_t)st->st_mtime;
        in->mtime.nsec = (uint32_t)ST_MTIME_NSEC(st);
        in->atime = in->ctime = in->btime = in->mtime;
    }
}

static void
bump_nlink(uint64_t ino)
{
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    struct schfs_inode in;
    int r = schfs_inode_get(&VOL, &c, ino, &in);
    if (r != 0)
        die("re-reading an inode for a hard link", r);
    in.nlink++;
    // Under v1 this was the bug that shipped broken images: nlink was bumped
    // but the inode's checksum was not recomputed, so every deduped file failed
    // its own integrity check on first open. Here the checksum belongs to the
    // tree node and is recomputed by the insert, so it cannot get out of step.
    r = schfs_inode_put(&VOL, ino, &in);
    if (r != 0)
        die("writing back a hard link count", r);
}

static uint64_t
add_file(uint64_t parent, const char *host, const char *name,
         const struct stat *st)
{
    // A hard link is the same inode by definition, so ask the host before
    // reading anything.
    if (st->st_nlink > 1) {
        uint64_t hit = dedup_lookup_ino(st->st_dev, st->st_ino);
        if (hit) {
            int r = schfs_dir_add(&VOL, parent, name, (unsigned)strlen(name),
                                  hit, SCHFS_T_FILE);
            if (r != 0)
                die("linking a deduplicated file", r);
            bump_nlink(hit);
            nlinks++;
            ndeduped += st->st_size;
            return hit;
        }
    }

    // CRC the content: it is both the dedup key and a cheap way to avoid
    // reading candidates that cannot possibly match.
    FILE *f = fopen(host, "rb");
    if (!f) { perror(host); exit(1); }
    uint32_t crc = 0;
    for (;;) {
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n == 0) break;
        crc = schfs_crc32c(crc, buf, (unsigned)n);
    }

    // Identical content: a file of its own that shares the other's blocks
    // (a reflink), not a hard link to it. A hard link made the two one file --
    // the second took the first's owner, mode and times, and an edit in place
    // to either changed both. That is harmless in a read-mostly image and
    // wrong on an installed system: /etc/group and its backup /etc/group- are
    // identical when an image is made, and are anything but afterwards.
    uint64_t existing = dedup_lookup(host, st->st_size, crc);
    if (existing) {
        fclose(f);
        uint64_t ino = schfs_alloc_objectid(&VOL);
        struct schfs_inode in;
        inode_init(&in, st, SCHFS_T_FILE, parent);
        int r = schfs_inode_put(&VOL, ino, &in);
        if (r != 0) die("writing a file inode", r);
        r = schfs_file_reflink(&VOL, existing, ino);
        if (r != 0) die("sharing a deduplicated file's blocks", r);
        r = schfs_dir_add(&VOL, parent, name, (unsigned)strlen(name),
                          ino, SCHFS_T_FILE);
        if (r != 0)
            die("adding a directory entry", r);
        if (st->st_nlink > 1)               // its own hard links find it
            dedup_remember(host, st, st->st_size, crc, ino);
        nshared++;
        nfiles++;
        ndeduped += st->st_size;
        return ino;
    }

    // The final size is known before a byte is written, so the block count goes
    // into the inode on its first and only write, and the whole run of data
    // blocks is claimed up front. That is what collapses a multi-megabyte file
    // into a single extent record instead of one per 4 KB block.
    uint64_t need = ((uint64_t)st->st_size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;

    uint64_t ino = schfs_alloc_objectid(&VOL);
    struct schfs_inode in;
    inode_init(&in, st, SCHFS_T_FILE, parent);
    in.blocks = need;
    int r = schfs_inode_put(&VOL, ino, &in);
    if (r != 0) die("writing a file inode", r);

    r = schfs_file_reserve(&VOL, ino, need);
    if (r != 0) die("reserving data blocks", r);

    rewind(f);
    for (;;) {
        // Large chunks on purpose: each append call re-reads and rewrites the
        // inode, and every tree write copies its path, so appending a big file
        // 8 KB at a time spends more space on metadata churn than on data.
        static char buf[256 * 1024];
        size_t n = fread(buf, 1, sizeof(buf), f);
        if (n == 0) break;
        r = schfs_file_append(&VOL, ino, buf, (unsigned)n, DATABLK);
        if (r != 0) die("writing file data", r);
        nbytes += (long long)n;
    }
    fclose(f);

    r = schfs_dir_add(&VOL, parent, name, (unsigned)strlen(name),
                      ino, SCHFS_T_FILE);
    if (r != 0) die("adding a directory entry", r);

    dedup_remember(host, st, st->st_size, crc, ino);
    nfiles++;
    return ino;
}

static void
add_symlink(uint64_t parent, const char *host, const char *name,
            const struct stat *st)
{
    char target[4096];
    ssize_t n = readlink(host, target, sizeof(target) - 1);
    if (n < 0) { perror(host); exit(1); }
    target[n] = '\0';

    uint64_t need = ((uint64_t)n + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;
    uint64_t ino = schfs_alloc_objectid(&VOL);
    struct schfs_inode in;
    inode_init(&in, st, SCHFS_T_SYMLINK, parent);
    in.blocks = need;
    int r = schfs_inode_put(&VOL, ino, &in);
    if (r != 0) die("writing a symlink inode", r);

    // The target is stored as the object's data, exactly like a file's
    // contents, so nothing special is needed to read it back.
    r = schfs_file_reserve(&VOL, ino, need);
    if (r != 0) die("reserving a symlink block", r);
    r = schfs_file_append(&VOL, ino, target, (unsigned)n, DATABLK);
    if (r != 0) die("writing a symlink target", r);

    r = schfs_dir_add(&VOL, parent, name, (unsigned)strlen(name),
                      ino, SCHFS_T_SYMLINK);
    if (r != 0) die("adding a symlink entry", r);
    nsymlinks++;
}

static void
add_dev(uint64_t parent, const char *name, const struct stat *st)
{
    uint64_t ino = schfs_alloc_objectid(&VOL);
    struct schfs_inode in;
    uint16_t type = S_ISBLK(st->st_mode) ? SCHFS_T_BLK : SCHFS_T_CHR;
    inode_init(&in, st, type, parent);
    in.rdev_major = (uint32_t)major(st->st_rdev);
    in.rdev_minor = (uint32_t)minor(st->st_rdev);
    int r = schfs_inode_put(&VOL, ino, &in);
    if (r != 0) die("writing a device inode", r);

    r = schfs_dir_add(&VOL, parent, name, (unsigned)strlen(name),
                      ino, type);
    if (r != 0) die("adding a device entry", r);
    ndevs++;
}

/* Sorted directory listing, so images are reproducible. */
struct namelist { char **v; int n, cap; };

static void
nl_add(struct namelist *l, const char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, (size_t)l->cap * sizeof(*l->v));
        if (!l->v) { perror("realloc"); exit(1); }
    }
    l->v[l->n++] = strdup(s);
}

static int
nl_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void add_tree(uint64_t dirino, const char *hostdir);

// Paths kept out of the image, sysroot-relative.
//
// Same rule and same spelling as mkfs.c, because the two tools build the same
// tree and a path excluded from one must be excluded from the other. This is a
// licensing mechanism before it is a size one: the ramdisk image is linked into
// the kernel binary, so anything staged in sysroot/ when it is built becomes
// part of a distributable artifact.
#define MAXEXCLUDE 32
static const char *excludes[MAXEXCLUDE];
static int         nexcludes;
// strlen(sysroot) + 1, so a host path can be turned back into the
// sysroot-relative one the exclude patterns are written against.
static size_t      sysroot_prefix;

// Matches exactly, or as a directory prefix so that "usr/share/misc" also drops
// "usr/share/misc/big.dat".
static int
is_excluded(const char *relpath)
{
    for (int i = 0; i < nexcludes; i++) {
        size_t n = strlen(excludes[i]);
        if (strncmp(relpath, excludes[i], n) == 0 &&
            (relpath[n] == '\0' || relpath[n] == '/'))
            return 1;
    }
    return 0;
}

// Returns 1 if the entry was a directory, so the caller can total up the link
// count without walking the directory a second time.
static int
add_entry(uint64_t dirino, const char *hostdir, const char *name)
{
    char path[8192];
    snprintf(path, sizeof(path), "%s/%s", hostdir, name);

    // Checked before the entry is dispatched, so an excluded directory is never
    // opened and never gets an inode -- an empty directory left behind would
    // still describe what was removed.
    if (nexcludes && strlen(path) > sysroot_prefix &&
        is_excluded(path + sysroot_prefix)) {
        fprintf(stderr, "mkschfs: excluding %s\n", path + sysroot_prefix);
        return 0;
    }

    struct stat st;
    // lstat, not stat: a symlink must be stored as a symlink rather than
    // silently turned into a second copy of whatever it points at.
    if (lstat(path, &st) != 0) { perror(path); exit(1); }
    cur_rel = strlen(path) >= sysroot_prefix ? path + sysroot_prefix : path;

    if (strlen(name) > SCHFS_NAME_MAX) {
        fprintf(stderr, "mkschfs: name too long (max %d): %s\n",
                SCHFS_NAME_MAX, path);
        exit(1);
    }

    if (S_ISDIR(st.st_mode)) {
        uint64_t ino = schfs_alloc_objectid(&VOL);
        struct schfs_inode in;
        inode_init(&in, &st, SCHFS_T_DIR, dirino);
        in.nlink = 2;                /* itself and its own "." */
        int r = schfs_inode_put(&VOL, ino, &in);
        if (r != 0) die("writing a directory inode", r);
        r = schfs_dir_add(&VOL, dirino, name, (unsigned)strlen(name),
                          ino, SCHFS_T_DIR);
        if (r != 0) die("adding a subdirectory entry", r);
        ndirs++;
        // A mount point under --one-file-system: the directory, empty.
        if (!(one_fs && st.st_dev != root_dev))
            add_tree(ino, path);
        return 1;
    }
    if (S_ISLNK(st.st_mode))
        add_symlink(dirino, path, name, &st);
    else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode))
        add_dev(dirino, name, &st);
    else if (S_ISREG(st.st_mode)) {
        add_file(dirino, path, name, &st);
        if (progress) {
            printf("progress %lld\n", (long long)(nbytes + ndeduped));
            fflush(stdout);
        }
    }
    else
        fprintf(stderr, "mkschfs: skipping %s (unsupported file type)\n", path);
    return 0;
}

static void
add_tree(uint64_t dirino, const char *hostdir)
{
    DIR *d = opendir(hostdir);
    if (!d) { perror(hostdir); exit(1); }

    struct namelist l = { 0, 0, 0 };
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        nl_add(&l, e->d_name);
    }
    closedir(d);

    // qsort declares its first argument non-null, and an empty directory
    // leaves l.v at NULL. Every implementation ignores the pointer when the
    // count is zero; the standard does not say they have to.
    if (l.n > 0)
        qsort(l.v, l.n, sizeof(*l.v), nl_cmp);
    long subdirs = 0;
    for (int i = 0; i < l.n; i++) {
        subdirs += add_entry(dirino, hostdir, l.v[i]);
        free(l.v[i]);
    }
    free(l.v);

    // A directory's link count is 2 (itself, and its own ".") plus one per
    // subdirectory, because each subdirectory's ".." points back here. ".." is
    // synthetic in SchFS, but the count still has to match what POSIX tools
    // expect, or "find -type d" prunes real directories and du walks the tree
    // wrongly. Written last because the count is not known until the children
    // have been added.
    struct schfs_cursor c;
    schfs_cursor_init(&c, &VOL.tree, CURBLK);
    struct schfs_inode in;
    if (schfs_inode_get(&VOL, &c, dirino, &in) != 0)
        die("re-reading a directory inode", -2);
    in.nlink = (uint32_t)(2 + subdirs);
    if (schfs_inode_put(&VOL, dirino, &in) != 0)
        die("writing a directory link count", -2);
}

/* ------------------------------------------------------------------ */
/* A .sip image as the source (--sip)                                   */
/* ------------------------------------------------------------------ */

#ifdef MKSCHFS_SIP
struct sip_sink { uint64_t ino; char *buf; size_t n; };

static int
sip_sink(void *ctx, const void *p, size_t n)
{
    struct sip_sink *k = ctx;
    enum { CAP = 256 * 1024 };      // append in large pieces: see add_file
    const char *c = p;
    while (n) {
        size_t take = CAP - k->n < n ? CAP - k->n : n;
        memcpy(k->buf + k->n, c, take);
        k->n += take;
        c += take;
        n -= take;
        if (k->n == CAP) {
            if (schfs_file_append(&VOL, k->ino, k->buf, (unsigned)k->n, DATABLK) != 0)
                return -1;
            k->n = 0;
        }
    }
    return 0;
}

// The stat an entry would have had: what inode_init() reads, owners included.
static void
sip_stat(const struct sip_entry *e, struct stat *st)
{
    memset(st, 0, sizeof *st);
    st->st_mode = (mode_t)e->mode;
    st->st_uid = e->uid;
    st->st_gid = e->gid;
    st->st_mtim.tv_sec = (time_t)e->mtime;
    st->st_mtim.tv_nsec = (long)e->mtime_nsec;
    st->st_nlink = 1;
}

static void
add_sip(const char *file, const char *image)
{
    struct sip sp;
    if (sip_open(&sp, file) != 0) {
        fprintf(stderr, "mkschfs: %s\n", sp.err);
        exit(1);
    }
    int im = sip_image_find(&sp, image);
    if (im < 0) {
        fprintf(stderr, "mkschfs: %s has no image %s\n", file, image ? image : "");
        exit(1);
    }
    uint8_t *ix;
    size_t len, off = 0;
    if (sip_index_load(&sp, im, &ix, &len) != 0) {
        fprintf(stderr, "mkschfs: %s\n", sp.err);
        exit(1);
    }
    uint64_t n = sp.images[im].nentries ? sp.images[im].nentries : 1;
    const struct sip_entry **ent = calloc(n, sizeof *ent);
    uint64_t *ino = calloc(n, sizeof *ino);
    uint32_t *subdirs = calloc(n, sizeof *subdirs);
    uint64_t *blob_ino = calloc(sp.h.nblobs ? sp.h.nblobs : 1, sizeof *blob_ino);
    uint64_t *stack = malloc(n * sizeof *stack);         // open directories
    char *buf = malloc(256 * 1024);
    if (!ent || !ino || !subdirs || !blob_ino || !stack || !buf) { perror("malloc"); exit(1); }
    keep_owners = 1;                 // the package says who owns what
    long long done_bytes = 0;
    int depth = 0;
    uint64_t i = 0;
    const struct sip_entry *e;

    for (; (e = sip_entry_next(&sp, ix, len, &off)) != NULL; i++) {
        if (i >= n) { fprintf(stderr, "mkschfs: %s: more entries than the image says\n", file); exit(1); }
        ent[i] = e;
        const char *path = sip_entry_path(e);
        struct stat st;
        sip_stat(e, &st);
        if (i == 0) {                // the image's root is the volume's
            if (e->type != SIP_DIR || e->pathlen) {
                fprintf(stderr, "mkschfs: %s: the image does not begin with its root\n", file);
                exit(1);
            }
            struct schfs_inode in;
            inode_init(&in, &st, SCHFS_T_DIR, 0);
            in.nlink = 2;
            if (schfs_inode_put(&VOL, VOL.root_objectid, &in) != 0) die("writing the root inode", -2);
            ino[0] = VOL.root_objectid;
            stack[depth++] = 0;
            continue;
        }
        // The parent: the innermost open directory whose path is this one's
        // prefix. Entries are in pre-order, so leaving a directory is final.
        for (;;) {
            const struct sip_entry *d = ent[stack[depth - 1]];
            uint32_t dl = d->pathlen;
            if (dl == 0 || (dl < e->pathlen && !memcmp(sip_entry_path(d), path, dl) && path[dl] == '/'))
                break;
            if (--depth == 0) { fprintf(stderr, "mkschfs: %s: entries out of order\n", file); exit(1); }
        }
        uint64_t pe = stack[depth - 1], parent = ino[pe];
        const char *name = path;
        for (uint32_t k = 0; k < e->pathlen; k++)
            if (path[k] == '/') name = path + k + 1;
        unsigned nl = (unsigned)(e->pathlen - (uint32_t)(name - path));
        if (nl == 0 || nl > SCHFS_NAME_MAX) { fprintf(stderr, "mkschfs: %s: a bad name\n", file); exit(1); }
        struct schfs_inode in;
        int r;

        switch (e->type) {
        case SIP_DIR:
            ino[i] = schfs_alloc_objectid(&VOL);
            inode_init(&in, &st, SCHFS_T_DIR, parent);
            in.nlink = 2;
            if ((r = schfs_inode_put(&VOL, ino[i], &in)) != 0) die("writing a directory inode", r);
            if ((r = schfs_dir_add(&VOL, parent, name, nl, ino[i], SCHFS_T_DIR)) != 0) die("adding a directory", r);
            subdirs[pe]++;
            stack[depth++] = i;
            ndirs++;
            break;
        case SIP_FILE: {
            uint64_t blob = e->ref;
            if (blob != SIP_NOBLOB && (blob >= sp.h.nblobs || sp.blobs[blob].size != e->size)) {
                fprintf(stderr, "mkschfs: %s: /%.*s names a blob that does not match\n", file, (int)e->pathlen, path);
                exit(1);
            }
            ino[i] = schfs_alloc_objectid(&VOL);
            inode_init(&in, &st, SCHFS_T_FILE, parent);
            if (blob != SIP_NOBLOB && blob_ino[blob]) {
                // Seen before: share its blocks (see add_file).
                if ((r = schfs_inode_put(&VOL, ino[i], &in)) != 0) die("writing a file inode", r);
                if ((r = schfs_file_reflink(&VOL, blob_ino[blob], ino[i])) != 0) die("sharing a file's blocks", r);
                nshared++;
                ndeduped += (long long)e->size;
            } else {
                uint64_t need = (e->size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;
                in.blocks = need;
                if ((r = schfs_inode_put(&VOL, ino[i], &in)) != 0) die("writing a file inode", r);
                if (need && (r = schfs_file_reserve(&VOL, ino[i], need)) != 0) die("reserving data blocks", r);
                if (blob != SIP_NOBLOB) {
                    struct sip_sink k = { ino[i], buf, 0 };
                    if (sip_blob_read(&sp, blob, sip_sink, &k) != 0) {
                        fprintf(stderr, "mkschfs: /%.*s: %s\n", (int)e->pathlen, path, sp.err);
                        exit(1);
                    }
                    if (k.n && (r = schfs_file_append(&VOL, ino[i], buf, (unsigned)k.n, DATABLK)) != 0)
                        die("writing file data", r);
                    blob_ino[blob] = ino[i];
                    nbytes += (long long)e->size;
                }
            }
            if ((r = schfs_dir_add(&VOL, parent, name, nl, ino[i], SCHFS_T_FILE)) != 0) die("adding a file", r);
            nfiles++;
            done_bytes += (long long)e->size;
            if (progress) {
                printf("progress %lld\n", done_bytes);
                fflush(stdout);
            }
            break;
        }
        case SIP_LINK:
            if (e->ref >= i || !ino[e->ref] || ent[e->ref]->type == SIP_DIR) {
                fprintf(stderr, "mkschfs: %s: /%.*s links to nothing\n", file, (int)e->pathlen, path);
                exit(1);
            }
            ino[i] = ino[e->ref];
            {
                const struct sip_entry *t = ent[e->ref];
                uint16_t ty = t->type == SIP_SYMLINK ? SCHFS_T_SYMLINK : t->type == SIP_CHR ? SCHFS_T_CHR :
                              t->type == SIP_BLK ? SCHFS_T_BLK : t->type == SIP_FIFO ? SCHFS_T_FIFO : SCHFS_T_FILE;
                if ((r = schfs_dir_add(&VOL, parent, name, nl, ino[i], ty)) != 0) die("adding a hard link", r);
            }
            bump_nlink(ino[i]);
            nlinks++;
            break;
        case SIP_SYMLINK: {
            uint64_t need = (e->size + SCHFS_BLKSIZE - 1) / SCHFS_BLKSIZE;
            ino[i] = schfs_alloc_objectid(&VOL);
            inode_init(&in, &st, SCHFS_T_SYMLINK, parent);
            in.mode = SCHFS_MODE(SCHFS_T_SYMLINK, 0777);
            in.blocks = need;
            if ((r = schfs_inode_put(&VOL, ino[i], &in)) != 0) die("writing a symlink inode", r);
            if ((r = schfs_file_reserve(&VOL, ino[i], need)) != 0) die("reserving a symlink block", r);
            if ((r = schfs_file_append(&VOL, ino[i], sip_entry_target(e), (unsigned)e->size, DATABLK)) != 0)
                die("writing a symlink target", r);
            if ((r = schfs_dir_add(&VOL, parent, name, nl, ino[i], SCHFS_T_SYMLINK)) != 0) die("adding a symlink", r);
            nsymlinks++;
            break;
        }
        case SIP_CHR:
        case SIP_BLK:
        case SIP_FIFO: {
            uint16_t ty = e->type == SIP_CHR ? SCHFS_T_CHR : e->type == SIP_BLK ? SCHFS_T_BLK : SCHFS_T_FIFO;
            ino[i] = schfs_alloc_objectid(&VOL);
            inode_init(&in, &st, ty, parent);
            if (e->type != SIP_FIFO) {
                in.rdev_major = (uint32_t)major((dev_t)e->ref);
                in.rdev_minor = (uint32_t)minor((dev_t)e->ref);
            }
            if ((r = schfs_inode_put(&VOL, ino[i], &in)) != 0) die("writing a device inode", r);
            if ((r = schfs_dir_add(&VOL, parent, name, nl, ino[i], ty)) != 0) die("adding a device", r);
            ndevs++;
            break;
        }
        }
    }
    if (off != len || i != sp.images[im].nentries) {
        fprintf(stderr, "mkschfs: %s: %s\n", file, sp.err[0] ? sp.err : "the index ends early");
        exit(1);
    }
    // Directory link counts: 2, plus one per subdirectory (see add_tree).
    for (uint64_t k = 0; k < i; k++) {
        if (ent[k]->type != SIP_DIR || !subdirs[k])
            continue;
        struct schfs_cursor c;
        struct schfs_inode in;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        if (schfs_inode_get(&VOL, &c, ino[k], &in) != 0) die("re-reading a directory inode", -2);
        in.nlink = 2 + subdirs[k];
        if (schfs_inode_put(&VOL, ino[k], &in) != 0) die("writing a directory link count", -2);
    }
    free(ent); free(ino); free(subdirs); free(blob_ino); free(stack); free(buf); free(ix);
    sip_close(&sp);
}
#endif

int
main(int argc, char **argv)
{
    const char *out = NULL, *sysroot = NULL, *label = "schos";
    // Take a snapshot of the finished tree. Mostly for testing the snapshot
    // paths end to end -- an image that ships with one is a perfectly ordinary
    // thing to want, and it is one call.
    const char *snapname = NULL;
    int random_seed = 0;
    uint64_t nblocks = 6000;
    int size_given = 0;
    const char *sipfile = NULL, *sipimage = NULL;
    const char *adds[8];
    int nadds = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sysroot") == 0 && i + 1 < argc)
            sysroot = argv[++i];
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc)
            nblocks = strtoull(argv[++i], NULL, 0), size_given = 1;
        else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc)
            label = argv[++i];
        else if (strcmp(argv[i], "--owners") == 0 && i + 1 < argc)
            load_owners(argv[++i]);
        else if (strcmp(argv[i], "--snapshot") == 0 && i + 1 < argc)
            snapname = argv[++i];
        else if (strcmp(argv[i], "--random-seed") == 0)
            random_seed = 1;
        else if (strcmp(argv[i], "--keep-owners") == 0)
            keep_owners = 1;
        else if (strcmp(argv[i], "--one-file-system") == 0)
            one_fs = 1;
        else if (strcmp(argv[i], "--progress") == 0)
            progress = 1;
        else if (strcmp(argv[i], "--sip") == 0 && i + 1 < argc)
            sipfile = argv[++i];
        else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc)
            sipimage = argv[++i];
        else if (strcmp(argv[i], "--add") == 0 && i + 1 < argc && strchr(argv[i + 1], ':')) {
            if (nadds >= 8) { fprintf(stderr, "mkschfs: at most 8 --add\n"); return 1; }
            adds[nadds++] = argv[++i];
        }
        else if (strcmp(argv[i], "--exclude") == 0 && i + 1 < argc) {
            if (nexcludes >= MAXEXCLUDE) {
                fprintf(stderr, "mkschfs: too many --exclude paths (max %d)\n",
                        MAXEXCLUDE);
                return 1;
            }
            excludes[nexcludes++] = argv[++i];
        }
        else if (strcmp(argv[i], "--hash-bits") == 0 && i + 1 < argc) {
            // Testing only: shrink the name hash so collisions are the norm
            // rather than a once-in-a-lifetime event. schfs_fsck takes the
            // same flag and must be given the same value to read the image.
            int bits = atoi(argv[++i]);
            schfs_hash_mask = bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
        }
        else if (argv[i][0] == '-') {
            fprintf(stderr, "mkschfs: unknown option %s\n", argv[i]);
            return 1;
        } else if (!out)
            out = argv[i];
        else {
            fprintf(stderr, "mkschfs: too many arguments\n");
            return 1;
        }
    }

#ifndef MKSCHFS_SIP
    if (sipfile) { fprintf(stderr, "mkschfs: --sip is not built on this host\n"); return 1; }
#endif
    if (!out || (!sysroot) == (!sipfile)) {
        fprintf(stderr,
            "usage: mkschfs OUT (--sysroot DIR | --sip FILE [--image NAME])\n"
            "               [--size BLOCKS] [--label NAME] [--add HOSTFILE:PATH]...\n"
            "                       [--exclude PATH]... [--snapshot NAME]\n"
            "                       [--random-seed] [--keep-owners]\n"
            "                       [--one-file-system] [--progress]\n"
            "  OUT is an image file, made to --size, or a device, filled\n"
            "  BLOCKS are %d-byte SchFS blocks (default 6000 = %d MB)\n"
            "  --exclude omits a sysroot-relative path and its subtree\n"
            "  --random-seed keys the name hash at random instead of from the\n"
            "      UUID: for a disk people will create files on, not for an\n"
            "      image that must build reproducibly\n",
            SCHFS_BLKSIZE, (int)(6000 * SCHFS_BLKSIZE / (1024 * 1024)));
        return 1;
    }
    if (nblocks <= SCHFS_FIRST_BLOCK) {
        fprintf(stderr, "mkschfs: --size must exceed %d blocks (boot block "
                "plus the uberblock ring)\n", SCHFS_FIRST_BLOCK);
        return 1;
    }

    // A device -- a partition, in an installer -- is written in place, at the
    // size it has unless --size says less: no truncation, no pre-extending.
    struct stat ost;
    int is_dev = stat(out, &ost) == 0 && (S_ISBLK(ost.st_mode) || S_ISCHR(ost.st_mode));
    FILE *f = fopen(out, is_dev ? "r+b" : "w+b");
    if (!f) { perror(out); return 1; }
    out_is_dev = is_dev;
    if (is_dev) {
        uint64_t bytes = 0;
#ifdef BLKGETSIZE64_NR
        ioctl(fileno(f), BLKGETSIZE64_NR, &bytes);
#endif
        if (!bytes && fseeko(f, 0, SEEK_END) == 0)
            bytes = (uint64_t)ftello(f);
        if (!bytes) {
            fprintf(stderr, "mkschfs: %s: cannot tell how large it is\n", out);
            return 1;
        }
        if (!size_given || nblocks > bytes / SCHFS_BLKSIZE)
            nblocks = bytes / SCHFS_BLKSIZE;
        if (nblocks <= SCHFS_FIRST_BLOCK) {
            fprintf(stderr, "mkschfs: %s: too small for a volume\n", out);
            return 1;
        }
    } else
    // Pre-extend so every block is readable. The bump allocator hands out
    // blocks in order, but the tree reads a block back the moment it is
    // written, and a short file would fail that read rather than the write.
    if (ftruncate(fileno(f), (off_t)nblocks * SCHFS_BLKSIZE) != 0) {
        perror("ftruncate");
        return 1;
    }

    IMG.f = f;
    IMG.vol = &VOL;
    IMG.nblocks = nblocks;

    struct schfs_bdev bd;
    memset(&bd, 0, sizeof(bd));      /* optional hooks must read as absent */
    bd.ctx    = &IMG;
    bd.bread  = img_read;
    bd.bwrite = img_write;
    bd.balloc = img_alloc;
    bd.bfree  = img_free;
    bd.balloc_run = img_alloc_run;
    bd.bflush = img_flush;

    if (random_seed) {
        FILE *rnd = fopen("/dev/urandom", "rb");
        if (!rnd || fread(VOL.hash_seed, 1, sizeof(VOL.hash_seed), rnd)
                        != sizeof(VOL.hash_seed)) {
            fprintf(stderr, "mkschfs: cannot read /dev/urandom for --random-seed\n");
            return 1;
        }
        fclose(rnd);
    }
    int r = schfs_vol_format(&VOL, &bd, nblocks, label, &CTX, img_palloc, img_pfree);
    if (r != 0) die("formatting", r);

    // The root directory is an object like any other; nothing points at it
    // except the uberblock's root_objectid.
    struct schfs_inode root;
    struct stat rst;
    int have_rst = sysroot && (lstat(sysroot, &rst) == 0);
    inode_init(&root, have_rst ? &rst : NULL, SCHFS_T_DIR, 0);
    root.mode  = SCHFS_MODE(SCHFS_T_DIR, 0755);
    root.nlink = 2;
    r = schfs_inode_put(&VOL, VOL.root_objectid, &root);
    if (r != 0) die("writing the root inode", r);
    ndirs++;

    // add_entry() builds host paths as "<sysroot>/<name>", so this is where the
    // sysroot-relative part of such a path begins.
#ifdef MKSCHFS_SIP
    if (sipfile)
        add_sip(sipfile, sipimage);
    else
#endif
    {
        sysroot_prefix = strlen(sysroot) + 1;
        { struct stat rs; if (lstat(sysroot, &rs) == 0) root_dev = rs.st_dev; }
        add_tree(VOL.root_objectid, sysroot);
    }

    // Single files placed after the tree, into directories it already has:
    // how the live image carries the installation package it installs.
    for (int k = 0; k < nadds; k++) {
        char host[4096], dest[4096];
        const char *colon = strchr(adds[k], ':');
        snprintf(host, sizeof host, "%.*s", (int)(colon - adds[k]), adds[k]);
        snprintf(dest, sizeof dest, "%s%s", colon[1] == '/' ? "" : "/", colon + 1);
        char *slash = strrchr(dest, '/');
        *slash = 0;
        struct schfs_cursor c;
        schfs_cursor_init(&c, &VOL.tree, CURBLK);
        uint64_t dir = dest[0] ? schfs_path_lookup(&VOL, &c, dest) : VOL.root_objectid;
        struct stat ast;
        if (!dir || lstat(host, &ast) != 0 || !S_ISREG(ast.st_mode)) {
            fprintf(stderr, "mkschfs: --add %s: no such file, or %s is not in the image\n", adds[k], dest);
            return 1;
        }
        cur_rel = NULL;
        add_file(dir, host, slash + 1, &ast);
    }

    // Publish. Everything above this line is invisible to a reader; if the tool
    // died half way through, the image would simply have no valid uberblock and
    // be rejected as "not a SchFS volume" rather than mounted half-built.
    r = schfs_vol_commit(&VOL);
    if (r != 0) die("committing the uberblock", r);

    // A snapshot of the finished tree, if one was asked for. After the commit
    // above, because a snapshot names a *committed* root -- taking it before
    // would record a root that only exists in memory.
    if (snapname) {
        unsigned n = (unsigned)strlen(snapname);
        r = schfs_snap_create(&VOL, 1, snapname, n);
        if (r != 0) die("creating the snapshot", r);
        r = schfs_vol_commit(&VOL);
        if (r != 0) die("committing the snapshot", r);
    }

    if (cache_writeback(&IMG) != 0 || fflush(f) != 0 || fclose(f) != 0) { perror(out); return 1; }

    uint64_t used = nblocks - VOL.free_blocks - SCHFS_FIRST_BLOCK;
    printf("mkschfs: %s\n", out);
    printf("  %ld dirs, %ld files, %ld hard links, %ld symlinks, %ld devices\n",
           ndirs, nfiles, nlinks, nsymlinks, ndevs);
    printf("  %lld bytes of data written, %lld bytes saved by dedup (%ld files sharing blocks)\n",
           nbytes, ndeduped, nshared);
    printf("  %llu of %llu blocks used (%llu KB of %llu KB), generation %llu\n",
           (unsigned long long)used, (unsigned long long)nblocks,
           (unsigned long long)used * SCHFS_BLKSIZE / 1024,
           (unsigned long long)nblocks * SCHFS_BLKSIZE / 1024,
           (unsigned long long)VOL.generation);
    return 0;
}
