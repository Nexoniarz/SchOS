// SPDX-License-Identifier: GPL-2.0-or-later
//
// .sip -- the SchOS Installation Package. The specification is
// docs/architecture/sip.md; this header is its on-disk half, shared by every
// reader and writer (lib/sip, tools/sip.c, tools/mkschfs.c, cmd/schinst).
//
// One file, laid out as:
//
//     0            struct sip_header             512 bytes
//     512          blob data                     each blob a zstd frame, or raw
//     blobs_off    struct sip_blob[nblobs]       the blob table
//     images_off   struct sip_image[nimages]     the image table
//     index_off    one zstd frame per image      that image's entries
//
// File-based, not block-based: an image is a list of entries (paths, owners,
// modes, times) whose contents are blobs in a store every image shares, named
// by the SHA-256 of what they hold. Identical files are stored once, in one
// image or across several. All integers are little-endian.

#ifndef SCHOS_SIP_H
#define SCHOS_SIP_H

#include <stdint.h>

#define SIP_MAGIC        "SchOSSIP"
#define SIP_VERSION      1
#define SIP_HEADER_SIZE  512

// Hashed: bytes [0, SIP_HEADER_HASHED) of the header; the SHA-256 is the
// last 32 bytes.
#define SIP_HEADER_HASHED (SIP_HEADER_SIZE - 32)

struct sip_header {
    char     magic[8];            // "SchOSSIP"
    uint32_t version;             // SIP_VERSION
    uint32_t header_size;         // SIP_HEADER_SIZE
    uint8_t  uuid[16];            // derived from the image indexes: reproducible
    uint64_t created;             // Unix seconds: the newest mtime packaged
    uint64_t file_size;           // the whole .sip, for a truncation check
    uint32_t nimages;
    uint32_t image_size;          // sizeof(struct sip_image)
    uint64_t images_off;
    uint64_t nblobs;
    uint32_t blob_size;           // sizeof(struct sip_blob)
    uint32_t reserved0;
    uint64_t blobs_off;
    uint8_t  images_sha256[32];   // of the image table
    uint8_t  blobs_sha256[32];    // of the blob table
    uint8_t  reserved[SIP_HEADER_HASHED - 152];
    uint8_t  header_sha256[32];   // of bytes [0, SIP_HEADER_HASHED)
};

struct sip_image {                // 256 bytes
    char     name[32];            // "SchOS"; NUL-padded
    char     description[96];
    char     version[32];         // the system's version, e.g. 0.1_git20261123
    uint64_t index_off;           // the stored (compressed) index
    uint64_t index_stored;
    uint64_t index_size;          // decompressed
    uint64_t nentries;
    uint64_t data_bytes;          // the sum of its files' sizes, links once
    uint8_t  index_sha256[32];    // of the decompressed index
    uint8_t  reserved[24];
};

enum sip_method {
    SIP_RAW  = 0,                 // stored as it is: it did not compress
    SIP_ZSTD = 1,                 // one zstd frame with its content size
};

struct sip_blob {                 // 64 bytes
    uint8_t  sha256[32];          // of the content, uncompressed
    uint64_t off;
    uint64_t stored;
    uint64_t size;
    uint32_t method;              // enum sip_method
    uint32_t reserved;
};

enum sip_type {
    SIP_DIR     = 1,
    SIP_FILE    = 2,              // ref: blob number, or SIP_NOBLOB if empty
    SIP_SYMLINK = 3,              // size: target length; target follows path
    SIP_LINK    = 4,              // a hard link; ref: the entry it links to
    SIP_CHR     = 5,              // ref: the device number (Linux encoding)
    SIP_BLK     = 6,
    SIP_FIFO    = 7,
};

#define SIP_NOBLOB UINT64_MAX

// One entry of an image's index. Entries are in pre-order -- a directory
// before what is in it -- and names within a directory in byte order. Entry 0
// is the image's root: a directory with an empty path. Each entry is padded
// to 8 bytes; reclen includes the padding.
struct sip_entry {
    uint16_t reclen;
    uint8_t  type;                // enum sip_type
    uint8_t  flags;               // 0
    uint32_t mode;                // permission bits, with setuid/setgid/sticky
    uint32_t uid, gid;
    uint32_t mtime_nsec;
    uint32_t pathlen;             // the path, relative to the image's root
    int64_t  mtime;
    uint64_t size;
    uint64_t ref;
    // char path[pathlen], then for SIP_SYMLINK char target[size]; no NULs
};

#define SIP_ENTRY_FIXED 48        // sizeof(struct sip_entry)

_Static_assert(sizeof(struct sip_header) == SIP_HEADER_SIZE, "sip_header");
_Static_assert(sizeof(struct sip_image) == 256, "sip_image");
_Static_assert(sizeof(struct sip_blob) == 64, "sip_blob");
_Static_assert(sizeof(struct sip_entry) == SIP_ENTRY_FIXED, "sip_entry");

#endif
