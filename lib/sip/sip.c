// SPDX-License-Identifier: GPL-2.0-or-later
//
// Reading .sip files. See sip.h and docs/architecture/sip.md.
//
// Nothing here trusts the file: every offset and length is checked against
// the file's size before it is used, every table against its hash, and every
// blob's content against its SHA-256 as it streams out. A damaged package is
// an error with a reason, never a crash or a silently wrong file.

#define _FILE_OFFSET_BITS 64
#include "sip.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SIP_NO_ZSTD
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#endif

static int
sip_fail(struct sip *s, const char *fmt, ...)
{
    if (!s)
        return -1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->err, sizeof s->err, fmt, ap);
    va_end(ap);
    return -1;
}

static int
sip_rd(struct sip *s, void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(s->fd, (char *)buf + done, n - done, (off_t)(off + done));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return sip_fail(s, "read failed at offset %llu: %s", (unsigned long long)(off + done),
                        r < 0 ? strerror(errno) : "end of file");
        done += (size_t)r;
    }
    return 0;
}

// [off, off+n) inside the file, without overflowing.
static int
sip_inside(const struct sip *s, uint64_t off, uint64_t n)
{
    return off <= s->h.file_size && n <= s->h.file_size - off;
}

void
sip_hex(const uint8_t *p, int n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        out[2 * i] = hx[p[i] >> 4];
        out[2 * i + 1] = hx[p[i] & 15];
    }
    out[2 * n] = 0;
}

int
sip_open(struct sip *s, const char *path)
{
    memset(s, 0, sizeof *s);
    s->fd = open(path, O_RDONLY);
    if (s->fd < 0)
        return sip_fail(s, "%s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(s->fd, &st) != 0)
        return sip_fail(s, "%s: %s", path, strerror(errno));

    if (sip_rd(s, &s->h, sizeof s->h, 0))
        return sip_fail(s, "%s: too short to be a .sip", path);
    if (memcmp(s->h.magic, SIP_MAGIC, 8))
        return sip_fail(s, "%s: not a .sip (no SchOSSIP magic)", path);
    if (s->h.version != SIP_VERSION)
        return sip_fail(s, "%s: .sip version %u; this reads version %u", path, s->h.version, SIP_VERSION);
    uint8_t hash[32];
    sip_sha256(&s->h, SIP_HEADER_HASHED, hash);
    if (memcmp(hash, s->h.header_sha256, 32))
        return sip_fail(s, "%s: the header is damaged (its SHA-256 does not match)", path);
    if (s->h.header_size != SIP_HEADER_SIZE || s->h.image_size != sizeof(struct sip_image) ||
        s->h.blob_size != sizeof(struct sip_blob))
        return sip_fail(s, "%s: unexpected record sizes in the header", path);
    if ((uint64_t)st.st_size < s->h.file_size)
        return sip_fail(s, "%s: truncated: %llu of %llu bytes", path,
                    (unsigned long long)st.st_size, (unsigned long long)s->h.file_size);
    if (s->h.nimages == 0 || s->h.nimages > 64 ||
        !sip_inside(s, s->h.images_off, (uint64_t)s->h.nimages * sizeof(struct sip_image)) ||
        s->h.nblobs > s->h.file_size / sizeof(struct sip_blob) ||
        !sip_inside(s, s->h.blobs_off, s->h.nblobs * sizeof(struct sip_blob)))
        return sip_fail(s, "%s: the header's tables lie outside the file", path);

    size_t ilen = s->h.nimages * sizeof(struct sip_image);
    size_t blen = (size_t)s->h.nblobs * sizeof(struct sip_blob);
    s->images = malloc(ilen);
    s->blobs = malloc(blen ? blen : 1);
    if (!s->images || !s->blobs)
        return sip_fail(s, "out of memory");
    if (sip_rd(s, s->images, ilen, s->h.images_off) || sip_rd(s, s->blobs, blen, s->h.blobs_off))
        return -1;
    sip_sha256(s->images, ilen, hash);
    if (memcmp(hash, s->h.images_sha256, 32))
        return sip_fail(s, "%s: the image table is damaged", path);
    sip_sha256(s->blobs, blen, hash);
    if (memcmp(hash, s->h.blobs_sha256, 32))
        return sip_fail(s, "%s: the blob table is damaged", path);
    for (uint32_t i = 0; i < s->h.nimages; i++) {
        struct sip_image *im = &s->images[i];
        im->name[sizeof im->name - 1] = 0;
        im->description[sizeof im->description - 1] = 0;
        im->version[sizeof im->version - 1] = 0;
        if (!sip_inside(s, im->index_off, im->index_stored) || im->index_size > (1u << 30))
            return sip_fail(s, "%s: image %u's index lies outside the file", path, i);
    }
    for (uint64_t i = 0; i < s->h.nblobs; i++) {
        struct sip_blob *b = &s->blobs[i];
        if (!sip_inside(s, b->off, b->stored) || b->method > SIP_ZSTD ||
            (b->method == SIP_RAW && b->stored != b->size))
            return sip_fail(s, "%s: blob %llu is malformed", path, (unsigned long long)i);
    }
    return 0;
}

void
sip_close(struct sip *s)
{
    if (s->fd >= 0)
        close(s->fd);
    free(s->images);
    free(s->blobs);
    s->fd = -1;
    s->images = NULL;
    s->blobs = NULL;
}

int
sip_image_find(const struct sip *s, const char *name)
{
    if (!name || !*name)
        return s->h.nimages ? 0 : -1;
    for (uint32_t i = 0; i < s->h.nimages; i++)
        if (!strcasecmp(s->images[i].name, name))
            return (int)i;
    return -1;
}

const struct sip_entry *
sip_entry_next(struct sip *s, const uint8_t *buf, size_t len, size_t *off)
{
    if (*off >= len)
        return NULL;
    if (len - *off < SIP_ENTRY_FIXED) {
        sip_fail(s, "an index entry is cut off");
        return NULL;
    }
    const struct sip_entry *e = (const void *)(buf + *off);
    uint64_t need = SIP_ENTRY_FIXED + (uint64_t)e->pathlen + (e->type == SIP_SYMLINK ? e->size : 0);
    if (e->reclen < need || e->reclen % 8 || e->reclen > len - *off ||
        e->type < SIP_DIR || e->type > SIP_FIFO || e->pathlen > 4095) {
        sip_fail(s, "a malformed index entry at offset %zu", *off);
        return NULL;
    }
    // No NUL inside a name, no "." or ".." component, no leading '/': a
    // package must not write outside the directory it is applied to.
    const char *p = sip_entry_path(e);
    for (uint32_t i = 0; i < e->pathlen; i++) {
        int start = i == 0 || p[i - 1] == '/';
        if (p[i] == 0 || (start && p[i] == '/') ||
            (start && p[i] == '.' && (i + 1 == e->pathlen || p[i + 1] == '/' ||
                                      (p[i + 1] == '.' && (i + 2 == e->pathlen || p[i + 2] == '/'))))) {
            sip_fail(s, "an index entry has an unsafe path");
            return NULL;
        }
    }
    *off += e->reclen;
    return e;
}

#ifndef SIP_NO_ZSTD

int
sip_index_load(struct sip *s, int image, uint8_t **buf, size_t *len)
{
    struct sip_image *im = &s->images[image];
    uint8_t *stored = malloc(im->index_stored ? im->index_stored : 1);
    uint8_t *out = malloc(im->index_size ? im->index_size : 1);
    if (!stored || !out) {
        free(stored);
        free(out);
        return sip_fail(s, "out of memory");
    }
    if (sip_rd(s, stored, im->index_stored, im->index_off)) {
        free(stored);
        free(out);
        return -1;
    }
    size_t r = ZSTD_decompress(out, im->index_size, stored, im->index_stored);
    free(stored);
    if (ZSTD_isError(r) || r != im->index_size) {
        free(out);
        return sip_fail(s, "image %s: the index does not decompress", im->name);
    }
    uint8_t hash[32];
    sip_sha256(out, im->index_size, hash);
    if (memcmp(hash, im->index_sha256, 32)) {
        free(out);
        return sip_fail(s, "image %s: the index is damaged", im->name);
    }
    *buf = out;
    *len = im->index_size;
    return 0;
}

int
sip_blob_read(struct sip *s, uint64_t blob, int (*sink)(void *, const void *, size_t), void *ctx)
{
    if (blob >= s->h.nblobs)
        return sip_fail(s, "blob %llu does not exist", (unsigned long long)blob);
    const struct sip_blob *b = &s->blobs[blob];
    enum { CHUNK = 256 * 1024 };
    uint8_t *in = malloc(CHUNK), *out = malloc(CHUNK);
    ZSTD_DStream *z = b->method == SIP_ZSTD ? ZSTD_createDStream() : NULL;
    struct sip_sha256 h;
    uint64_t pos = 0, produced = 0;
    int r = 0;

    sip_sha256_init(&h);
    if (!in || !out || (b->method == SIP_ZSTD && !z)) {
        r = sip_fail(s, "out of memory");
        goto out;
    }
    if (z)
        ZSTD_initDStream(z);
    while (pos < b->stored && !r) {
        size_t n = b->stored - pos > CHUNK ? CHUNK : (size_t)(b->stored - pos);
        if (sip_rd(s, in, n, b->off + pos)) {
            r = -1;
            break;
        }
        pos += n;
        if (!z) {
            sip_sha256_update(&h, in, n);
            produced += n;
            if (sink(ctx, in, n))
                r = sip_fail(s, "writing the content of blob %llu failed", (unsigned long long)blob);
            continue;
        }
        ZSTD_inBuffer ib = { in, n, 0 };
        while (ib.pos < ib.size && !r) {
            ZSTD_outBuffer ob = { out, CHUNK, 0 };
            size_t zr = ZSTD_decompressStream(z, &ob, &ib);
            if (ZSTD_isError(zr)) {
                r = sip_fail(s, "blob %llu does not decompress: %s", (unsigned long long)blob,
                         ZSTD_getErrorName(zr));
                break;
            }
            if (ob.pos) {
                produced += ob.pos;
                if (produced > b->size) {
                    r = sip_fail(s, "blob %llu is longer than it says", (unsigned long long)blob);
                    break;
                }
                sip_sha256_update(&h, out, ob.pos);
                if (sink(ctx, out, ob.pos))
                    r = sip_fail(s, "writing the content of blob %llu failed", (unsigned long long)blob);
            }
        }
    }
    // A zstd frame can end with output still inside the decoder.
    while (z && !r) {
        ZSTD_inBuffer ib = { in, 0, 0 };
        ZSTD_outBuffer ob = { out, CHUNK, 0 };
        size_t zr = ZSTD_decompressStream(z, &ob, &ib);
        if (ZSTD_isError(zr)) {
            r = sip_fail(s, "blob %llu does not decompress", (unsigned long long)blob);
            break;
        }
        if (!ob.pos)
            break;
        produced += ob.pos;
        sip_sha256_update(&h, out, ob.pos);
        if (produced > b->size || sink(ctx, out, ob.pos))
            r = sip_fail(s, "blob %llu is longer than it says", (unsigned long long)blob);
    }
    if (!r && produced != b->size)
        r = sip_fail(s, "blob %llu is %llu bytes, not %llu", (unsigned long long)blob,
                 (unsigned long long)produced, (unsigned long long)b->size);
    if (!r) {
        uint8_t got[32];
        sip_sha256_final(&h, got);
        if (memcmp(got, b->sha256, 32))
            r = sip_fail(s, "blob %llu is damaged: its SHA-256 does not match", (unsigned long long)blob);
    }
out:
    if (z)
        ZSTD_freeDStream(z);
    free(in);
    free(out);
    return r;
}

#endif
