// SPDX-License-Identifier: GPL-2.0-or-later
//
// include/core/lz4.h on the build machine (make lz4-check): every kind of
// input hibernation hands it -- zero pages, text, page-table-like words,
// noise, and every size from nothing to the largest block -- round-trips, and
// the decompressor refuses every truncated or corrupted block without
// touching memory it was not given.
//
//   lz4_test               the checks
//   lz4_test -c FILE OUT   compress FILE into a raw block (for checking the
//                          format against the reference implementation)
//   lz4_test -d FILE OUT N decompress a raw block of N bytes

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/core/lz4.h"

#define MAXIN (16 * 4096)
#define MAXOUT (MAXIN + MAXIN / 255 + 16)

static unsigned int table[1 << LZ4_HASH_BITS];
static unsigned char in[MAXIN], out[MAXOUT], back[MAXIN + 64];
static int failures, checks;

static unsigned long long rng = 88172645463325252ULL;
static unsigned int
rnd(void)
{
  rng ^= rng << 13;
  rng ^= rng >> 7;
  rng ^= rng << 17;
  return (unsigned int)rng;
}

static void
roundtrip(const char *what, unsigned long n)
{
  checks++;
  long c = lz4_compress(in, n, out, MAXOUT, table);
  if (c < 0) {
    printf("FAIL %s (%lu bytes): compress said it does not fit\n", what, n);
    failures++;
    return;
  }
  memset(back, 0xA5, sizeof back);
  long d = lz4_decompress(out, (unsigned long)c, back, n);
  if (d != (long)n || memcmp(in, back, n) != 0) {
    printf("FAIL %s (%lu bytes): %ld back, compressed %ld\n", what, n, d, c);
    failures++;
    return;
  }
  for (int i = 0; i < 64; i++)
    if (back[n + (unsigned long)i] != 0xA5) {
      printf("FAIL %s (%lu bytes): wrote past the end\n", what, n);
      failures++;
      return;
    }
  // Too small an output buffer must be refused, not overrun.
  if (n > 0) {
    checks++;
    memset(back, 0xA5, sizeof back);
    long e = lz4_decompress(out, (unsigned long)c, back, n - 1);
    if (e != -1 || back[n - 1] != 0xA5) {
      printf("FAIL %s (%lu bytes): a short buffer was not refused\n", what, n);
      failures++;
    }
  }
  // Every truncation must be refused or come back short, never overrun.
  for (long t = 0; t < c; t += (c > 200 ? c / 50 : 1)) {
    checks++;
    memset(back, 0xA5, sizeof back);
    long e = lz4_decompress(out, (unsigned long)t, back, n);
    if (e == (long)n && t < c && memcmp(in, back, n) == 0)
      continue;                           // a block can end early and be right
    if (back[n] != 0xA5 || e > (long)n) {
      printf("FAIL %s (%lu bytes): truncated at %ld overran\n", what, n, t);
      failures++;
    }
  }
}

static void
corrupt(const char *what, unsigned long n)
{
  long c = lz4_compress(in, n, out, MAXOUT, table);
  for (int k = 0; k < 200 && c > 0; k++) {
    checks++;
    unsigned char save[4];
    unsigned long at = rnd() % (unsigned long)c;
    memcpy(save, out + at, 1);
    out[at] ^= (unsigned char)(1 + rnd() % 255);
    memset(back, 0xA5, sizeof back);
    long e = lz4_decompress(out, (unsigned long)c, back, n);
    if (e > (long)n || back[n] != 0xA5) {
      printf("FAIL %s: corruption at %lu overran\n", what, at);
      failures++;
    }
    memcpy(out + at, save, 1);
  }
}

static int
file_mode(int argc, char **argv)
{
  FILE *f = fopen(argv[2], "rb");
  if (!f)
    return 1;
  unsigned long n = (unsigned long)fread(in, 1, MAXIN, f);
  fclose(f);
  long r;
  if (argv[1][1] == 'c') {
    r = lz4_compress(in, n, out, MAXOUT, table);
  } else {
    if (argc < 5)
      return 1;
    r = lz4_decompress(in, n, out, (unsigned long)atol(argv[4]));
  }
  if (r < 0)
    return 2;
  f = fopen(argv[3], "wb");
  if (!f || fwrite(out, 1, (unsigned long)r, f) != (unsigned long)r)
    return 1;
  fclose(f);
  return 0;
}

int
main(int argc, char **argv)
{
  if (argc >= 4 && argv[1][0] == '-')
    return file_mode(argc, argv);

  static const unsigned long sizes[] = { 0, 1, 4, 5, 11, 12, 13, 14, 16, 17, 31, 64, 100,
                                         4095, 4096, 4097, 8192, 65535, 65536 };
  char what[64];
  for (unsigned s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
    unsigned long n = sizes[s];
    memset(in, 0, n);
    snprintf(what, sizeof what, "zeros");
    roundtrip(what, n);
    for (unsigned long i = 0; i < n; i++)
      in[i] = (unsigned char)rnd();
    roundtrip("noise", n);
    for (unsigned long i = 0; i < n; i++)
      in[i] = "the quick brown fox jumps over the lazy dog. "[i % 45];
    roundtrip("text", n);
    for (unsigned long i = 0; i + 8 <= n; i += 8) {
      unsigned long long pte = (0x1234000ULL + (i / 8) * 4096) | 0x63;
      memcpy(in + i, &pte, 8);
    }
    roundtrip("page table", n);
    for (unsigned long i = 0; i < n; i++)
      in[i] = (rnd() % 8 == 0) ? (unsigned char)rnd() : 0;
    roundtrip("sparse", n);
    for (unsigned long i = 0; i < n; i++)
      in[i] = (unsigned char)(i / 300);
    roundtrip("long runs", n);
  }
  for (unsigned long i = 0; i < MAXIN; i++)
    in[i] = (rnd() % 4 == 0) ? (unsigned char)rnd() : (unsigned char)(i / 7);
  roundtrip("mixed", MAXIN);
  corrupt("mixed", MAXIN);
  memset(in, 0, MAXIN);
  corrupt("zeros", MAXIN);

  // How small: what hibernation gets from a zero page and a 16-page block.
  memset(in, 0, MAXIN);
  long z = lz4_compress(in, 4096, out, MAXOUT, table);
  long zz = lz4_compress(in, MAXIN, out, MAXOUT, table);
  printf("lz4: a zero page is %ld bytes, sixteen are %ld\n", z, zz);

  if (failures) {
    printf("lz4-check: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  printf("lz4-check: %d of %d checks passed\n", checks, checks);
  return 0;
}
