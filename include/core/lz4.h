// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef SCHOS_LZ4_H
#define SCHOS_LZ4_H

// The LZ4 block format, both ways: what hibernation compresses its image with
// (kernel/core/hibernate.c) and the loader takes apart again
// (boot/uefi/resume.inc). Shared by the kernel, the loader and the host test
// (tools/lz4_test.c), so plain C types and no library calls.
//
// The format is LZ4's documented block format, so `lz4 -d` on a block given a
// frame header reads the same: a run of sequences, each a token (literal
// length in the high nibble, match length - 4 in the low, 15 meaning "more
// bytes follow, each added, until one is not 255"), the literals, a two-byte
// little-endian offset back into what was already produced, and the match
// length's extra bytes. The last sequence is literals only, and the format's
// end rules hold: the last five bytes are literals, and no match starts in the
// last twelve.
//
// The compressor is the plain greedy one, one 4096-entry hash table and no
// search: memory images are mostly zero pages, page tables and repeated
// structures, where it is most of what a better one would get, and it runs
// with the machine waiting.

#define LZ4_HASH_BITS 12

static inline unsigned int
lz4_read32(const unsigned char *p)
{
  return (unsigned int)p[0] | (unsigned int)p[1] << 8 |
         (unsigned int)p[2] << 16 | (unsigned int)p[3] << 24;
}

static inline unsigned int
lz4_hash(const unsigned char *p)
{
  return (lz4_read32(p) * 2654435761u) >> (32 - LZ4_HASH_BITS);
}

// A length's continuation bytes: 255 as often as it takes, then the rest.
static inline unsigned char *
lz4_put_len(unsigned char *op, unsigned char *oend, unsigned long len)
{
  while (len >= 255) {
    if (op >= oend)
      return 0;
    *op++ = 255;
    len -= 255;
  }
  if (op >= oend)
    return 0;
  *op++ = (unsigned char)len;
  return op;
}

// Compress n bytes at src into dst, at most cap bytes. `table` is scratch of
// 1 << LZ4_HASH_BITS words; what is in it does not matter. Returns the
// compressed size, or -1 when it does not fit in cap.
static inline long
lz4_compress(const unsigned char *src, unsigned long n, unsigned char *dst,
             unsigned long cap, unsigned int *table)
{
  const unsigned char *ip = src, *anchor = src, *end = src + n;
  unsigned char *op = dst, *oend = dst + cap;

  if (n >= 13) {
    const unsigned char *mflimit = end - 12;   // no match starts after this
    const unsigned char *matchlimit = end - 5; // nor runs into the last five
    table[lz4_hash(ip)] = 0;
    ip++;
    while (ip <= mflimit) {
      unsigned int h = lz4_hash(ip);
      const unsigned char *ref = src + table[h];
      table[h] = (unsigned int)(ip - src);
      // The table may hold a position from a different input, or from past
      // this one's end; only an earlier position whose bytes match counts.
      if (ref >= ip || ip - ref > 65535 || lz4_read32(ref) != lz4_read32(ip)) {
        ip++;
        continue;
      }
      const unsigned char *m = ip + 4, *r = ref + 4;
      while (m < matchlimit && *m == *r)
        m++, r++;
      unsigned long lit = (unsigned long)(ip - anchor);
      unsigned long ml = (unsigned long)(m - ip) - 4;
      if (op >= oend)
        return -1;
      unsigned char *token = op++;
      *token = (unsigned char)((lit >= 15 ? 15 : lit) << 4 | (ml >= 15 ? 15 : ml));
      if (lit >= 15 && !(op = lz4_put_len(op, oend, lit - 15)))
        return -1;
      if ((unsigned long)(oend - op) < lit + 2)
        return -1;
      for (unsigned long i = 0; i < lit; i++)
        op[i] = anchor[i];
      op += lit;
      unsigned long off = (unsigned long)(ip - ref);
      *op++ = (unsigned char)off;
      *op++ = (unsigned char)(off >> 8);
      if (ml >= 15 && !(op = lz4_put_len(op, oend, ml - 15)))
        return -1;
      ip = anchor = m;
      if (ip <= mflimit)
        table[lz4_hash(ip - 2)] = (unsigned int)(ip - 2 - src);
    }
  }

  unsigned long lit = (unsigned long)(end - anchor);
  if (op >= oend)
    return -1;
  unsigned char *token = op++;
  *token = (unsigned char)((lit >= 15 ? 15 : lit) << 4);
  if (lit >= 15 && !(op = lz4_put_len(op, oend, lit - 15)))
    return -1;
  if ((unsigned long)(oend - op) < lit)
    return -1;
  for (unsigned long i = 0; i < lit; i++)
    op[i] = anchor[i];
  op += lit;
  return (long)(op - dst);
}

// Decompress n bytes at src into dst, which holds cap. Returns the size
// produced, or -1 for input that is not a well-formed block or would write
// past cap -- never reads or writes outside the two buffers.
static inline long
lz4_decompress(const unsigned char *src, unsigned long n, unsigned char *dst,
               unsigned long cap)
{
  const unsigned char *ip = src, *iend = src + n;
  unsigned char *op = dst, *oend = dst + cap;

  for (;;) {
    if (ip >= iend)
      return -1;
    unsigned int token = *ip++;
    unsigned long lit = token >> 4;
    if (lit == 15) {
      unsigned int b;
      do {
        if (ip >= iend)
          return -1;
        b = *ip++;
        lit += b;
      } while (b == 255);
    }
    if (lit > (unsigned long)(iend - ip) || lit > (unsigned long)(oend - op))
      return -1;
    for (unsigned long i = 0; i < lit; i++)
      op[i] = ip[i];
    ip += lit;
    op += lit;
    if (ip == iend)
      return (long)(op - dst);            // the last sequence: literals only

    if (iend - ip < 2)
      return -1;
    unsigned long off = (unsigned long)ip[0] | (unsigned long)ip[1] << 8;
    ip += 2;
    if (off == 0 || off > (unsigned long)(op - dst))
      return -1;
    unsigned long ml = token & 15;
    if (ml == 15) {
      unsigned int b;
      do {
        if (ip >= iend)
          return -1;
        b = *ip++;
        ml += b;
      } while (b == 255);
    }
    ml += 4;
    if (ml > (unsigned long)(oend - op))
      return -1;
    const unsigned char *r = op - off;    // may overlap what it writes: byte by byte
    for (unsigned long i = 0; i < ml; i++)
      op[i] = r[i];
    op += ml;
  }
}

#endif
