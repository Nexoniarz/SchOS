// SPDX-License-Identifier: GPL-2.0-or-later
//
// schfs -- manage a mounted SchFS volume.
//
//   schfs info [PATH]                     the volume PATH is on
//   schfs snapshot list [PATH]            its snapshots
//   schfs snapshot create NAME [PATH]     keep the tree as it is now
//   schfs snapshot delete NAME [PATH]     forget one, and free what only it held
//   schfs scrub [PATH]                    read every block back against its checksum
//
// PATH is any file or directory on the volume and defaults to "/". The same
// program runs on SchOS and on Linux: it speaks only the ioctls in
// include/uapi/schfs.h, which SchOS's kernel and SchFS's FUSE driver both
// answer. A snapshot is mounted read-only with `mount -t schfs @NAME DIR` on
// SchOS, or `schfs-fuse -o snapshot=NAME DEV DIR` on Linux.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "uapi/schfs.h"

static const char *prog = "schfs";

static int
usage(void)
{
    fprintf(stderr,
            "usage: schfs info [PATH]\n"
            "       schfs snapshot list [PATH]\n"
            "       schfs snapshot create NAME [PATH]\n"
            "       schfs snapshot delete NAME [PATH]\n"
            "       schfs scrub [-q] [PATH]\n");
    return 2;
}

static int
open_vol(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
        exit(1);
    }
    return fd;
}

static void
fail(const char *what, const char *path)
{
    int e = errno;
    if (e == ENOTTY)
        fprintf(stderr, "%s: %s: not on a SchFS volume\n", prog, path);
    else
        fprintf(stderr, "%s: %s: %s\n", prog, what, strerror(e));
    exit(1);
}

static void
human(unsigned long long blocks, unsigned bs, char *out, size_t cap)
{
    double v = (double)blocks * bs;
    const char *u[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB" };
    int i = 0;
    while (v >= 1024 && i < 5) { v /= 1024; i++; }
    snprintf(out, cap, i ? "%.1f %s" : "%.0f %s", v, u[i]);
}

static int
do_info(const char *path)
{
    int fd = open_vol(path);
    struct schfs_ioc_info in;
    memset(&in, 0, sizeof in);
    if (ioctl(fd, SCHFS_IOC_INFO, &in) != 0)
        fail("info", path);
    char tot[32], fr[32], res[32];
    human(in.total_blocks, in.blocksize, tot, sizeof tot);
    human(in.free_blocks, in.blocksize, fr, sizeof fr);
    human(in.reserve_blocks, in.blocksize, res, sizeof res);
    printf("label        %.32s\n", in.label);
    printf("uuid         ");
    for (int i = 0; i < 16; i++)
        printf("%02x%s", in.uuid[i], (i == 3 || i == 5 || i == 7 || i == 9) ? "-" : "");
    printf("\n");
    printf("size         %s (%llu blocks of %u bytes)\n", tot,
           (unsigned long long)in.total_blocks, in.blocksize);
    printf("free         %s, of which %s is kept for metadata\n", fr, res);
    printf("generation   %llu\n", (unsigned long long)in.generation);
    printf("snapshots    %u\n", in.snapshots);
    printf("mounted      %s\n", in.readonly ? "read-only" : "read-write");
    if (in.recovered)
        printf("recovered    %u newer transaction group(s) were unreadable at mount\n",
               in.recovered);
    close(fd);
    return 0;
}

static int
do_list(const char *path)
{
    int fd = open_vol(path);
    struct schfs_ioc_snaplist *l = calloc(1, sizeof *l);
    int n = 0;
    for (;;) {
        if (ioctl(fd, SCHFS_IOC_SNAP_LIST, l) != 0)
            fail("snapshot list", path);
        for (unsigned i = 0; i < l->count; i++) {
            if (n++ == 0)
                printf("%-6s  %-12s  %s\n", "ID", "GENERATION", "NAME");
            printf("%-6llu  %-12llu  %s\n", (unsigned long long)l->snap[i].id,
                   (unsigned long long)l->snap[i].created, l->snap[i].name);
        }
        if (!l->more || l->count == 0)
            break;
        l->after = l->snap[l->count - 1].id;
    }
    if (n == 0)
        printf("no snapshots\n");
    free(l);
    close(fd);
    return 0;
}

static int
do_snap(int create, const char *name, const char *path)
{
    if (strlen(name) >= SCHFS_SNAPNAME_MAX || !name[0] || strchr(name, '/')) {
        fprintf(stderr, "%s: a snapshot name is 1 to %d bytes and holds no '/'\n",
                prog, SCHFS_SNAPNAME_MAX - 1);
        return 1;
    }
    int fd = open_vol(path);
    struct schfs_ioc_snap s;
    memset(&s, 0, sizeof s);
    strcpy(s.name, name);
    if (ioctl(fd, create ? SCHFS_IOC_SNAP_CREATE : SCHFS_IOC_SNAP_DELETE, &s) != 0) {
        int e = errno;
        if (e == EEXIST)
            fprintf(stderr, "%s: a snapshot named '%s' exists already\n", prog, name);
        else if (e == ENOENT)
            fprintf(stderr, "%s: no snapshot named '%s'\n", prog, name);
        else if (e == EBUSY)
            fprintf(stderr, "%s: '%s' is mounted; unmount it first\n", prog, name);
        else if (e == ENOSPC)
            fprintf(stderr, "%s: no room for another snapshot\n", prog);
        else {
            errno = e;
            fail(create ? "snapshot create" : "snapshot delete", path);
        }
        return 1;
    }
    if (create)
        printf("snapshot '%s' taken (id %llu, generation %llu)\n", name,
               (unsigned long long)s.id, (unsigned long long)s.created);
    else
        printf("snapshot '%s' deleted\n", name);
    close(fd);
    return 0;
}

static int
do_scrub(const char *path, int quiet)
{
    int fd = open_vol(path);
    struct schfs_ioc_scrub *s = calloc(1, sizeof *s);
    int tty = !quiet && isatty(2);
    unsigned long step = 0;
    do {
        if (ioctl(fd, SCHFS_IOC_SCRUB, s) != 0)
            fail("scrub", path);
        if (tty && (++step % 16) == 0)
            fprintf(stderr, "\r  %llu nodes, %llu data blocks...",
                    (unsigned long long)s->nodes, (unsigned long long)s->data_blocks);
    } while (s->phase != SCHFS_SCRUB_DONE);
    if (tty)
        fprintf(stderr, "\r%60s\r", "");

    printf("scrubbed %llu tree%s: %llu nodes, %llu records, %llu data blocks\n",
           (unsigned long long)s->trees, s->trees == 1 ? "" : "s",
           (unsigned long long)s->nodes, (unsigned long long)s->items,
           (unsigned long long)s->data_blocks);
    if (!s->bad_nodes && !s->bad_data) {
        printf("no errors\n");
        free(s);
        close(fd);
        return 0;
    }
    printf("%llu damaged node%s, %llu damaged data block%s\n",
           (unsigned long long)s->bad_nodes, s->bad_nodes == 1 ? "" : "s",
           (unsigned long long)s->bad_data, s->bad_data == 1 ? "" : "s");
    for (unsigned i = 0; i < s->nbad; i++) {
        const char *in = s->bad[i].snap_id ? "snapshot" : "live tree";
        if (s->bad[i].what == SCHFS_SCRUB_BAD_NODE)
            printf("  block %llu: metadata node (%s%s%llu); what is below it was not checked\n",
                   (unsigned long long)s->bad[i].block, in,
                   s->bad[i].snap_id ? " " : "",
                   s->bad[i].snap_id ? (unsigned long long)s->bad[i].snap_id : 0ULL);
        else if (s->bad[i].ino)
            printf("  block %llu: data of object %llu at byte %llu\n",
                   (unsigned long long)s->bad[i].block,
                   (unsigned long long)s->bad[i].ino,
                   (unsigned long long)s->bad[i].offset);
        else
            printf("  block %llu: data held only by a snapshot\n",
                   (unsigned long long)s->bad[i].block);
    }
    if (s->bad_nodes + s->bad_data > s->nbad)
        printf("  (and %llu more)\n",
               (unsigned long long)(s->bad_nodes + s->bad_data - s->nbad));
    printf("find a damaged object's names with: find PATH -inum ID\n");
    free(s);
    close(fd);
    return 1;
}

int
main(int argc, char **argv)
{
    if (argc < 2)
        return usage();
    const char *cmd = argv[1];
    if (!strcmp(cmd, "info"))
        return argc <= 3 ? do_info(argc == 3 ? argv[2] : "/") : usage();
    if (!strcmp(cmd, "scrub")) {
        int quiet = 0, i = 2;
        if (i < argc && !strcmp(argv[i], "-q")) { quiet = 1; i++; }
        return argc <= i + 1 ? do_scrub(i < argc ? argv[i] : "/", quiet) : usage();
    }
    if (!strcmp(cmd, "snapshot") || !strcmp(cmd, "snap")) {
        if (argc < 3)
            return usage();
        const char *sub = argv[2];
        if (!strcmp(sub, "list") || !strcmp(sub, "ls"))
            return argc <= 4 ? do_list(argc == 4 ? argv[3] : "/") : usage();
        if ((!strcmp(sub, "create") || !strcmp(sub, "delete")) && argc >= 4 && argc <= 5)
            return do_snap(sub[0] == 'c', argv[3], argc == 5 ? argv[4] : "/");
        return usage();
    }
    if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
        usage();
        return 0;
    }
    return usage();
}
