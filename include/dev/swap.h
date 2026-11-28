// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Swap areas: kernel/core/swap.c. Paging: kernel/core/swapout.c.
// Hibernation images: kernel/core/hibernate.c.

#include "core/types.h"
#include "core/pvec.h"

struct mm;

#define NSWAP 8

// In a swap area's first page at 4086 while it holds a hibernation image.
#define SWAP_HIBER_MAGIC "SCHSUSPEND"

// Linux's struct swap_header, from offset 1024 of the first page.
struct swap_header_v1 {
  uint32 version;
  uint32 last_page;
  uint32 nr_badpages;
  uchar  uuid[16];
  uchar  label[16];
};

struct swapdev {
  int    used;
  uint   dev;               // block device number
  uint32 secsize;
  uint64 nslots;            // pages, the header included
  uint64 inuse;             // slots taken, the header and bad pages included
  uint64 bad;
  uint64 hint;              // where to look for a free slot next
  struct pvec map;          // a bit per slot
  int    prio;
  int    draining;          // swapoff is bringing its pages home
  int    hibernating;       // an image is being written into it
  uchar  uuid[16];
  char   path[64];
};

extern struct swapdev swapdevs[NSWAP];

static inline int
slot_used(struct swapdev *s, uint64 n)
{
  return (*pvec_at(&s->map, n / 64) >> (n % 64)) & 1;
}
static inline void
slot_take(struct swapdev *s, uint64 n)
{
  *pvec_at(&s->map, n / 64) |= 1ULL << (n % 64);
}
static inline void
slot_give(struct swapdev *s, uint64 n)
{
  *pvec_at(&s->map, n / 64) &= ~(1ULL << (n % 64));
}
extern struct spinlock swaplock;

int    swap_io(struct swapdev *s, uint64 slot, void *buf, uint64 n, int write);
int    swap_header_kind(const uchar *pg);
uint64 swap_alloc(int *area);
void   swap_free(int area, uint64 slot);
void   swap_totals(uint64 *total_kb, uint64 *free_kb);
int    swap_info(char *buf, int cap);
int    swap_has_room(void);
int    swap_drain(int area);       // swapout.c: every page of the area back in memory

// Paging (kernel/core/swapout.c).
//
// A swap entry leaving a page table (munmap, exit, MADV_DONTNEED): its slot is
// freed, or -- while the page is still being written or read -- given to
// whoever is doing that I/O to free when it ends.
void   swap_pte_free(pte_t e);
// The page at va of pgdir is a swap entry: bring it back. 0 when it is mapped
// again (by this call or by someone faster); -1 if it would need to sleep
// under a spinlock or the read fails.
int    swapin_pte(pml4e_t *pgdir, uint64 va);
int    swap_copy_page(pml4e_t *pgdir, uint64 va, char *dst);
// MADV_PAGEOUT: write the private pages of [va, va+len) of m out now.
// Under mm_lock(m). How many went.
long   swapout_range(struct mm *m, uint64 va, uint64 len);
void   swapout_start(void);        // kswapd, on the first swapon
void   swapout_kick(void);         // from kalloc: memory is getting low
// Hibernation: no swap-out in flight from here to swapout_resume().
int    swapout_pause(void);
void   swapout_resume(void);
int    swap_vmstat(char *buf, int cap);  // the swap lines of /proc/vmstat
extern uint64 swap_low_pages;      // under this many free pages the swapper runs
int    swapout_possible(void);     // an area is on with a slot free
