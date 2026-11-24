// SPDX-License-Identifier: GPL-2.0-or-later
//
// mkfs.schfs -- an empty SchFS volume on a device or an image file.
//
//   mkfs.schfs [-L LABEL] [-s BLOCKS] DEVICE
//
// The whole device unless -s says otherwise. The name hash is keyed at random
// from /dev/urandom: this is a volume people will create files on, not an
// image that has to build byte-identically (that is SchOS's mkschfs).

#define _GNU_SOURCE
#define SCHFS_HOSTED 1
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include "../../lib/schfs/btree.c"
#include "../../lib/schfs/space.c"
#include "../../lib/schfs/vol.c"
#include "../../lib/schfs/obj.c"
#include "../../lib/schfs/objw.c"
#include "../../lib/schfs/attr.c"

static struct schfs_vol VOL;
static char A[SCHFS_BLKSIZE], B[SCHFS_BLKSIZE], C[SCHFS_BLKSIZE];
static struct schfs_ctx CTX = { A, B, C };
static int FD;
static uint64_t NBLOCKS;

static int rd(void *c, uint64_t b, void *buf)
{ (void)c; return b < NBLOCKS && pread(FD, buf, SCHFS_BLKSIZE, (off_t)b * SCHFS_BLKSIZE) == SCHFS_BLKSIZE ? 0 : -1; }
static int wr(void *c, uint64_t b, const void *buf)
{ (void)c; return b < NBLOCKS && pwrite(FD, buf, SCHFS_BLKSIZE, (off_t)b * SCHFS_BLKSIZE) == SCHFS_BLKSIZE ? 0 : -1; }
static int fl(void *c) { (void)c; return fdatasync(FD) == 0 ? 0 : -1; }
static uint64_t al(void *c) { (void)c; return schfs_vol_alloc(&VOL); }
static uint64_t alr(void *c, uint64_t n) { (void)c; return schfs_vol_alloc_run(&VOL, n); }
static void fr(void *c, uint64_t b, uint64_t g) { (void)c; schfs_vol_free(&VOL, b, g); }
static void *pa(void) { return calloc(1, SCHFS_BLKSIZE); }

int
main(int argc, char **argv)
{
    const char *label = "schfs", *dev = NULL;
    uint64_t want = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-L") && i + 1 < argc) label = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) want = strtoull(argv[++i], 0, 0);
        else if (!dev) dev = argv[i];
        else { fprintf(stderr, "mkfs.schfs: too many arguments\n"); return 1; }
    }
    if (!dev) {
        fprintf(stderr, "usage: mkfs.schfs [-L LABEL] [-s BLOCKS] DEVICE\n");
        return 1;
    }
    // An image file is made if it is not there yet; a device must exist.
    // A block device is opened exclusively, as the driver opens it: a
    // mounted volume is refused, and one whose daemon is still writing its
    // last commit after umount returned is waited for (up to a minute) rather
    // than formatted underneath it -- which left a fresh volume whose newest
    // uberblock was the old daemon's, naming a tree mkfs had just overwritten
    // (xfstests generic/366 formats straight after every unmount).
    struct stat dst;
    int excl = stat(dev, &dst) == 0 && S_ISBLK(dst.st_mode) ? O_EXCL : 0;
    for (int tries = 0; ; tries++) {
        FD = open(dev, O_RDWR | excl | (want ? O_CREAT : 0), 0644);
        if (FD >= 0 || errno != EBUSY || tries >= 600)
            break;
        usleep(100000);
    }
    if (FD < 0 && errno == EBUSY) {
        fprintf(stderr, "mkfs.schfs: %s is in use (mounted?)\n", dev);
        return 1;
    }
    if (FD < 0) { perror(dev); return 1; }
    struct stat st;
    fstat(FD, &st);
    uint64_t bytes = (uint64_t)st.st_size;
    if (S_ISBLK(st.st_mode))
        ioctl(FD, BLKGETSIZE64, &bytes);
    NBLOCKS = want ? want : bytes / SCHFS_BLKSIZE;
    if (want && want * SCHFS_BLKSIZE > bytes && !S_ISBLK(st.st_mode) &&
        ftruncate(FD, (off_t)(want * SCHFS_BLKSIZE)) != 0) {
        perror("ftruncate");
        return 1;
    }

    FILE *rnd = fopen("/dev/urandom", "rb");
    if (!rnd || fread(VOL.hash_seed, 1, 16, rnd) != 16) {
        fprintf(stderr, "mkfs.schfs: cannot read /dev/urandom\n");
        return 1;
    }
    fclose(rnd);

    struct schfs_bdev bd;
    memset(&bd, 0, sizeof bd);
    bd.bread = rd; bd.bwrite = wr; bd.bflush = fl;
    bd.balloc = al; bd.balloc_run = alr; bd.bfree = fr;
    int r = schfs_vol_format(&VOL, &bd, NBLOCKS, label, &CTX, pa, free);
    if (r) { fprintf(stderr, "mkfs.schfs: format failed (%d)\n", r); return 1; }

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct schfs_inode root;
    memset(&root, 0, sizeof root);
    root.mode  = SCHFS_MODE(SCHFS_T_DIR, 0755);
    root.nlink = 2;
    root.uid   = getuid();
    root.gid   = getgid();
    root.atime.sec = root.mtime.sec = root.ctime.sec = root.btime.sec = now.tv_sec;
    root.atime.nsec = root.mtime.nsec = root.ctime.nsec = root.btime.nsec = (uint32_t)now.tv_nsec;
    if (schfs_inode_put(&VOL, VOL.root_objectid, &root) || schfs_vol_commit(&VOL)) {
        fprintf(stderr, "mkfs.schfs: writing the root directory failed\n");
        return 1;
    }
    printf("mkfs.schfs: %s: %llu blocks (%llu MiB), label '%s'\n", dev,
           (unsigned long long)NBLOCKS,
           (unsigned long long)(NBLOCKS * SCHFS_BLKSIZE >> 20), label);
    close(FD);
    return 0;
}
