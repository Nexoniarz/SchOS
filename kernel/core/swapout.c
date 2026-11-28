// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/hwinfo.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "arch/x86.h"
#include "core/proc.h"
#include "core/sbuf.h"
#include "core/spinlock.h"
#include "dev/swap.h"
#include "fs/pagecache.h"
#include "uapi/errno.h"

// faultlock protects the PTE transitions and the list of slots undergoing I/O.
// The I/O owner keeps its slot reserved even if another thread unmaps the PTE.
struct swapio {
  struct swapio *next;
  uint64 slot;
  int area;
  int discarded;
};

static struct swapio *active;
static int paused, evicting;
static int daemon_started;
static int pending;
uint64 swap_low_pages;
static uint64 high_pages;
static uint64 nr_in, nr_out;

static struct swapio *
find_io(pte_t e)
{
  for (struct swapio *io = active; io; io = io->next)
    if (io->area == pte_swap_area(e) && io->slot == pte_swap_slot(e))
      return io;
  return 0;
}

static void
begin_io(struct swapio *io, pte_t e)
{
  io->area = pte_swap_area(e);
  io->slot = pte_swap_slot(e);
  io->discarded = 0;
  io->next = active;
  active = io;
}

static void
end_io(struct swapio *io, int give_slot)
{
  struct swapio **link = &active;
  while (*link != io)
    link = &(*link)->next;
  *link = io->next;
  if (give_slot || io->discarded)
    swap_free(io->area, io->slot);
  wakeup(&active);
}

void
swap_pte_free(pte_t e)
{
  fault_lock();
  struct swapio *io = find_io(e);
  if (io)
    io->discarded = 1;
  else
    swap_free(pte_swap_area(e), pte_swap_slot(e));
  fault_unlock();
}

static int
same_slot(pte_t a, pte_t b)
{
  return pte_is_swap(a) && pte_swap_area(a) == pte_swap_area(b) &&
         pte_swap_slot(a) == pte_swap_slot(b);
}

// With a supplied destination this is a fork copy. The parent holds mm_lock,
// so a resident page stays resident, and a disk read leaves the parent alone.
// Otherwise a successful read installs the frame in the faulting page table.
static int
read_page(pml4e_t *pgdir, uint64 va, char *dst)
{
  int install = dst == 0;
  int can_sleep = myproc() && mycpu()->ncli == 0;
  int result = -1;
  struct swapio io;

  fault_lock();
  for (;;) {
    pte_t *pte = walkpte(pgdir, (void *)va);
    pte_t e = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
    if (e & PTE_P) {
      fault_unlock();
      if (!install)
        memmove(dst, P2V(PTE_ADDR(e)), PGSIZE);
      result = 0;
      break;
    }
    if (!pte_is_swap(e) || !can_sleep) {
      fault_unlock();
      break;
    }
    if (find_io(e)) {
      fault_wait(&active);
      continue;
    }
    if (!dst) {
      fault_unlock();
      dst = kalloc_user();
      if (!dst)
        break;
      fault_lock();
      continue;
    }

    begin_io(&io, e);
    fault_unlock();
    int ok = swap_io(&swapdevs[io.area], io.slot, dst, 1, 0) == 0;
    fault_lock();
    if (ok) {
      __atomic_add_fetch(&nr_in, 1, __ATOMIC_RELAXED);
      if (!install) {
        result = 0;
      } else if (!io.discarded) {
        pte_t cur = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
        while (same_slot(cur, e)) {
          pte_t resident = pte_unswap(cur, V2P(dst)) | PTE_A;
          if (__atomic_compare_exchange_n(pte, &cur, resident, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
            if (myproc()->pgdir == pgdir)
              invlpg((void *)va);
            dst = 0;
            result = 0;
            break;
          }
        }
      }
    }
    end_io(&io, install && result == 0);
    fault_unlock();
    break;
  }
  if (install && dst)
    kfree(dst);
  return result;
}

int
swapin_pte(pml4e_t *pgdir, uint64 va)
{
  return read_page(pgdir, va, 0);
}

int
swap_copy_page(pml4e_t *pgdir, uint64 va, char *dst)
{
  return read_page(pgdir, va, dst);
}

static int
evict_page(struct mm *m, uint64 va, pte_t *pte, pte_t old)
{
  struct swapio io;
  uint64 pa = PTE_ADDR(old);
  int area;

  fault_lock();
  if (paused || user_page_held(m->pgdir, va, pa) || uva_pinned(pa)) {
    fault_unlock();
    return 0;
  }
  uint64 slot = swap_alloc(&area);
  if (!slot) {
    fault_unlock();
    return 0;
  }
  pte_t entry = pte_mkswap(area, slot, old);
  if (!__atomic_compare_exchange_n(pte, &old, entry, 0,
                                   __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
    swap_free(area, slot);
    fault_unlock();
    return 0;
  }
  // A copy or a futex waiter may have started before the CAS. A caller
  // observing the swap entry cannot start a read until we release faultlock.
  if (uva_pinned(pa) || user_page_held(m->pgdir, va, pa)) {
    __atomic_store_n(pte, old, __ATOMIC_RELEASE);
    swap_free(area, slot);
    fault_unlock();
    return 0;
  }
  begin_io(&io, entry);
  evicting++;
  fault_unlock();

  // The old frame stays ours until no CPU can reach it through a stale TLB.
  int ok = tlb_flush_pgdir(m->pgdir) == 0 &&
           swap_io(&swapdevs[area], slot, P2V(pa), 1, 1) == 0;
  if (ok) {
    __atomic_add_fetch(&nr_out, 1, __ATOMIC_RELAXED);
    kfree(P2V(pa));
  }
  fault_lock();
  if (!ok) {
    pte_t cur = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    __atomic_store_n(pte, pte_unswap(cur, pa) | PTE_A | (old & PTE_D),
                     __ATOMIC_RELEASE);
  }
  end_io(&io, !ok);
  if (--evicting == 0 && paused)
    wakeup(&evicting);
  fault_unlock();
  return ok;
}

static uint64
scan_end(struct mm *m)
{
  uint64 end = PGROUNDUP(m->sz);
  for (int i = 0; i < vma_end(m); i++) {
    struct vma *v = &VMA(m, i);
    if (v->used && v->addr + v->length > end)
      end = v->addr + v->length;
  }
  return end;
}

static int
private_address(struct mm *m, uint64 va)
{
  for (int i = 0; i < vma_end(m); i++) {
    struct vma *v = &VMA(m, i);
    if (v->used && va - v->addr < v->length)
      return !v->no_free && v->shmid < 0 && !v->shared && !v->ip;
  }
  return va < PGROUNDUP(m->sz);
}

static long
scan(struct mm *m, uint64 *next, uint64 end, int clock)
{
  long reclaimed = 0;
  int aged = 0, examined = 0;
  while (*next < end && (!clock || (examined < 4096 && reclaimed < 64))) {
    if (clock && kalloc_free_pages() >= high_pages)
      break;
    pte_t *pte = walkpte_skip(m->pgdir, next);
    if (!pte)
      continue;
    uint64 va = *next;
    *next += PGSIZE;
    examined++;
    pte_t e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    uint64 pa = PTE_ADDR(e);
    if ((e & (PTE_P | PTE_U)) != (PTE_P | PTE_U) ||
        (e & (PTE_PWT | PTE_PCD)) || pa < KERNPHYS || pa >= PHYSTOP ||
        !private_address(m, va) || pagecache_is_pa(pa))
      continue;
    if (clock && (e & PTE_A)) {
      aged |= __atomic_compare_exchange_n(pte, &e, e & ~(pte_t)PTE_A, 0,
                                          __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);
      continue;
    }
    reclaimed += evict_page(m, va, pte, e);
    if (!swapout_possible())
      break;
  }
  if (aged)
    tlb_flush_pgdir(m->pgdir);
  return reclaimed;
}

long
swapout_range(struct mm *m, uint64 va, uint64 len)
{
  return swapout_possible() ? scan(m, &va, va + len, 0) : 0;
}

static void
kswapd(void)
{
  for (;;) {
    // A kick can come from an allocator holding arbitrary locks. The worker
    // polls the flag on the next tick, so that path never takes another lock.
    acquire(&tickslock);
    sleep(&ticks, &tickslock);
    release(&tickslock);
    if (!__atomic_exchange_n(&pending, 0, __ATOMIC_RELAXED) ||
        !swapout_possible())
      continue;
    for (int pass = 0; pass < 2 && kalloc_free_pages() < high_pages; pass++) {
      int cursor = 0;
      struct mm *m;
      while (kalloc_free_pages() < high_pages && swapout_possible() &&
             (m = mm_next_user(&cursor)) != 0) {
        if (mm_trylock(m)) {
          uint64 end = scan_end(m);
          if (m->swap_hand >= end)
            m->swap_hand = 0;
          scan(m, &m->swap_hand, end, 1);
          mm_unlock(m);
        }
        mm_put_user(m);
      }
    }
    if (kalloc_free_pages() < high_pages && swapout_possible())
      swapout_kick();
  }
}

void
swapout_start(void)
{
  fault_lock();
  if (daemon_started) {
    fault_unlock();
    return;
  }
  daemon_started = 1;
  fault_unlock();

  uint64 low = (ram_total_bytes() / PGSIZE) / 100;
  if (low < 256)
    low = 256;
  high_pages = low * 2;
  __atomic_store_n(&swap_low_pages, low, __ATOMIC_RELAXED);
  if (kthread_create(kswapd, "kswapd") < 0) {
    fault_lock();
    daemon_started = 0;
    fault_unlock();
  } else if (kalloc_free_pages() < low) {
    swapout_kick();
  }
}

void
swapout_kick(void)
{
  __atomic_store_n(&pending, 1, __ATOMIC_RELAXED);
}

int
swapout_pause(void)
{
  fault_lock();
  if (paused) {
    fault_unlock();
    return -EBUSY;
  }
  __atomic_store_n(&paused, 1, __ATOMIC_RELAXED);
  while (evicting)
    fault_wait(&evicting);
  fault_unlock();
  return 0;
}

void
swapout_resume(void)
{
  __atomic_store_n(&paused, 0, __ATOMIC_RELAXED);
  if (kalloc_free_pages() < __atomic_load_n(&swap_low_pages, __ATOMIC_RELAXED))
    swapout_kick();
}

int
swapout_possible(void)
{
  return !__atomic_load_n(&paused, __ATOMIC_RELAXED) && swap_has_room();
}

int
swap_drain(int area)
{
  int cursor = 0;
  struct mm *m;
  while ((m = mm_next_user(&cursor)) != 0) {
    int r = 0;
    mm_lock(m);
    uint64 end = scan_end(m);
    for (uint64 va = 0; va < end;) {
      pte_t *pte = walkpte_skip(m->pgdir, &va);
      if (!pte)
        continue;
      pte_t e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
      if (pte_is_swap(e) && pte_swap_area(e) == area &&
          swapin_pte(m->pgdir, va) < 0) {
        r = -ENOMEM;
        break;
      }
      va += PGSIZE;
    }
    mm_unlock(m);
    mm_put_user(m);
    if (r < 0)
      return r;
  }
  // A concurrently removed mapping can leave its slot with a reader.
  fault_lock();
  for (;;) {
    struct swapio *io = active;
    while (io && io->area != area)
      io = io->next;
    if (!io)
      break;
    fault_wait(&active);
  }
  fault_unlock();
  return 0;
}

int
swap_vmstat(char *buf, int cap)
{
  struct sbuf sb = { buf, 0, cap };
  sb_puts(&sb, "pswpin ");
  sb_putu(&sb, __atomic_load_n(&nr_in, __ATOMIC_RELAXED));
  sb_puts(&sb, "\npswpout ");
  sb_putu(&sb, __atomic_load_n(&nr_out, __ATOMIC_RELAXED));
  sb_putc(&sb, '\n');
  return sb.len;
}
