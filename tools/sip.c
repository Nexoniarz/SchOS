// SPDX-License-Identifier: GPL-2.0-or-later
//
// sip -- make and read SchOS Installation Packages (docs/architecture/sip.md).
//
//   sip create OUT [--level N] [--threads N]
//              --image NAME DIR [--description TEXT] [--version V]
//                    [--owners FILE] [--keep-owners] [--exclude PATH]...
//              [--image NAME DIR ...]
//   sip info    FILE
//   sip list    FILE [--image NAME]
//   sip verify  FILE
//   sip extract FILE DIR [--image NAME]
//
// The same source builds for the build machine and for SchOS (/bin/sip). On
// SchOS, `sip create` captures a running system the way WIM's capture does.
//
// create walks each tree once, hashing every file; identical content -- in one
// image or across several -- becomes one blob. The blobs are then compressed on
// every core and written in order. Owners are root's unless --owners says
// otherwise (the same rules file mkschfs reads) or --keep-owners keeps the
// tree's own. Times are the files' mtimes. The output depends only on the
// trees: the UUID is derived from the indexes and the creation time is the
// newest mtime, so the same tree gives the same bytes.

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "zstd.h"
#include "../lib/sip/sip.h"

static void
die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "sip: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *
xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        die("out of memory");
    return p;
}

static void *
xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p)
        die("out of memory");
    return p;
}

static void
human(uint64_t n, char *out, size_t cap)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)n;
    int i = 0;
    while (v >= 1024 && i < 4) {
        v /= 1024;
        i++;
    }
    snprintf(out, cap, i ? "%.1f %s" : "%.0f %s", v, u[i]);
}

/* ======================================================================
 * create
 * ====================================================================== */

struct blob {                  // a distinct content, while packaging
    uint8_t  sha[32];
    uint64_t size;
    char    *path;             // one file holding it, to read it again
    // filled by a compressing thread
    uint8_t *data;
    size_t   stored;
    int      method;
    int      done;
};

static struct blob *blobs;
static uint64_t     nblobs, capblobs;

// sha -> blob, open addressing on the hash's first bytes.
static uint64_t *bhash;
static uint64_t  bhash_cap;

static uint64_t
blob_find_or_add(const uint8_t sha[32], uint64_t size, const char *path, int *added)
{
    if (nblobs * 2 >= bhash_cap) {
        uint64_t nc = bhash_cap ? bhash_cap * 2 : 4096;
        uint64_t *nh = xmalloc(nc * sizeof *nh);
        for (uint64_t i = 0; i < nc; i++)
            nh[i] = UINT64_MAX;
        for (uint64_t b = 0; b < nblobs; b++) {
            uint64_t k;
            memcpy(&k, blobs[b].sha, 8);
            for (uint64_t j = k % nc;; j = (j + 1) % nc)
                if (nh[j] == UINT64_MAX) {
                    nh[j] = b;
                    break;
                }
        }
        free(bhash);
        bhash = nh;
        bhash_cap = nc;
    }
    uint64_t k;
    memcpy(&k, sha, 8);
    for (uint64_t j = k % bhash_cap;; j = (j + 1) % bhash_cap) {
        uint64_t b = bhash[j];
        if (b == UINT64_MAX) {
            if (nblobs == capblobs) {
                capblobs = capblobs ? capblobs * 2 : 1024;
                blobs = xrealloc(blobs, capblobs * sizeof *blobs);
            }
            struct blob *n = &blobs[nblobs];
            memset(n, 0, sizeof *n);
            memcpy(n->sha, sha, 32);
            n->size = size;
            n->path = strdup(path);
            bhash[j] = nblobs;
            *added = 1;
            return nblobs++;
        }
        if (!memcmp(blobs[b].sha, sha, 32) && blobs[b].size == size) {
            *added = 0;
            return b;
        }
    }
}

// The index being built for one image.
struct index {
    uint8_t *buf;
    size_t   len, cap;
    uint64_t n;
    uint64_t data_bytes;
};

static void
emit(struct index *ix, int type, uint32_t mode, uint32_t uid, uint32_t gid,
     const struct stat *st, const char *path, uint64_t size, uint64_t ref, const char *target)
{
    size_t pl = strlen(path), tl = type == SIP_SYMLINK ? (size_t)size : 0;
    size_t rec = (SIP_ENTRY_FIXED + pl + tl + 7) & ~(size_t)7;
    if (rec > 0xFFFF)
        die("%s: the path is too long to package", path);
    if (ix->len + rec > ix->cap) {
        ix->cap = (ix->cap + rec) * 2;
        ix->buf = xrealloc(ix->buf, ix->cap);
    }
    struct sip_entry *e = (void *)(ix->buf + ix->len);
    memset(e, 0, rec);
    e->reclen = (uint16_t)rec;
    e->type = (uint8_t)type;
    e->mode = mode & 07777;
    e->uid = uid;
    e->gid = gid;
    e->mtime = st ? (int64_t)st->st_mtim.tv_sec : 0;
    e->mtime_nsec = st ? (uint32_t)st->st_mtim.tv_nsec : 0;
    e->pathlen = (uint32_t)pl;
    e->size = size;
    e->ref = ref;
    memcpy((char *)(e + 1), path, pl);
    if (tl)
        memcpy((char *)(e + 1) + pl, target, tl);
    ix->len += rec;
    ix->n++;
}

// Owner rules: `path uid gid [mode]`, as mkschfs's --owners.
struct rule { char *path; uint32_t uid, gid; int has_mode; uint32_t mode; };

struct imgspec {
    const char *name, *dir, *description, *version;
    struct rule *rules;
    int nrules, keep_owners;
    const char **excludes;
    int nexcludes;
    struct index ix;
    dev_t dev;
    // hard links: (dev, ino) -> entry number
    struct { dev_t dev; ino_t ino; uint64_t entry; } *links;
    size_t nlinks, caplinks;
};

static int64_t newest;

static void
load_rules(struct imgspec *im, const char *file)
{
    FILE *f = fopen(file, "r");
    char line[1024];
    if (!f)
        die("%s: %s", file, strerror(errno));
    while (fgets(line, sizeof line, f)) {
        char path[900];
        unsigned uid, gid, mode;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        int n = sscanf(line, "%899s %u %u %o", path, &uid, &gid, &mode);
        if (n < 3)
            die("%s: bad line: %s", file, line);
        im->rules = xrealloc(im->rules, (size_t)(im->nrules + 1) * sizeof *im->rules);
        im->rules[im->nrules++] = (struct rule){ strdup(path[0] == '/' ? path + 1 : path),
                                                uid, gid, n == 4, mode };
    }
    fclose(f);
}

static void
owner(const struct imgspec *im, const char *rel, const struct stat *st,
      uint32_t *uid, uint32_t *gid, uint32_t *mode)
{
    *uid = im->keep_owners ? st->st_uid : 0;
    *gid = im->keep_owners ? st->st_gid : 0;
    *mode = st->st_mode & 07777;
    for (int i = 0; i < im->nrules; i++) {
        const char *r = im->rules[i].path;
        size_t n = strlen(r);
        int exact = !strcmp(rel, r);
        if (!exact && !(n == 0 || (!strncmp(rel, r, n) && rel[n] == '/')))
            continue;
        *uid = im->rules[i].uid;
        *gid = im->rules[i].gid;
        if (exact && im->rules[i].has_mode)
            *mode = im->rules[i].mode & 07777;
    }
}

static int
excluded(const struct imgspec *im, const char *rel)
{
    for (int i = 0; i < im->nexcludes; i++) {
        size_t n = strlen(im->excludes[i]);
        if (!strncmp(rel, im->excludes[i], n) && (rel[n] == 0 || rel[n] == '/'))
            return 1;
    }
    return 0;
}

static int
name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void
hash_file(const char *path, uint8_t sha[32])
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        die("%s: %s", path, strerror(errno));
    static uint8_t buf[1 << 20];
    struct sip_sha256 c;
    ssize_t n;
    sip_sha256_init(&c);
    while ((n = read(fd, buf, sizeof buf)) > 0)
        sip_sha256_update(&c, buf, (size_t)n);
    if (n < 0)
        die("%s: %s", path, strerror(errno));
    close(fd);
    sip_sha256_final(&c, sha);
}

// One entry, then (for a directory) everything in it.
static void
walk(struct imgspec *im, const char *host, const char *rel)
{
    struct stat st;
    if (lstat(host, &st) != 0)
        die("%s: %s", host, strerror(errno));
    if (st.st_mtim.tv_sec > newest)
        newest = st.st_mtim.tv_sec;
    uint32_t uid, gid, mode;
    owner(im, rel, &st, &uid, &gid, &mode);

    if (S_ISDIR(st.st_mode)) {
        emit(&im->ix, SIP_DIR, mode, uid, gid, &st, rel, 0, 0, NULL);
        if (*rel && st.st_dev != im->dev)
            return;                      // another filesystem: the directory, empty
        DIR *d = opendir(host);
        if (!d)
            die("%s: %s", host, strerror(errno));
        char **names = NULL;
        size_t n = 0, cap = 0;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                names = xrealloc(names, cap * sizeof *names);
            }
            names[n++] = strdup(de->d_name);
        }
        closedir(d);
        if (n)
            qsort(names, n, sizeof *names, name_cmp);
        for (size_t i = 0; i < n; i++) {
            char *h = xmalloc(strlen(host) + strlen(names[i]) + 2);
            char *r = xmalloc(strlen(rel) + strlen(names[i]) + 2);
            sprintf(h, "%s/%s", strcmp(host, "/") ? host : "", names[i]);
            sprintf(r, "%s%s%s", rel, *rel ? "/" : "", names[i]);
            if (excluded(im, r))
                fprintf(stderr, "sip: excluding %s\n", r);
            else
                walk(im, h, r);
            free(h);
            free(r);
            free(names[i]);
        }
        free(names);
        return;
    }

    // A second name for a file already packaged in this image.
    if (!S_ISDIR(st.st_mode) && st.st_nlink > 1) {
        for (size_t i = 0; i < im->nlinks; i++)
            if (im->links[i].dev == st.st_dev && im->links[i].ino == st.st_ino) {
                emit(&im->ix, SIP_LINK, mode, uid, gid, &st, rel, 0, im->links[i].entry, NULL);
                return;
            }
        if (im->nlinks == im->caplinks) {
            im->caplinks = im->caplinks ? im->caplinks * 2 : 256;
            im->links = xrealloc(im->links, im->caplinks * sizeof *im->links);
        }
        im->links[im->nlinks].dev = st.st_dev;
        im->links[im->nlinks].ino = st.st_ino;
        im->links[im->nlinks].entry = im->ix.n;     // the entry about to be emitted
        im->nlinks++;
    }

    if (S_ISREG(st.st_mode)) {
        uint64_t ref = SIP_NOBLOB;
        if (st.st_size > 0) {
            uint8_t sha[32];
            int added;
            hash_file(host, sha);
            ref = blob_find_or_add(sha, (uint64_t)st.st_size, host, &added);
        }
        emit(&im->ix, SIP_FILE, mode, uid, gid, &st, rel, (uint64_t)st.st_size, ref, NULL);
        im->ix.data_bytes += (uint64_t)st.st_size;
    } else if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(host, target, sizeof target);
        if (n < 0 || n >= (ssize_t)sizeof target)
            die("%s: cannot read the link", host);
        emit(&im->ix, SIP_SYMLINK, 0777, uid, gid, &st, rel, (uint64_t)n, 0, target);
    } else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
        emit(&im->ix, S_ISCHR(st.st_mode) ? SIP_CHR : SIP_BLK, mode, uid, gid, &st, rel, 0,
             (uint64_t)st.st_rdev, NULL);
    } else if (S_ISFIFO(st.st_mode)) {
        emit(&im->ix, SIP_FIFO, mode, uid, gid, &st, rel, 0, 0, NULL);
    } else {
        fprintf(stderr, "sip: skipping %s (a socket)\n", rel);
    }
}

// Compressing threads: each takes the next blob, reads it whole and
// compresses it. The writer takes them in order as they finish.
static int             level = 19;
static uint64_t        next_blob;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cv = PTHREAD_COND_INITIALIZER;
static uint64_t        window_end;          // blobs below this may be worked on
static int             nthreads = 1;

static void *
compressor(void *arg)
{
    (void)arg;
    ZSTD_CCtx *cx = ZSTD_createCCtx();
    if (!cx)
        die("out of memory");
    for (;;) {
        pthread_mutex_lock(&mu);
        while (next_blob < nblobs && next_blob >= window_end)
            pthread_cond_wait(&cv, &mu);
        if (next_blob >= nblobs) {
            pthread_mutex_unlock(&mu);
            break;
        }
        uint64_t b = next_blob++;
        pthread_mutex_unlock(&mu);

        struct blob *bl = &blobs[b];
        uint8_t *raw = xmalloc(bl->size);
        int fd = open(bl->path, O_RDONLY);
        if (fd < 0)
            die("%s: %s", bl->path, strerror(errno));
        uint64_t got = 0;
        while (got < bl->size) {
            ssize_t n = read(fd, raw + got, bl->size - got);
            if (n <= 0)
                die("%s: changed while it was being packaged", bl->path);
            got += (uint64_t)n;
        }
        close(fd);
        uint8_t sha[32];
        sip_sha256(raw, bl->size, sha);
        if (memcmp(sha, bl->sha, 32))
            die("%s: changed while it was being packaged", bl->path);

        size_t bound = ZSTD_compressBound(bl->size);
        uint8_t *z = xmalloc(bound);
        ZSTD_CCtx_reset(cx, ZSTD_reset_session_and_parameters);
        ZSTD_CCtx_setParameter(cx, ZSTD_c_compressionLevel, level);
        ZSTD_CCtx_setParameter(cx, ZSTD_c_contentSizeFlag, 1);
        // One large file would otherwise hold the whole package up on a
        // single core (a 100 MB libLLVM at -19 is most of a minute).
        // Ignored where zstd was built without ZSTD_MULTITHREAD.
        if (bl->size > (16u << 20))
            ZSTD_CCtx_setParameter(cx, ZSTD_c_nbWorkers, nthreads);
        size_t zn = ZSTD_compress2(cx, z, bound, raw, bl->size);
        if (ZSTD_isError(zn))
            die("compressing %s: %s", bl->path, ZSTD_getErrorName(zn));

        pthread_mutex_lock(&mu);
        if (zn < bl->size) {
            bl->data = xrealloc(z, zn);
            bl->stored = zn;
            bl->method = SIP_ZSTD;
            free(raw);
        } else {
            bl->data = raw;
            bl->stored = bl->size;
            bl->method = SIP_RAW;
            free(z);
        }
        bl->done = 1;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    ZSTD_freeCCtx(cx);
    return NULL;
}

static void
wr(FILE *f, const void *p, size_t n, const char *out)
{
    if (n && fwrite(p, 1, n, f) != n)
        die("%s: %s", out, strerror(errno));
}

static int
cmd_create(int argc, char **argv)
{
    const char *out = NULL;
    int threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    struct imgspec *ims = NULL;
    int nims = 0;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        struct imgspec *cur = nims ? &ims[nims - 1] : NULL;
        if (!strcmp(a, "--level") && v) { level = atoi(v); i++; }
        else if (!strcmp(a, "--threads") && v) { threads = atoi(v); i++; }
        else if (!strcmp(a, "--image") && v && i + 2 < argc) {
            ims = xrealloc(ims, (size_t)(nims + 1) * sizeof *ims);
            memset(&ims[nims], 0, sizeof *ims);
            ims[nims].name = v;
            ims[nims].dir = argv[i + 2];
            ims[nims].description = "";
            ims[nims].version = "";
            nims++;
            i += 2;
        }
        else if (!strcmp(a, "--description") && v && cur) { cur->description = v; i++; }
        else if (!strcmp(a, "--version") && v && cur) { cur->version = v; i++; }
        else if (!strcmp(a, "--owners") && v && cur) { load_rules(cur, v); i++; }
        else if (!strcmp(a, "--keep-owners") && cur) cur->keep_owners = 1;
        else if (!strcmp(a, "--exclude") && v && cur) {
            cur->excludes = xrealloc(cur->excludes, (size_t)(cur->nexcludes + 1) * sizeof(char *));
            cur->excludes[cur->nexcludes++] = v[0] == '/' ? v + 1 : v;
            i++;
        }
        else if (a[0] != '-' && !out) out = a;
        else die("create: unexpected %s (sip with no arguments prints the usage)", a);
    }
    if (!out || !nims)
        die("create: needs OUT and at least one --image NAME DIR");
    if (threads < 1)
        threads = 1;
    nthreads = threads;
    if (level < 1 || level > 22)
        die("--level is 1 to 22");

    // 1. Walk every tree, hashing. The blob store is shared by all images.
    for (int i = 0; i < nims; i++) {
        struct imgspec *im = &ims[i];
        if (strlen(im->name) >= 32 || strlen(im->description) >= 96 || strlen(im->version) >= 32)
            die("image %s: name under 32, description under 96, version under 32 characters", im->name);
        struct stat st;
        if (stat(im->dir, &st) != 0 || !S_ISDIR(st.st_mode))
            die("%s: not a directory", im->dir);
        im->dev = st.st_dev;
        walk(im, im->dir, "");
    }

    // 2. Compress the blobs on every core, writing them in order as they come.
    FILE *f = fopen(out, "wb");
    if (!f)
        die("%s: %s", out, strerror(errno));
    static uint8_t zero[SIP_HEADER_SIZE];
    wr(f, zero, sizeof zero, out);
    uint64_t pos = SIP_HEADER_SIZE;
    struct sip_blob *table = xmalloc(nblobs * sizeof *table);
    pthread_t *th = xmalloc((size_t)threads * sizeof *th);
    window_end = (uint64_t)threads * 4;     // bounds memory: only so far ahead
    for (int t = 0; t < threads; t++)
        pthread_create(&th[t], NULL, compressor, NULL);
    uint64_t raw_total = 0, stored_total = 0;
    for (uint64_t b = 0; b < nblobs; b++) {
        pthread_mutex_lock(&mu);
        while (!blobs[b].done)
            pthread_cond_wait(&cv, &mu);
        pthread_mutex_unlock(&mu);
        struct blob *bl = &blobs[b];
        wr(f, bl->data, bl->stored, out);
        memset(&table[b], 0, sizeof table[b]);
        memcpy(table[b].sha256, bl->sha, 32);
        table[b].off = pos;
        table[b].stored = bl->stored;
        table[b].size = bl->size;
        table[b].method = (uint32_t)bl->method;
        pos += bl->stored;
        raw_total += bl->size;
        stored_total += bl->stored;
        free(bl->data);
        bl->data = NULL;
        pthread_mutex_lock(&mu);
        window_end = b + 1 + (uint64_t)threads * 4;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    for (int t = 0; t < threads; t++)
        pthread_join(th[t], NULL);

    // 3. The blob table, the indexes, the image table, then the header.
    struct sip_header h;
    memset(&h, 0, sizeof h);
    h.blobs_off = pos;
    h.nblobs = nblobs;
    wr(f, table, nblobs * sizeof *table, out);
    sip_sha256(table, nblobs * sizeof *table, h.blobs_sha256);
    pos += nblobs * sizeof *table;

    struct sip_image *it = xmalloc((size_t)nims * sizeof *it);
    struct sip_sha256 uu;
    sip_sha256_init(&uu);
    for (int i = 0; i < nims; i++) {
        struct imgspec *im = &ims[i];
        struct sip_image *e = &it[i];
        memset(e, 0, sizeof *e);
        snprintf(e->name, sizeof e->name, "%s", im->name);
        snprintf(e->description, sizeof e->description, "%s", im->description);
        snprintf(e->version, sizeof e->version, "%s", im->version);
        size_t bound = ZSTD_compressBound(im->ix.len);
        uint8_t *z = xmalloc(bound);
        size_t zn = ZSTD_compress(z, bound, im->ix.buf, im->ix.len, level);
        if (ZSTD_isError(zn))
            die("compressing an index: %s", ZSTD_getErrorName(zn));
        e->index_off = pos;
        e->index_stored = zn;
        e->index_size = im->ix.len;
        e->nentries = im->ix.n;
        e->data_bytes = im->ix.data_bytes;
        sip_sha256(im->ix.buf, im->ix.len, e->index_sha256);
        sip_sha256_update(&uu, e->index_sha256, 32);
        wr(f, z, zn, out);
        pos += zn;
        free(z);
    }
    h.images_off = pos;
    h.nimages = (uint32_t)nims;
    wr(f, it, (size_t)nims * sizeof *it, out);
    sip_sha256(it, (size_t)nims * sizeof *it, h.images_sha256);
    pos += (uint64_t)nims * sizeof *it;

    memcpy(h.magic, SIP_MAGIC, 8);
    h.version = SIP_VERSION;
    h.header_size = SIP_HEADER_SIZE;
    h.image_size = sizeof(struct sip_image);
    h.blob_size = sizeof(struct sip_blob);
    h.created = (uint64_t)newest;
    h.file_size = pos;
    uint8_t u[32];
    sip_sha256_final(&uu, u);
    memcpy(h.uuid, u, 16);
    h.uuid[6] = (h.uuid[6] & 0x0F) | 0x50;           // a name-based UUID
    h.uuid[8] = (h.uuid[8] & 0x3F) | 0x80;
    sip_sha256(&h, SIP_HEADER_HASHED, h.header_sha256);
    if (fseeko(f, 0, SEEK_SET) != 0)
        die("%s: %s", out, strerror(errno));
    wr(f, &h, sizeof h, out);
    if (fflush(f) != 0 || fsync(fileno(f)) != 0 || fclose(f) != 0)
        die("%s: %s", out, strerror(errno));

    char a[32], b[32], c[32];
    human(raw_total, a, sizeof a);
    human(stored_total, b, sizeof b);
    human(pos, c, sizeof c);
    printf("sip: %s, %s\n", out, c);
    for (int i = 0; i < nims; i++) {
        char d[32];
        human(it[i].data_bytes, d, sizeof d);
        printf("  image %d: %s %s, %llu entries, %s of files\n", i + 1, it[i].name, it[i].version,
               (unsigned long long)it[i].nentries, d);
    }
    printf("  %llu blobs: %s stored as %s (zstd -%d)\n", (unsigned long long)nblobs, a, b, level);
    return 0;
}

/* ======================================================================
 * info, list, verify
 * ====================================================================== */

static void
xopen(struct sip *s, const char *path)
{
    if (sip_open(s, path) != 0)
        die("%s", s->err);
}

static const char *
image_arg(int argc, char **argv)
{
    for (int i = 0; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--image"))
            return argv[i + 1];
    return NULL;
}

static int
cmd_info(int argc, char **argv)
{
    if (argc < 1)
        die("info FILE");
    struct sip s;
    xopen(&s, argv[0]);
    char uuid[33], sz[32], when[64];
    sip_hex(s.h.uuid, 16, uuid);
    human(s.h.file_size, sz, sizeof sz);
    time_t t = (time_t)s.h.created;
    strftime(when, sizeof when, "%Y-%m-%d %H:%M UTC", gmtime(&t));
    uint64_t stored = 0, raw = 0, z = 0;
    for (uint64_t i = 0; i < s.h.nblobs; i++) {
        stored += s.blobs[i].stored;
        raw += s.blobs[i].size;
        z += s.blobs[i].method == SIP_ZSTD;
    }
    printf("%s: SchOS Installation Package, version %u\n", argv[0], s.h.version);
    printf("  size     %s\n  uuid     %.8s-%.4s-%.4s-%.4s-%.12s\n  created  %s\n",
           sz, uuid, uuid + 8, uuid + 12, uuid + 16, uuid + 20, when);
    char a[32], b[32];
    human(raw, a, sizeof a);
    human(stored, b, sizeof b);
    printf("  blobs    %llu (%llu compressed): %s in %s\n", (unsigned long long)s.h.nblobs,
           (unsigned long long)z, a, b);
    for (uint32_t i = 0; i < s.h.nimages; i++) {
        struct sip_image *im = &s.images[i];
        char d[32];
        human(im->data_bytes, d, sizeof d);
        printf("  image %u  %s%s%s\n           %llu entries, %s of files%s%s\n", i + 1, im->name,
               im->version[0] ? " " : "", im->version, (unsigned long long)im->nentries, d,
               im->description[0] ? "\n           " : "", im->description);
    }
    sip_close(&s);
    return 0;
}

static void
mode_string(const struct sip_entry *e, char out[11])
{
    static const char ty[] = "?dfl-cbp";
    out[0] = e->type == SIP_FILE || e->type == SIP_LINK ? '-' : ty[e->type];
    for (int i = 0; i < 9; i++)
        out[1 + i] = e->mode & (0400 >> i) ? "rwxrwxrwx"[i] : '-';
    if (e->mode & 04000) out[3] = out[3] == 'x' ? 's' : 'S';
    if (e->mode & 02000) out[6] = out[6] == 'x' ? 's' : 'S';
    if (e->mode & 01000) out[9] = out[9] == 'x' ? 't' : 'T';
    out[10] = 0;
}

static int
cmd_list(int argc, char **argv)
{
    if (argc < 1)
        die("list FILE [--image NAME]");
    struct sip s;
    xopen(&s, argv[0]);
    int im = sip_image_find(&s, image_arg(argc, argv));
    if (im < 0)
        die("no such image");
    uint8_t *ix;
    size_t len, off = 0;
    if (sip_index_load(&s, im, &ix, &len))
        die("%s", s.err);
    const struct sip_entry *e;
    while ((e = sip_entry_next(&s, ix, len, &off))) {
        char m[11];
        mode_string(e, m);
        printf("%s %5u %5u %10llu /%.*s", m, e->uid, e->gid, (unsigned long long)e->size,
               (int)e->pathlen, sip_entry_path(e));
        if (e->type == SIP_SYMLINK)
            printf(" -> %.*s", (int)e->size, sip_entry_target(e));
        putchar('\n');
    }
    if (off != len)
        die("%s", s.err);
    free(ix);
    sip_close(&s);
    return 0;
}

static int
discard(void *ctx, const void *p, size_t n)
{
    (void)p;
    *(uint64_t *)ctx += n;
    return 0;
}

static int
cmd_verify(int argc, char **argv)
{
    if (argc < 1)
        die("verify FILE");
    struct sip s;
    xopen(&s, argv[0]);
    int bad = 0;
    for (uint32_t i = 0; i < s.h.nimages; i++) {
        uint8_t *ix;
        size_t len, off = 0;
        uint64_t n = 0;
        if (sip_index_load(&s, (int)i, &ix, &len)) {
            printf("  FAIL image %s: %s\n", s.images[i].name, s.err);
            bad++;
            continue;
        }
        const struct sip_entry *e;
        while ((e = sip_entry_next(&s, ix, len, &off))) {
            if ((e->type == SIP_FILE && e->ref != SIP_NOBLOB &&
                 (e->ref >= s.h.nblobs || s.blobs[e->ref].size != e->size)) ||
                (e->type == SIP_LINK && e->ref >= n)) {
                printf("  FAIL image %s: /%.*s refers to something that is not there\n",
                       s.images[i].name, (int)e->pathlen, sip_entry_path(e));
                bad++;
            }
            n++;
        }
        if (off != len || n != s.images[i].nentries) {
            printf("  FAIL image %s: the index is malformed\n", s.images[i].name);
            bad++;
        } else
            printf("  [ok] image %s: %llu entries\n", s.images[i].name, (unsigned long long)n);
        free(ix);
    }
    uint64_t total = 0;
    for (uint64_t b = 0; b < s.h.nblobs; b++) {
        uint64_t got = 0;
        if (sip_blob_read(&s, b, discard, &got)) {
            printf("  FAIL %s\n", s.err);
            bad++;
        }
        total += got;
    }
    char t[32];
    human(total, t, sizeof t);
    printf("  %s %llu blobs, %s, every SHA-256 checked\n", bad ? "    " : "[ok]",
           (unsigned long long)s.h.nblobs, t);
    sip_close(&s);
    if (bad) {
        printf("%s: %d problem(s)\n", argv[0], bad);
        return 1;
    }
    printf("%s: verified\n", argv[0]);
    return 0;
}

/* ======================================================================
 * extract -- onto any filesystem, through ordinary calls
 * ====================================================================== */

static int
to_fd(void *ctx, const void *p, size_t n)
{
    int fd = *(int *)ctx;
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w <= 0)
            return -1;
        c += w;
        n -= (size_t)w;
    }
    return 0;
}

static void
set_meta(const char *path, const struct sip_entry *e, int is_link)
{
    if (geteuid() == 0 && lchown(path, e->uid, e->gid) != 0)
        fprintf(stderr, "sip: %s: chown: %s\n", path, strerror(errno));
    if (!is_link && chmod(path, e->mode) != 0)
        fprintf(stderr, "sip: %s: chmod: %s\n", path, strerror(errno));
    struct timespec ts[2] = { { e->mtime, e->mtime_nsec }, { e->mtime, e->mtime_nsec } };
    utimensat(AT_FDCWD, path, ts, is_link ? AT_SYMLINK_NOFOLLOW : 0);
}

static int
cmd_extract(int argc, char **argv)
{
    if (argc < 2)
        die("extract FILE DIR [--image NAME]");
    struct sip s;
    xopen(&s, argv[0]);
    int im = sip_image_find(&s, image_arg(argc, argv));
    if (im < 0)
        die("no such image");
    uint8_t *ix;
    size_t len, off = 0;
    if (sip_index_load(&s, im, &ix, &len))
        die("%s", s.err);
    const char *dir = argv[1];
    mkdir(dir, 0755);
    char **paths = xmalloc(s.images[im].nentries * sizeof *paths);
    const struct sip_entry **ents = xmalloc(s.images[im].nentries * sizeof *ents);
    uint64_t n = 0;
    const struct sip_entry *e;
    umask(0);
    while ((e = sip_entry_next(&s, ix, len, &off)) && n < s.images[im].nentries) {
        char *p = xmalloc(strlen(dir) + e->pathlen + 2);
        sprintf(p, "%s%s%.*s", dir, e->pathlen ? "/" : "", (int)e->pathlen, sip_entry_path(e));
        paths[n] = p;
        ents[n] = e;
        switch (e->type) {
        case SIP_DIR:
            if (mkdir(p, 0700) != 0 && errno != EEXIST)
                die("%s: %s", p, strerror(errno));
            break;
        case SIP_FILE: {
            int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd < 0)
                die("%s: %s", p, strerror(errno));
            if (e->ref != SIP_NOBLOB && sip_blob_read(&s, e->ref, to_fd, &fd))
                die("%s: %s", p, s.err);
            if (close(fd) != 0)
                die("%s: %s", p, strerror(errno));
            set_meta(p, e, 0);
            break;
        }
        case SIP_SYMLINK: {
            char *t = strndup(sip_entry_target(e), (size_t)e->size);
            unlink(p);
            if (symlink(t, p) != 0)
                die("%s: %s", p, strerror(errno));
            free(t);
            set_meta(p, e, 1);
            break;
        }
        case SIP_LINK:
            if (e->ref >= n)
                die("%s: a hard link to an entry that is not before it", p);
            unlink(p);
            if (link(paths[e->ref], p) != 0)
                die("%s: %s", p, strerror(errno));
            break;
        default: {
            mode_t t = e->type == SIP_CHR ? S_IFCHR : e->type == SIP_BLK ? S_IFBLK : S_IFIFO;
            unlink(p);
            if (mknod(p, t | e->mode, (dev_t)e->ref) != 0)
                fprintf(stderr, "sip: %s: %s\n", p, strerror(errno));
            else
                set_meta(p, e, 0);
        }
        }
        n++;
    }
    if (off != len)
        die("%s", s.err);
    // Directories last and deepest first, so filling one does not move the
    // time just given to it.
    for (uint64_t i = n; i-- > 0;)
        if (ents[i]->type == SIP_DIR)
            set_meta(paths[i], ents[i], 0);
    printf("sip: %llu entries of %s extracted to %s\n", (unsigned long long)n, s.images[im].name, dir);
    return 0;
}

int
main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
            "usage: sip create OUT [--level N] [--threads N]\n"
            "                  --image NAME DIR [--description TEXT] [--version V]\n"
            "                        [--owners FILE] [--keep-owners] [--exclude PATH]...\n"
            "                  [--image NAME DIR ...]\n"
            "       sip info    FILE\n"
            "       sip list    FILE [--image NAME]\n"
            "       sip verify  FILE\n"
            "       sip extract FILE DIR [--image NAME]\n");
        return 2;
    }
    const char *c = argv[1];
    if (!strcmp(c, "create"))  return cmd_create(argc - 2, argv + 2);
    if (!strcmp(c, "info"))    return cmd_info(argc - 2, argv + 2);
    if (!strcmp(c, "list"))    return cmd_list(argc - 2, argv + 2);
    if (!strcmp(c, "verify"))  return cmd_verify(argc - 2, argv + 2);
    if (!strcmp(c, "extract")) return cmd_extract(argc - 2, argv + 2);
    die("no command %s", c);
    return 2;
}
