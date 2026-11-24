// SPDX-License-Identifier: GPL-2.0-or-later
// Shared pages of mapped files. The cache lock protects indices and references;
// the inode lock serializes loading, writeback, regular I/O and truncation.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "fs/pagecache.h"
#include "uapi/errno.h"

#define NPC   16384
#define NHASH 4096

struct cpage {
  uint   dev;
  uint64 inum, pgoff;
  char  *page;
  int    maps, pins;
  int    keyed;
  int    shared_w;                // may still have a writable mapping
  int    needs_wb;                // an unmapped writable page or failed writeback
  struct cpage *knext, *pnext, *fnext, **fprev;
  struct cpage *older, *newer;
  struct cpage *io_next;           // batch pinned by the holder of the inode lock
};

static struct spinlock cache_lock = { .name = "pagecache" };

static struct {
  struct cpage e[NPC];
  struct cpage *key[NHASH], *phys[NHASH], *file[NHASH];
  struct cpage *oldest, *newest, *free;
  uint next_unused, pages, mapped, reclaimable;
} pc;

static uint
fhash(uint dev, uint64 inum)
{
  uint64 h = dev * 0x9E3779B97F4A7C15ull ^ inum * 0xC2B2AE3D27D4EB4Full;
  return (uint)(h ^ (h >> 31)) % NHASH;
}

static uint
khash(uint dev, uint64 inum, uint64 pgoff)
{
  uint h = fhash(dev, inum);
  uint64 p = pgoff * 0x165667B19E3779F9ull;
  return (h ^ (uint)(p ^ (p >> 29))) % NHASH;
}

static uint
phash(uint64 pa)
{
  return (uint)((pa >> 12) % NHASH);
}

static int
samefile(struct cpage *c, uint dev, uint64 inum)
{
  return c->dev == dev && c->inum == inum;
}

static struct cpage *
klookup(uint dev, uint64 inum, uint64 pgoff)
{
  for (struct cpage *c = pc.key[khash(dev, inum, pgoff)]; c; c = c->knext)
    if (samefile(c, dev, inum) && c->pgoff == pgoff)
      return c;
  return 0;
}

static struct cpage *
plookup(uint64 pa)
{
  for (struct cpage *c = pc.phys[phash(pa)]; c; c = c->pnext)
    if (V2P((uint64)c->page) == pa)
      return c;
  return 0;
}

// Only keyed, clean pages without users are on the eviction list.
static void
cache_remove(struct cpage *c)
{
  if (c->older)
    c->older->newer = c->newer;
  else if (pc.oldest == c)
    pc.oldest = c->newer;
  else
    return;
  if (c->newer)
    c->newer->older = c->older;
  else
    pc.newest = c->older;
  c->older = c->newer = 0;
  pc.reclaimable--;
}

static void
cache_add(struct cpage *c)
{
  c->older = pc.newest;
  if (pc.newest)
    pc.newest->newer = c;
  else
    pc.oldest = c;
  pc.newest = c;
  pc.reclaimable++;
}

static void
unkey(struct cpage *c)
{
  if (!c->keyed)
    return;
  struct cpage **pp = &pc.key[khash(c->dev, c->inum, c->pgoff)];
  while (*pp != c)
    pp = &(*pp)->knext;
  *pp = c->knext;
  *c->fprev = c->fnext;
  if (c->fnext)
    c->fnext->fprev = c->fprev;
  c->keyed = 0;
  c->shared_w = c->needs_wb = 0;
}

// Returns the removed page to the caller for reuse or freeing.
static char *
detach(struct cpage *c)
{
  char *page = c->page;
  cache_remove(c);
  unkey(c);
  struct cpage **pp = &pc.phys[phash(V2P((uint64)page))];
  while (*pp != c)
    pp = &(*pp)->pnext;
  *pp = c->pnext;
  c->page = 0;
  c->knext = pc.free;
  pc.free = c;
  pc.pages--;
  return page;
}

static void
release_unused(struct cpage *c)
{
  if (c->maps || c->pins)
    return;
  if (!c->keyed)
    kfree(detach(c));
  else if (!c->needs_wb)
    cache_add(c);
}

static void
map_ref(struct cpage *c, int writable)
{
  if (c->maps++ == 0) {
    cache_remove(c);
    pc.mapped++;
  }
  if (c->keyed && writable)
    c->shared_w = 1;
}

char *
pagecache_map(struct inode *ip, uint64 pgoff, int writable)
{
  acquire(&cache_lock);
  struct cpage *c = klookup(ip->dev, ip->inum, pgoff);
  if (c) {
    map_ref(c, writable);
    release(&cache_lock);
    return c->page;
  }
  release(&cache_lock);

  ilock(ip);
  acquire(&cache_lock);
  c = klookup(ip->dev, ip->inum, pgoff);
  if (c) {
    map_ref(c, writable);
    release(&cache_lock);
    iunlock(ip);
    return c->page;
  }

  // Reserve an index under the cache lock. A miss for this inode waits for
  // its inode lock, so no partially filled page needs to be published.
  char *page = 0;
  if (!pc.free && pc.next_unused == NPC && pc.oldest)
    page = detach(pc.oldest);
  if (pc.free) {
    c = pc.free;
    pc.free = c->knext;
  } else if (pc.next_unused < NPC) {
    c = &pc.e[pc.next_unused++];
  }
  release(&cache_lock);

  if (!c) {
    iunlock(ip);
    return 0;
  }
  if (!page)
    page = kalloc();
  if (page) {
    memset(page, 0, PGSIZE);
    if (ip->ops->read(ip, 0, (uint64)page, pgoff * PGSIZE, PGSIZE) < 0) {
      kfree(page);
      page = 0;
    }
  }

  acquire(&cache_lock);
  if (!page) {
    c->knext = pc.free;
    pc.free = c;
  } else {
    uint k = khash(ip->dev, ip->inum, pgoff);
    uint f = fhash(ip->dev, ip->inum);
    uint p = phash(V2P((uint64)page));
    *c = (struct cpage){
      .dev = ip->dev, .inum = ip->inum, .pgoff = pgoff, .page = page,
      .keyed = 1, .knext = pc.key[k], .pnext = pc.phys[p],
      .fnext = pc.file[f], .fprev = &pc.file[f],
    };
    if (c->fnext)
      c->fnext->fprev = &c->fnext;
    pc.key[k] = pc.phys[p] = pc.file[f] = c;
    pc.pages++;
    map_ref(c, writable);
  }
  release(&cache_lock);
  iunlock(ip);
  return page;
}

int
pagecache_unmap_pa(uint64 pa)
{
  acquire(&cache_lock);
  struct cpage *c = plookup(pa);
  if (c && --c->maps == 0) {
    pc.mapped--;
    c->needs_wb |= c->shared_w;
    c->shared_w = 0;
    release_unused(c);
  }
  release(&cache_lock);
  return c != 0;
}

int
pagecache_dup_pa(uint64 pa)
{
  acquire(&cache_lock);
  struct cpage *c = plookup(pa);
  if (c)
    map_ref(c, 0);
  release(&cache_lock);
  return c != 0;
}

int
pagecache_is_pa(uint64 pa)
{
  acquire(&cache_lock);
  int is_cached = plookup(pa) != 0;
  release(&cache_lock);
  return is_cached;
}

void
pagecache_mark_writable(uint64 pa)
{
  acquire(&cache_lock);
  struct cpage *c = plookup(pa);
  if (c && c->keyed)
    c->shared_w = 1;
  release(&cache_lock);
}

char *
pagecache_reclaim(void)
{
  if (!try_acquire(&cache_lock))
    return 0;
  char *page = pc.oldest ? detach(pc.oldest) : 0;
  release(&cache_lock);
  return page;
}

// Pass over just this file's hash bucket, once. Pins keep the batch alive
// across disk I/O. The inode lock excludes other batches for the same file.
static struct cpage *
collect(struct inode *ip, uint64 first, uint64 last, int dirty_only)
{
  struct cpage *batch = 0;
  acquire(&cache_lock);
  for (struct cpage *c = pc.file[fhash(ip->dev, ip->inum)]; c; c = c->fnext) {
    if (!samefile(c, ip->dev, ip->inum) || c->pgoff < first || c->pgoff > last)
      continue;
    if (dirty_only && !c->shared_w && !c->needs_wb)
      continue;
    if (c->pins++ == 0)
      cache_remove(c);
    c->io_next = batch;
    batch = c;
  }
  release(&cache_lock);
  return batch;
}

static void
unpin(struct cpage *c)
{
  if (--c->pins == 0)
    release_unused(c);
}

int
pagecache_read(struct inode *ip, int user, uint64 dst, uint64 off, uint n)
{
  if (off >= ip->size)
    return 0;
  if (n > ip->size - off)
    n = (uint)(ip->size - off);
  uint done = 0;
  while (done < n) {
    uint64 pos = off + done;
    uint start = pos % PGSIZE;
    uint len = PGSIZE - start;
    if (len > n - done)
      len = n - done;

    acquire(&cache_lock);
    struct cpage *c = klookup(ip->dev, ip->inum, pos / PGSIZE);
    if (!c) {
      release(&cache_lock);
      break;
    }
    if (c->pins++ == 0)
      cache_remove(c);
    release(&cache_lock);

    int error = 0;
    if (user)
      error = copyout(myproc()->pgdir, dst + done, c->page + start, len);
    else
      memmove((void *)(dst + done), c->page + start, len);

    acquire(&cache_lock);
    unpin(c);
    release(&cache_lock);
    if (error)
      return done ? (int)done : -EFAULT;
    done += len;
  }
  return (int)done;
}

static int
write_back(struct inode *ip, uint64 first, uint64 last)
{
  int error = 0;
  for (struct cpage *c = collect(ip, first, last, 1), *next; c; c = next) {
    next = c->io_next;
    uint64 off = c->pgoff * PGSIZE;
    uint64 remain = off < ip->size ? ip->size - off : 0;
    uint len = remain < PGSIZE ? (uint)remain : PGSIZE;

    acquire(&cache_lock);
    c->needs_wb = 0;                 // another unmap can mark it during I/O
    release(&cache_lock);
    int written = len ? ip->ops->write(ip, 0, (uint64)c->page, off, len) : 0;
    acquire(&cache_lock);
    if (written != (int)len) {
      c->needs_wb = 1;
      if (!error)
        error = written < 0 ? written : -EIO;
    }
    unpin(c);
    release(&cache_lock);
  }
  return error;
}

int
pagecache_flush(struct inode *ip)
{
  ilock(ip);
  int error = write_back(ip, 0, ~0ull);
  iunlock(ip);
  return error;
}

int
pagecache_before_io(struct inode *ip, uint64 off, uint n)
{
  if (n == 0)
    return 0;
  return write_back(ip, off / PGSIZE, (off + n - 1) / PGSIZE);
}

void
pagecache_after_write(struct inode *ip, uint64 off, uint n)
{
  for (struct cpage *c = collect(ip, off / PGSIZE, (off + n - 1) / PGSIZE, 0), *next;
       c; c = next) {
    next = c->io_next;
    // Only replace bytes the write changed. Clear neither the rest of the
    // mapped page nor unflushed stores to that part of the page.
    uint64 start = c->pgoff * PGSIZE;
    uint64 from = off > start ? off : start;
    uint64 to = off + n < start + PGSIZE ? off + n : start + PGSIZE;
    ip->ops->read(ip, 0, (uint64)c->page + (from - start), from, (uint)(to - from));
    acquire(&cache_lock);
    unpin(c);
    release(&cache_lock);
  }
}

static void
invalidate(struct cpage *c)
{
  cache_remove(c);
  unkey(c);
  if (!c->maps && !c->pins)
    kfree(detach(c));
}

void
pagecache_truncate(struct inode *ip, uint64 newsize)
{
  uint64 tail = newsize / PGSIZE;
  acquire(&cache_lock);
  for (struct cpage *c = pc.file[fhash(ip->dev, ip->inum)], *next; c; c = next) {
    next = c->fnext;
    if (!samefile(c, ip->dev, ip->inum) || c->pgoff < tail)
      continue;
    if (c->pgoff == tail && newsize % PGSIZE)
      memset(c->page + newsize % PGSIZE, 0, PGSIZE - newsize % PGSIZE);
    else
      invalidate(c);
  }
  release(&cache_lock);
}

void
pagecache_forget(uint dev, uint64 inum)
{
  acquire(&cache_lock);
  for (struct cpage *c = pc.file[fhash(dev, inum)], *next; c; c = next) {
    next = c->fnext;
    if (samefile(c, dev, inum))
      invalidate(c);
  }
  release(&cache_lock);
}

void
pagecache_stats(uint64 *pages, uint64 *mapped, uint64 *reclaimable)
{
  acquire(&cache_lock);
  *pages = pc.pages;
  *mapped = pc.mapped;
  *reclaimable = pc.reclaimable;
  release(&cache_lock);
}
