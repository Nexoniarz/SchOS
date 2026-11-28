// SPDX-License-Identifier: GPL-2.0-or-later
//
// Swap devices: Linux's on-disk format, Linux's system calls.
//
// A swap area is a partition that `mkswap` has written -- busybox's or
// util-linux's, they are the same format -- and that `swapon` has handed the
// kernel. Its first page is the header:
//
//   offset 1024   version (1), last usable page, bad-page count
//   offset 1036   UUID (16 bytes), label (16 bytes)
//   offset 1536   bad pages, one 32-bit page number each
//   offset 4086   "SWAPSPACE2"
//
// and every page after it is a slot. The kernel keeps a bitmap of slots in
// use; paging (kernel/core/swapout.c) and hibernation (kernel/core/hibernate.c)
// both take slots from it, so an image is written around whatever is swapped
// out at the time, and those pages are still there after a resume.
//
// While a hibernation image is in a swap area its signature reads
// "SCHSUSPEND" instead (hibernate.c), as Linux writes "S1SUSPEND": swapon
// refuses it, and nothing uses the area as swap until the image is consumed or
// thrown away.
//
// Partitions only. A swap *file* needs its blocks to stay where they are on
// disk, which the filesystem would have to promise; SchFS does not yet.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "core/sbuf.h"
#include "core/kmem.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "fs/blkdev.h"
#include "uapi/errno.h"
#include "uapi/stat.h"
#include "dev/swap.h"

struct swapdev swapdevs[NSWAP];
struct spinlock swaplock = { .name = "swap" };

static int
usable(struct swapdev *s)
{
  return s->used && !s->draining && !s->hibernating && s->inuse < s->nslots;
}

int
swap_has_room(void)
{
  int room = 0;
  acquire(&swaplock);
  for (int i = 0; i < NSWAP && !room; i++)
    room = usable(&swapdevs[i]);
  release(&swaplock);
  return room;
}

// Read or write `n` whole pages at slot `slot` of swap area `s`. Page 0 is the
// header; slot numbers are page numbers.
int
swap_io(struct swapdev *s, uint64 slot, void *buf, uint64 n, int write)
{
  uint32 ss = s->secsize;
  uint64 per = PGSIZE / ss;
  while (n) {
    // The block layer moves up to BLKDEV_MAXXFER at a time, and splits that
    // further for a disk that takes less.
    uint64 chunk = n < BLKDEV_MAXXFER / PGSIZE ? n : BLKDEV_MAXXFER / PGSIZE;
    if (blkdev_xfer(s->dev, slot * per, (uint32)(chunk * per), buf, write) < 0)
      return -EIO;
    slot += chunk;
    buf = (char *)buf + chunk * PGSIZE;
    n -= chunk;
  }
  return 0;
}

// The block device behind a path: /dev/sata0p2 and the like (major 8, the
// minor is the block device number).
static int
path_to_blkdev(char *path, uint *dev)
{
  struct inode *ip = namei(path);
  if (!ip)
    return -ENOENT;
  ilock(ip);
  int r = 0;
  if (ip->type == T_DEV && ip->major == 8 && ip->minor >= BLKDEV_FIRST)
    *dev = (uint)ip->minor;
  else
    r = ip->type == T_FILE ? -EINVAL : -ENOTBLK;
  iunlockput(ip);
  return r;
}

static int
find_dev(uint dev)
{
  for (int i = 0; i < NSWAP; i++)
    if (swapdevs[i].used && swapdevs[i].dev == dev)
      return i;
  return -1;
}

// What is in the first page of a swap area: 1 a swap header, 2 a hibernation
// image, 0 neither.
int
swap_header_kind(const uchar *pg)
{
  if (memcmp(pg + 4086, "SWAPSPACE2", 10) == 0)
    return 1;
  if (memcmp(pg + 4086, SWAP_HIBER_MAGIC, 10) == 0)
    return 2;
  return 0;
}

static int
do_swapon(char *path, int flags)
{
  uint dev;
  int r = path_to_blkdev(path, &dev);
  if (r < 0)
    return r;

  uint32 ss = 0;
  uint64 nsec = blkdev_sectors(dev, &ss);
  if (!nsec || !ss || ss > PGSIZE || PGSIZE % ss)
    return -EINVAL;
  if (blkdev_readonly(dev))
    return -EROFS;

  uchar *hdr = (uchar *)kalloc();
  if (!hdr)
    return -ENOMEM;
  struct swapdev tmp = { .dev = dev, .secsize = ss };
  if (swap_io(&tmp, 0, hdr, 1, 0) < 0) {
    kfree((char *)hdr);
    return -EIO;
  }
  int kind = swap_header_kind(hdr);
  if (kind != 1) {
    kfree((char *)hdr);
    // A hibernation image no loader resumed: not swap until it is gone.
    // Linux refuses it the same way; mkswap makes it swap again.
    if (kind == 2)
      kinfo("swap: %s holds a hibernation image; run mkswap to use it as swap\n", path);
    return -EINVAL;
  }
  struct swap_header_v1 *h = (struct swap_header_v1 *)(hdr + 1024);
  uint64 devpages = nsec * ss / PGSIZE;
  uint64 last = h->last_page;
  if (h->version != 1 || last < 10 || last >= devpages) {
    kfree((char *)hdr);
    return -EINVAL;
  }

  uint64 nslots = last + 1;                     // page 0 is the header
  struct swapdev tmpd = { 0 };
  if (pvec_grow(&tmpd.map, (nslots + 63) / 64) < 0) {
    pvec_free(&tmpd.map);
    kfree((char *)hdr);
    return -ENOMEM;
  }
  slot_take(&tmpd, 0);                          // the header
  uint64 bad = 0;
  for (uint32 i = 0; i < h->nr_badpages && i < 637; i++) {
    uint32 b = ((uint32 *)(hdr + 1536))[i];
    if (b && b < nslots && !slot_used(&tmpd, b)) {
      slot_take(&tmpd, b);
      bad++;
    }
  }

  acquire(&swaplock);
  if (find_dev(dev) >= 0) {
    release(&swaplock);
    pvec_free(&tmpd.map);
    kfree((char *)hdr);
    return -EBUSY;
  }
  int slot = -1;
  for (int i = 0; i < NSWAP; i++)
    if (!swapdevs[i].used) { slot = i; break; }
  if (slot < 0) {
    release(&swaplock);
    pvec_free(&tmpd.map);
    kfree((char *)hdr);
    return -EPERM;                              // Linux's answer to "too many"
  }
  struct swapdev *s = &swapdevs[slot];
  memset(s, 0, sizeof *s);
  s->used = 1;
  s->dev = dev;
  s->secsize = ss;
  s->nslots = nslots;
  s->map = tmpd.map;
  s->inuse = 1 + bad;
  s->bad = bad;
  memmove(s->uuid, h->uuid, 16);
  safestrcpy(s->path, path, sizeof s->path);
  // SWAP_FLAG_PREFER: the priority is in the low 15 bits.
  static int next_prio = -2;
  s->prio = (flags & 0x8000) ? (flags & 0x7fff) : next_prio--;
  release(&swaplock);
  kfree((char *)hdr);
  kinfo("swap: %s, %lu MB\n", path, (nslots - 1) * PGSIZE >> 20);
  swapout_start();
  return 0;
}

static int
do_swapoff(char *path)
{
  uint dev;
  int r = path_to_blkdev(path, &dev);
  if (r < 0)
    return r;
  acquire(&swaplock);
  int i = find_dev(dev);
  if (i < 0) {
    release(&swaplock);
    return -EINVAL;
  }
  struct swapdev *s = &swapdevs[i];
  if (s->draining || s->hibernating) {
    release(&swaplock);
    return -EBUSY;
  }
  // Once draining is set, no new slots can be allocated from this area.
  if (s->inuse > 1 + s->bad) {
    s->draining = 1;
    release(&swaplock);
    r = swap_drain(i);
    acquire(&swaplock);
    s->draining = 0;
    if (r < 0 || s->inuse > 1 + s->bad) {
      release(&swaplock);
      return r < 0 ? r : -EBUSY;
    }
  }
  struct pvec map = s->map;
  s->used = 0;
  s->map.l1 = 0;
  s->map.n = 0;
  release(&swaplock);
  pvec_free(&map);
  return 0;
}

addr_t
sys_swapon(void)
{
  char *path;
  int flags;
  if (argstr(0, &path) < 0)
    return -EFAULT;
  argint(1, &flags);
  if (!capable())
    return -EPERM;
  return do_swapon(path, flags);
}

addr_t
sys_swapoff(void)
{
  char *path;
  if (argstr(0, &path) < 0)
    return -EFAULT;
  if (!capable())
    return -EPERM;
  return do_swapoff(path);
}

// Take a free slot from the best area: the highest priority with room.
// Returns the area in *area; 0 when there is none.
uint64
swap_alloc(int *area)
{
  acquire(&swaplock);
  int best = -1;
  for (int i = 0; i < NSWAP; i++) {
    struct swapdev *s = &swapdevs[i];
    if (usable(s) && (best < 0 || s->prio > swapdevs[best].prio))
      best = i;
  }
  if (best < 0) {
    release(&swaplock);
    return 0;
  }
  struct swapdev *s = &swapdevs[best];
  for (uint64 k = 0; k < s->nslots; k++) {
    uint64 n = (s->hint + k) % s->nslots;
    if (!slot_used(s, n)) {
      slot_take(s, n);
      s->inuse++;
      s->hint = n + 1;
      release(&swaplock);
      *area = best;
      return n;
    }
  }
  release(&swaplock);
  return 0;
}

void
swap_free(int area, uint64 slot)
{
  if (area < 0 || area >= NSWAP)
    return;
  acquire(&swaplock);
  struct swapdev *s = &swapdevs[area];
  if (s->used && slot && slot < s->nslots && slot_used(s, slot)) {
    slot_give(s, slot);
    s->inuse--;
  }
  release(&swaplock);
}

void
swap_totals(uint64 *total_kb, uint64 *free_kb)
{
  uint64 t = 0, f = 0;
  acquire(&swaplock);
  for (int i = 0; i < NSWAP; i++)
    if (swapdevs[i].used) {
      t += (swapdevs[i].nslots - 1 - swapdevs[i].bad) * (PGSIZE / 1024);
      f += (swapdevs[i].nslots - swapdevs[i].inuse) * (PGSIZE / 1024);
    }
  release(&swaplock);
  *total_kb = t;
  *free_kb = f;
}

// /proc/swaps, in Linux's columns.
int
swap_info(char *buf, int cap)
{
  struct sbuf sb = { buf, 0, cap };
  sb_puts(&sb, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
  acquire(&swaplock);
  for (int i = 0; i < NSWAP; i++) {
    struct swapdev *s = &swapdevs[i];
    if (!s->used)
      continue;
    sb_pad(&sb, s->path, 40);
    sb_puts(&sb, "partition\t");
    sb_putu(&sb, (s->nslots - 1 - s->bad) * (PGSIZE / 1024));
    sb_puts(&sb, "\t\t");
    sb_putu(&sb, (s->inuse - 1 - s->bad) * (PGSIZE / 1024));
    sb_puts(&sb, "\t\t");
    if (s->prio < 0) { sb_putc(&sb, '-'); sb_putu(&sb, (uint64)-s->prio); }
    else sb_putu(&sb, (uint64)s->prio);
    sb_putc(&sb, '\n');
  }
  release(&swaplock);
  return sb.len;
}
