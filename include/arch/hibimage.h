// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef HIBIMAGE_H
#define HIBIMAGE_H

// A hibernation image in a swap area: written by kernel/core/hibernate.c,
// read and put back by the UEFI loader (boot/uefi/main.c). Shared by both, so
// plain C types only.
//
// Slot 0 is the swap header page. While an image is there its signature at
// 4086 reads HIB_SWAP_MAGIC rather than "SWAPSPACE2", and its first 1024
// bytes -- the part a swap header leaves for boot code -- hold struct
// hib_header. The loader puts "SWAPSPACE2" back before it jumps into the
// image, so an image is resumed at most once whatever happens after.
//
// The table of runs is in slots [table_slot, table_slot + table_pages). A run
// is npages (at most HIB_RUN_MAX) pages of memory starting at frame pfn, kept
// from slot `slot` on: as they are when clen is 0, npages slots of them, or
// compressed into clen bytes of LZ4 block (include/core/lz4.h) filling
// (clen + 4095) / 4096 slots. Its sum is over the pages as they are in memory,
// so a sum that matches also says the decompression was right. Runs are put
// back in table order, and a later run wins over an earlier one for the same
// frame.
//
// Version 2 (2026-11-24) added the compression; version 1 images, which the
// loader no longer reads, are a normal boot.

#define HIB_SWAP_MAGIC   "SCHSUSPEND"       // 10 bytes at 4086
#define HIB_MAGIC        0x31304249484353ULL // "SCHHIB01" without the 0x31 high byte
#define HIB_VERSION      2
#define HIB_RUN_MAX      16                 // pages in one run: one 64 KB transfer

struct hib_run {
  unsigned long long pfn;
  unsigned long long slot;
  unsigned int       npages;
  unsigned int       clen;       // compressed bytes; 0: stored as they are
  unsigned long long sum;        // hib_sum over the run's pages, in order
};

struct hib_header {
  unsigned long long magic;      // HIB_MAGIC
  unsigned int       version;
  unsigned int       size;       // sizeof(struct hib_header)
  unsigned char      build_id[32];  // the kernel's GNU build ID
  unsigned int       build_id_len;
  unsigned int       pad0;
  unsigned long long resume_entry;  // kernel virtual address to jump to
  unsigned long long table_slot, table_pages, nruns;
  unsigned long long table_sum;
  unsigned long long npages;        // pages of memory in the image
  unsigned long long nslots;        // slots they fill, compressed
  unsigned long long fw_sum;        // the firmware's memory map, as the loader saw it
  unsigned long long rsdp;
  unsigned long long fb_base;
  unsigned int       fb_width, fb_height, fb_stride, pad1;
  unsigned long long written_at;    // seconds since the epoch
  unsigned long long header_sum;    // hib_sum of this struct with this field 0
};

// FNV-1a over 64-bit words. The loader computes the same over what it reads.
#define HIB_SUM_INIT 0xcbf29ce484222325ULL
static inline unsigned long long
hib_sum(unsigned long long s, const void *p, unsigned long long bytes)
{
  const unsigned long long *w = (const unsigned long long *)p;
  for (unsigned long long i = 0; i < bytes / 8; i++) {
    s ^= w[i];
    s *= 0x100000001b3ULL;
  }
  return s;
}

#endif
