// SPDX-License-Identifier: GPL-2.0-or-later
//
// Reading .sip files (docs/architecture/sip.md). One library for every reader:
// the sip tool, mkschfs --sip, and the installer, which only looks at the
// header and the image table and so builds with SIP_NO_ZSTD.

#ifndef LIB_SIP_H
#define LIB_SIP_H

#include <stddef.h>
#include <stdint.h>
#include "schos/sip.h"

struct sip_sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   n;
};

void sip_sha256_init(struct sip_sha256 *c);
void sip_sha256_update(struct sip_sha256 *c, const void *data, size_t n);
void sip_sha256_final(struct sip_sha256 *c, uint8_t out[32]);
void sip_sha256(const void *data, size_t n, uint8_t out[32]);

struct sip {
    int                fd;
    struct sip_header  h;
    struct sip_image  *images;
    struct sip_blob   *blobs;
    char               err[256];
};

// Open and check a package: the header's hash, the tables' hashes, that every
// table and blob lies inside the file. 0, or -1 with s->err saying why.
int  sip_open(struct sip *s, const char *path);
void sip_close(struct sip *s);

// The image named `name` (case-insensitive), the first if `name` is NULL or
// empty; -1 if there is none.
int  sip_image_find(const struct sip *s, const char *name);

// An image's index, decompressed and checked against its hash. The caller
// frees *buf. 0 or -1.
int  sip_index_load(struct sip *s, int image, uint8_t **buf, size_t *len);

// The entry at *off in an index, advancing *off; NULL at the end or if the
// record is malformed (then s->err is set when s is not NULL).
const struct sip_entry *sip_entry_next(struct sip *s, const uint8_t *buf, size_t len, size_t *off);
static inline const char *sip_entry_path(const struct sip_entry *e) { return (const char *)(e + 1); }
static inline const char *sip_entry_target(const struct sip_entry *e) { return sip_entry_path(e) + e->pathlen; }

// Stream a blob's content to `sink` in pieces, checking its size and SHA-256
// as it goes. The sink returns 0 to go on. 0, or -1 with s->err set.
int  sip_blob_read(struct sip *s, uint64_t blob, int (*sink)(void *ctx, const void *p, size_t n), void *ctx);

void sip_hex(const uint8_t *p, int n, char *out);       // 2n chars and a NUL

#endif
