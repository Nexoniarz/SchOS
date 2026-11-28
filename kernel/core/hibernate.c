// SPDX-License-Identifier: GPL-2.0-or-later
//
// Hibernation: memory to a swap area, the machine off, and back again.
//
// Writing (hibernate(), from /sys/power/state "disk"):
//
//   1. Programs are frozen (power.c), the filesystems written back, the page
//      cache's spare pages given back, and every PCI device's configuration
//      kept. The caller moves to the boot processor: a resume comes back on
//      that one.
//   2. The pages programs have mapped are written first, while everything
//      else still runs. They do not change while their programs are frozen,
//      and a program that runs anyway in the meantime -- one finishing a
//      system call -- is noticed, and its pages are taken again in step 4.
//   3. The block layer's barrier goes up (blkdev.c): nothing but this reaches
//      a disk from here on, and nothing is half-way to one.
//   4. The other processors stop; with interrupts off, the processor's state
//      is recorded (hib_save) and every other page in use -- the kernel, its
//      heap, page tables, the pages of programs that ran -- is copied, in one
//      go, into free memory reserved beforehand.
//   5. Those copies, the table of where every page belongs, and finally the
//      header are written. Only the header makes it an image, so a machine
//      that loses power half-way through has an ordinary swap area.
//
// Pages go out in runs of up to HIB_RUN_MAX consecutive frames, each run
// compressed (LZ4, include/core/lz4.h) and written in one transfer; a run that
// does not compress by at least a slot is written as it is.
//   6. Off (or a restart, with /sys/power/disk "reboot").
//
// Anything that fails before step 6 undoes the rest: the processors go on,
// the barrier comes down, the programs thaw, and the write to
// /sys/power/state reports the error. The machine just keeps running.
//
// Resuming is the loader's (boot/uefi/main.c): it finds the image, refuses it
// unless this same kernel and the same firmware are what is booting, puts
// every page back, marks the image used and jumps to hib_resume_entry. That
// returns from hib_save a second time, and hib_resume() below brings the
// hardware back: the processor's tables, the interrupt controllers, the TSC,
// PCI, the drivers, ACPI, the other processors. Then the barrier comes down
// and the programs carry on.
//
// Images are only ever resumed by the kernel that wrote them -- the build ID
// says which -- and the loader marks one used before jumping into it, so a
// resume that fails half-way cannot be tried again: the next start is a
// normal boot, from filesystems that were written back in step 1.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "arch/x86.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "core/kmem.h"
#include "fs/fs.h"
#include "fs/fat.h"
#include "fs/blkdev.h"
#include "fs/pagecache.h"
#include "uapi/errno.h"
#include "gfx/gfx.h"
#include "dev/vt.h"
#include "dev/acpi.h"
#include "dev/power.h"
#include "dev/swap.h"
#include "arch/schboot.h"
#include "arch/hibimage.h"
#include "core/pvec.h"
#include "core/dma.h"
#include "core/lz4.h"

struct hib_ctx hib_ctx __attribute__((aligned(64)));

extern uint64 phystop;
extern uint64 hib_tsc_delta;
extern void hib_resume_entry(void);
extern char __build_id_note[];
extern void kalloc_walk_free(void (*fn)(void *, uint64, uint64), void *ctx);
extern void dma_walk_free(void (*fn)(void *, uint64, uint64), void *ctx);
extern void dma_bounds(uint64 *lo, uint64 *hi);
extern void pci_save_all(void);
extern void pci_restore_all(void);
extern void pci_resume_drivers(void);
extern void ioapic_resume(void);
extern void uart_resume(void);
extern void ps2_resume(void);
extern void acpi_resume(void);
extern void smp_restart(void);
extern void enable_sse(void);
extern void syscallinit(void);
extern void pat_init(void);
extern void lapicinit(void);
extern void time_init(void);
extern void drm_resume(void);
extern void power_freeze(void);
extern void power_thaw(void);

int hib_mode_reboot;                   // /sys/power/disk "reboot"
const char *hib_last_error = "";

// --- bitmaps over physical memory ----------------------------------------------
//
// One bit per page frame, kept in pages of their own so that a large machine
// does not need one large allocation. Their pages are left out of the image.

struct pmap {
  uint64 npfn;
  struct pvec v;
};

static int
pmap_new(struct pmap *m, uint64 npfn)
{
  m->npfn = npfn;
  m->v.l1 = 0;
  m->v.n = 0;
  return pvec_grow(&m->v, (npfn + 63) / 64);
}

static void
pmap_free(struct pmap *m)
{
  pvec_free(&m->v);
}

static void
pmap_clear(struct pmap *m)
{
  for (uint64 i = 0; i < m->v.n; i++)
    *pvec_at(&m->v, i) = 0;
}

static inline void
pmap_set(struct pmap *m, uint64 pfn)
{
  if (pfn < m->npfn)
    *pvec_at(&m->v, pfn / 64) |= 1ULL << (pfn % 64);
}

static inline int
pmap_test(struct pmap *m, uint64 pfn)
{
  return pfn < m->npfn && (*pvec_at(&m->v, pfn / 64) >> (pfn % 64)) & 1;
}



// --- what memory there is --------------------------------------------------------

static uint64 font_pa, font_len;       // the loader's console font, reserved memory

// Calls fn for every frame the image may need: usable RAM from the kernel up,
// and the font, which the console reads where the loader left it.
static void
for_each_ram(void (*fn)(void *ctx, uint64 pfn), void *ctx)
{
  uint64 lo = KERNPHYS / PGSIZE, top = phystop / PGSIZE;
  for (int i = 0; i < nmem_usable; i++) {
    uint64 a = mem_usable[i].base / PGSIZE, b = mem_usable[i].end / PGSIZE;
    if (a < lo) a = lo;
    if (b > top) b = top;
    for (uint64 p = a; p < b; p++)
      fn(ctx, p);
  }
  if (font_pa && font_len)
    for (uint64 p = font_pa / PGSIZE; p < (font_pa + font_len + PGSIZE - 1) / PGSIZE; p++)
      if (p < KERNPHYS / PGSIZE || p >= top)
        fn(ctx, p);
}

// --- the state of one attempt --------------------------------------------------------

static struct pmap freemap;    // free, or this code's own scratch: not in the image
static struct pmap smap;       // program pages written in step 2
static struct pmap nrmap;      // pages mapped by programs that have not run
static struct pmap rmap;       // pages mapped by programs that have run
static uint64 dma_lo, dma_hi;  // the DMA arena: devices write there; never "stable"

static struct pvec copies;     // pages reserved for step 4's copies
static uint64 ncopies;
static uint64 ncopied;
static int    copy_overflow;
static uint64 copies_needed;   // what step 4 found, room or not

// Which frame each copy is of: scratch.
static struct pvec cpfn;
#define COPY(i) ((char *)*pvec_at(&copies, (i)))

static int    area = -1;
static struct swapdev *sw;

// Runs: written to the table. Four words each, in a vector.
static struct pvec runv;
static uint64 nruns;
static uint64 s_runs;          // how many of them are step 2's, written before the copy

static uint64 total_pages;

static void
set_free(void *ctx, uint64 pa, uint64 n)
{
  struct pmap *m = ctx;
  for (uint64 i = 0; i < n; i++)
    pmap_set(m, pa / PGSIZE + i);
}

struct userwalk { struct pmap *stable, *ran; int ran_now; };

static void
user_page(void *ctx, uint64 va, uint64 pa, uint64 pte)
{
  (void)va; (void)pte;
  struct userwalk *w = ctx;
  if (pa >= dma_lo && pa < dma_hi)
    return;                              // a device may be writing it
  if (w->ran_now)
    pmap_set(w->ran, pa / PGSIZE);
  else
    pmap_set(w->stable, pa / PGSIZE);
}

static void
user_space(void *ctx, pml4e_t *pgdir, int ran)
{
  struct userwalk *w = ctx;
  w->ran_now = ran;
  vm_walk_user(pgdir, user_page, w);
}

// The copies' own pages are left out of the image: what is in them is the
// image. Everything else this code allocated -- the maps, the vectors -- goes
// in, small as it is, because a resumed kernel frees it by walking it.
static void
mark_scratch(void)
{
  for (uint64 i = 0; i < ncopies; i++)
    pmap_set(&freemap, V2P(COPY(i)) / PGSIZE);
}

// --- runs ---------------------------------------------------------------------------

static struct hib_run *
run_at(uint64 i)
{
  return (struct hib_run *)pvec_at(&runv, i * 4);
}

static uint64
run_slots(struct hib_run *r)
{
  return r->clen ? (r->clen + PGSIZE - 1) / PGSIZE : r->npages;
}

// n consecutive free slots of the chosen area, taken; 0 when there are none.
// From the area directly: swap_alloc() skips one being hibernated into, so
// that paging does not take the slots this needs.
static uint64
take_slots(uint64 n)
{
  uint64 found = 0;
  acquire(&swaplock);
  for (int pass = 0; pass < 2 && !found; pass++) {
    uint64 len = 0;
    for (uint64 s = pass || !sw->hint ? 1 : sw->hint; s < sw->nslots && !found; s++) {
      if (slot_used(sw, s)) {
        len = 0;
        continue;
      }
      if (++len == n)
        found = s + 1 - n;
    }
  }
  for (uint64 k = 0; found && k < n; k++) {
    slot_take(sw, found + k);
    sw->inuse++;
  }
  if (found)
    sw->hint = found + n;
  release(&swaplock);
  return found;
}

// The run being gathered: consecutive frames from blk_pfn, their contents in
// blk_raw. Both buffers are contiguous, from the DMA arena, so that a run is
// one transfer.
static uchar *blk_raw, *blk_z;
static uint64 blk_pfn, blk_n;
static uint blk_table[1 << LZ4_HASH_BITS];
static uint64 total_slots;

static int
blk_alloc(void)
{
  if (!blk_raw)
    blk_raw = dma_alloc(HIB_RUN_MAX * PGSIZE, PGSIZE);
  if (!blk_z)
    blk_z = dma_alloc(HIB_RUN_MAX * PGSIZE, PGSIZE);
  blk_n = 0;
  return blk_raw && blk_z ? 0 : -ENOMEM;
}

static void
blk_release(void)
{
  if (blk_raw)
    dma_free(blk_raw, HIB_RUN_MAX * PGSIZE);
  if (blk_z)
    dma_free(blk_z, HIB_RUN_MAX * PGSIZE);
  blk_raw = blk_z = 0;
  blk_n = 0;
}

// Compress the gathered run and write it, as one more entry of the table.
static int
blk_flush(void)
{
  if (!blk_n)
    return 0;
  uint64 bytes = blk_n * PGSIZE;
  uint64 sum = hib_sum(HIB_SUM_INIT, blk_raw, bytes);
  // Kept compressed only when that saves a slot at least.
  long z = lz4_compress(blk_raw, bytes, blk_z, bytes - PGSIZE, blk_table);
  uint64 nslots = z > 0 ? ((uint64)z + PGSIZE - 1) / PGSIZE : blk_n;
  if (z > 0)
    memset(blk_z + z, 0, nslots * PGSIZE - (uint64)z);
  if (pvec_grow(&runv, (nruns + 1) * 4) < 0)
    return -ENOMEM;
  uint64 slot = take_slots(nslots);
  if (!slot)
    return -ENOSPC;
  struct hib_run *r = run_at(nruns++);
  r->pfn = blk_pfn;
  r->slot = slot;
  r->npages = (uint)blk_n;
  r->clen = z > 0 ? (uint)z : 0;
  r->sum = sum;
  if (swap_io(sw, slot, z > 0 ? blk_z : blk_raw, nslots, 1) < 0)
    return -EIO;
  total_pages += blk_n;
  total_slots += nslots;
  blk_n = 0;
  return 0;
}

// One page of frame pfn, from kernel memory at src, into the run.
static int
put_page(uint64 pfn, const void *src)
{
  if (blk_n && (blk_pfn + blk_n != pfn || blk_n == HIB_RUN_MAX)) {
    int e = blk_flush();
    if (e)
      return e;
  }
  if (!blk_n)
    blk_pfn = pfn;
  memmove(blk_raw + blk_n * PGSIZE, src, PGSIZE);
  blk_n++;
  return 0;
}

static void
release_slots(uint64 from_run)
{
  for (uint64 i = from_run; i < nruns; i++) {
    struct hib_run *r = run_at(i);
    for (uint64 k = 0; k < run_slots(r); k++)
      swap_free(area, r->slot + k);
  }
}

static void
free_runs(void)
{
  pvec_free(&runv);
  nruns = 0;
}

static void
free_copies(void)
{
  for (uint64 i = 0; i < ncopies; i++)
    kfree(COPY(i));
  ncopies = 0;
  pvec_free(&copies);
  pvec_free(&cpfn);
}

// --- counting -------------------------------------------------------------------------

struct counter { uint64 ram, free, stable; };

static void
count_page(void *ctx, uint64 pfn)
{
  struct counter *c = ctx;
  c->ram++;
  if (pmap_test(&freemap, pfn))
    c->free++;
  else if (pmap_test(&smap, pfn))
    c->stable++;
}

static void
write_stable(void *ctx, uint64 pfn)
{
  int *err = ctx;
  if (*err || pmap_test(&freemap, pfn) || !pmap_test(&smap, pfn))
    return;
  *err = put_page(pfn, P2V(pfn * PGSIZE));
}

// Step 4, with interrupts off and every other processor stopped.
static void
copy_page(void *ctx, uint64 pfn)
{
  (void)ctx;
  if (pmap_test(&freemap, pfn))
    return;
  if (pmap_test(&smap, pfn) && pmap_test(&nrmap, pfn) && !pmap_test(&rmap, pfn))
    return;                              // written in step 2 and unchanged since
  copies_needed++;
  if (ncopied >= ncopies) {
    copy_overflow = 1;
    return;
  }
  memmove(COPY(ncopied), P2V(pfn * PGSIZE), PGSIZE);
  *pvec_at(&cpfn, ncopied) = pfn;
  ncopied++;
}

// --- the other processors ------------------------------------------------------------

static int
park_others(void)
{
  cpus_park = 1;
  uint64 deadline = rdtsc() + 2 * tsc_hz;
  for (;;) {
    int waiting = 0;
    for (int i = 0; i < ncpu; i++)
      if (i != boot_cpu && cpus[i].started && !cpus[i].parked)
        waiting++;
    if (!waiting)
      return 0;
    if (rdtsc() > deadline)
      return -EBUSY;
    yield();
  }
}

static void
unpark_others(void)
{
  cpus_park = 0;
}

// --- after the jump back: the hardware ---------------------------------------------

void
hib_resume_platform(void)
{
  // The processor's own state that hib_resume_entry did not put back. The TSS
  // descriptor is still marked busy from the last time it was loaded, and
  // ltr refuses a busy one.
  struct segdesc *gdt = (struct segdesc *)cpus[boot_cpu].local;
  ((uchar *)gdt)[SEG_TSS * 8 + 5] = (((uchar *)gdt)[SEG_TSS * 8 + 5] & 0xF0) | STS_T64A;
  ltr(SEG_TSS << 3);
  syscallinit();
  pat_init();
  enable_sse();

  // The TSC came out of reset at zero. Set it back to where it was when the
  // image was taken, so every timestamp the kernel holds still means what it
  // did -- CLOCK_MONOTONIC leaves out the time spent off, as on Linux -- and
  // have each other processor do the same when it starts (mpenter).
  uint64 now = rdtsc();
  hib_tsc_delta = hib_ctx.tsc - now;
  wrmsr(0x10, rdtsc() + hib_tsc_delta);

  lapicinit();
  outb(0x21, 0xFF);                       // the 8259s: the firmware may have
  outb(0xA1, 0xFF);                       // unmasked them; the I/O APIC is ours
  ioapic_resume();
  uart_resume();

  pci_restore_all();
  acpi_resume();
  pci_resume_drivers();
  ps2_resume();

  time_init();                            // the wall clock, from the RTC again
}

// --- the whole thing ---------------------------------------------------------------

static void
cleanup(int keep_slots_from)
{
  if (keep_slots_from >= 0)
    release_slots((uint64)keep_slots_from);
  free_runs();
  free_copies();
  blk_release();
  pmap_free(&freemap);
  pmap_free(&smap);
  pmap_free(&nrmap);
  pmap_free(&rmap);
  if (sw) {
    acquire(&swaplock);
    sw->hibernating = 0;
    release(&swaplock);
  }
  sw = 0;
  area = -1;
}

static int
pick_area(uint64 need)
{
  int best = -1;
  acquire(&swaplock);
  for (int i = 0; i < NSWAP; i++) {
    struct swapdev *s = &swapdevs[i];
    if (!s->used || s->draining)
      continue;
    if (best < 0 || s->nslots - s->inuse > swapdevs[best].nslots - swapdevs[best].inuse)
      best = i;
  }
  if (best >= 0 && swapdevs[best].nslots - swapdevs[best].inuse < need)
    best = -2;
  if (best >= 0)
    swapdevs[best].hibernating = 1;
  release(&swaplock);
  return best;
}

static void
build_id(struct hib_header *h)
{
  // The ELF note: namesz, descsz, type, "GNU\0", then the ID.
  uint32 *n = (uint32 *)__build_id_note;
  uint32 descsz = n[1];
  if (n[0] == 4 && n[2] == 3 && descsz <= sizeof h->build_id) {
    memmove(h->build_id, (char *)(n + 3) + 4, descsz);
    h->build_id_len = descsz;
  }
}

// The fail paths' messages, for /sys/power/last_hibernate and the log.
#define FAIL(msg, err) do { hib_last_error = msg; r = err; goto out; } while (0)

int
hibernate(void)
{
  int r = 0;
  int s_written = 0, frozen = 0, barrier = 0, parked = 0;
  struct proc *me = myproc();
  if (!me)
    return -EINVAL;
  r = swapout_pause();
  if (r < 0)
    return r;
  hib_last_error = "";
  if (!font_pa) {
    font_pa = *(volatile uint64 *)P2V(SCHBOOT_FONT_ADDR);
    font_len = *(volatile uint32 *)P2V(SCHBOOT_FONT_LEN);
  }
  dma_bounds(&dma_lo, &dma_hi);

  klog("PM: hibernation entry\n");
  proc_pin(boot_cpu);

  power_freeze();
  frozen = 1;
  // A moment for what was running to reach a stop.
  for (int i = 0; i < 20; i++)
    yield();

  schfs_ksync_all();
  fat_ksync_all(0);
  for (char *pg; (pg = pagecache_reclaim()); )
    kfree(pg);
  pci_save_all();

  uint64 npfn = phystop / PGSIZE;
  if (font_pa + font_len > phystop)
    npfn = (font_pa + font_len + PGSIZE - 1) / PGSIZE;
  if (pmap_new(&freemap, npfn) < 0 || pmap_new(&smap, npfn) < 0 ||
      pmap_new(&nrmap, npfn) < 0 || pmap_new(&rmap, npfn) < 0)
    FAIL("no memory for the page maps", -ENOMEM);

  // Step 2's set: what programs have mapped, now. Watch who runs from here.
  hib_epoch++;
  if (hib_epoch == 0)
    hib_epoch = 1;
  uint epoch = hib_epoch;
  {
    struct userwalk w = { &smap, &rmap, 0 };
    proc_foreach_user(user_space, &w, epoch);
  }

  // How much the copy in step 4 will need: what is in use and not written in
  // step 2, and a margin for what the kernel allocates meanwhile.
  kalloc_walk_free(set_free, &freemap);
  dma_walk_free(set_free, &freemap);
  struct counter c = { 0, 0, 0 };
  for_each_ram(count_page, &c);
  uint64 kernel_pages = c.ram - c.free - c.stable;
  ncopies = kernel_pages + kernel_pages / 8 + 4096;
  uint64 need_slots = c.stable + ncopies + 64;
  klog("PM: %lu pages of memory in use: %lu of programs, about %lu of the kernel\n",
       c.ram - c.free, c.stable, kernel_pages);

  area = pick_area(need_slots);
  if (area == -1)
    FAIL("no swap area (swapon one first)", -ENODEV);
  if (area == -2) {
    area = -1;
    FAIL("the swap area is too small for this much memory", -ENOSPC);
  }
  sw = &swapdevs[area];

  // The copies' pages now, while sleeping is still allowed.
  if (ncopies * PGSIZE > kalloc_free_bytes())
    FAIL("not enough free memory to copy the kernel's pages", -ENOMEM);
  uint64 want = ncopies;
  ncopies = 0;
  if (pvec_grow(&copies, want) < 0 || pvec_grow(&cpfn, want) < 0)
    FAIL("no memory for the copy list", -ENOMEM);
  for (uint64 i = 0; i < want; i++) {
    char *pg = kalloc();
    if (!pg)
      FAIL("not enough free memory to copy the kernel's pages", -ENOMEM);
    *pvec_at(&copies, i) = (uint64)pg;
    ncopies++;
  }

  // Step 2.
  int werr = 0;
  total_pages = total_slots = 0;
  if (blk_alloc() < 0)
    FAIL("no memory for the write buffers", -ENOMEM);
  for_each_ram(write_stable, &werr);
  if (!werr)
    werr = blk_flush();
  if (werr)
    FAIL("could not write to the swap area", werr);
  s_written = 1;
  s_runs = nruns;

  // Step 3.
  blkdev_barrier_raise();
  barrier = 1;

  // Step 4. Taken again, with more room, when more changed than was
  // reserved for: programs that were asleep in the kernel when they were
  // frozen go on to the end of their system call, and every page of one that
  // runs has to be copied rather than trusted from step 2.
  int tries = 0;
again:
  if (park_others() < 0)
    FAIL("a processor would not stop", -EBUSY);
  parked = 1;

  pushcli();
  pmap_clear(&freemap);
  pmap_clear(&nrmap);
  pmap_clear(&rmap);
  kalloc_walk_free(set_free, &freemap);
  dma_walk_free(set_free, &freemap);
  mark_scratch();
  {
    struct userwalk w = { &nrmap, &rmap, 0 };
    proc_foreach_user(user_space, &w, epoch);
  }
  ncopied = 0;
  copy_overflow = 0;
  copies_needed = 0;

  if (hib_save(&hib_ctx) == 0) {
    for_each_ram(copy_page, 0);
    popcli();
  } else {
    // ---- resumed: the loader put the image back and jumped here ----
    hib_resume_platform();
    popcli();
    klog("PM: resumed from hibernation\n");
    unpark_others();
    smp_restart();
    // What this pass had allocated is in the restored memory, as allocated;
    // the image's own slots were taken after the copy and are already free
    // in the restored map -- except step 2's.
    hib_epoch = 0;
    release_slots(0);
    free_runs();
    free_copies();
    blk_release();
    pmap_free(&freemap);
    pmap_free(&smap);
    pmap_free(&nrmap);
    pmap_free(&rmap);
    acquire(&swaplock);
    sw->hibernating = 0;
    release(&swaplock);
    sw = 0;
    area = -1;
    blkdev_barrier_lower();

    struct vt *v = vt_current();
    if (v && v->kdmode == KD_TEXT) {
      gfx_screen_reset();
      vt_repaint(v);
      gfx_flush();
    }
    drm_resume();
    proc_pin(-1);
    swapout_resume();
    power_thaw();
    return 0;
  }

  if (copy_overflow) {
    unpark_others();
    parked = 0;
    if (++tries >= 3)
      FAIL("memory use kept growing while hibernating; try again", -EAGAIN);
    uint64 more = copies_needed - ncopies + copies_needed / 16 + 1024;
    klog("PM: %d more pages changed than expected; reserving more and trying again\n",
         (int)(copies_needed - ncopies));
    if (more * PGSIZE > kalloc_free_bytes())
      FAIL("not enough free memory to copy the kernel's pages", -ENOMEM);
    if (pvec_grow(&copies, ncopies + more) < 0 || pvec_grow(&cpfn, ncopies + more) < 0)
      FAIL("no memory for the copy list", -ENOMEM);
    for (uint64 i = 0; i < more; i++) {
      char *pg = kalloc();
      if (!pg)
        FAIL("not enough free memory to copy the kernel's pages", -ENOMEM);
      *pvec_at(&copies, ncopies) = (uint64)pg;
      ncopies++;
    }
    goto again;
  }

  // Step 5. The other processors stay stopped: nothing is to change now that
  // would matter, and the next thing is the power going off.
  for (uint64 i = 0; i < ncopied && !werr; i++)
    werr = put_page(*pvec_at(&cpfn, i), COPY(i));
  if (!werr)
    werr = blk_flush();
  if (werr)
    FAIL("could not write to the swap area", werr);

  // The table, in consecutive slots.
  uint64 tbytes = nruns * sizeof(struct hib_run);
  uint64 tpages = (tbytes + PGSIZE - 1) / PGSIZE;
  uint64 tslot = take_slots(tpages);
  if (!tslot)
    FAIL("no room in the swap area for the image's table", -ENOSPC);

  uint64 tsum = HIB_SUM_INIT;
  for (uint64 p = 0; p < tpages; p++) {
    char *pg = kalloc();
    if (!pg)
      FAIL("no memory", -ENOMEM);
    memset(pg, 0, PGSIZE);
    uint64 first = p * (PGSIZE / sizeof(struct hib_run));
    for (uint64 i = 0; i < PGSIZE / sizeof(struct hib_run) && first + i < nruns; i++)
      ((struct hib_run *)pg)[i] = *run_at(first + i);
    tsum = hib_sum(tsum, pg, PGSIZE);
    int e = swap_io(sw, tslot + p, pg, 1, 1);
    kfree(pg);
    if (e < 0)
      FAIL("could not write to the swap area", -EIO);
  }

  // The header last: until it is written this is an ordinary swap area.
  uchar *hp = (uchar *)kalloc();
  if (!hp)
    FAIL("no memory", -ENOMEM);
  if (swap_io(sw, 0, hp, 1, 0) < 0) {
    kfree((char *)hp);
    FAIL("could not read the swap header", -EIO);
  }
  struct hib_header *h = (struct hib_header *)hp;
  memset(h, 0, sizeof *h);
  h->magic = HIB_MAGIC;
  h->version = HIB_VERSION;
  h->size = sizeof *h;
  build_id(h);
  h->resume_entry = (uint64)hib_resume_entry;
  h->table_slot = tslot;
  h->table_pages = tpages;
  h->nruns = nruns;
  h->table_sum = tsum;
  h->npages = total_pages;
  h->nslots = total_slots;
  h->fw_sum = *(volatile uint64 *)P2V(SCHBOOT_FW_SUM);
  h->rsdp = *(volatile uint64 *)P2V(SCHBOOT_RSDP_ADDR);
  h->fb_base = *(volatile uint64 *)P2V(SCHBOOT_FB_BASE);
  h->fb_width = *(volatile uint32 *)P2V(SCHBOOT_FB_WIDTH);
  h->fb_height = *(volatile uint32 *)P2V(SCHBOOT_FB_HEIGHT);
  h->fb_stride = *(volatile uint32 *)P2V(SCHBOOT_FB_STRIDE);
  uint64 now_s;
  wallclock(&now_s, 0);
  h->written_at = now_s;
  h->header_sum = 0;
  h->header_sum = hib_sum(HIB_SUM_INIT, h, sizeof *h);
  memmove(hp + 4086, HIB_SWAP_MAGIC, 10);
  int e = swap_io(sw, 0, hp, 1, 1);
  kfree((char *)hp);
  if (e < 0)
    FAIL("could not write the image header", -EIO);
  blkdev_flush(sw->dev);

  klog("PM: image written: %lu pages in %lu slots (%lu%%), %lu runs; powering off\n",
       total_pages, total_slots + tpages, total_pages ? (total_slots + tpages) * 100 / total_pages : 0,
       nruns);
  if (hib_mode_reboot) {
    acpi_reboot();
    outb(0xCF9, 0x06);
    outb(0x64, 0xFE);
  } else {
    acpi_poweroff();
    acpi_poweroff_now();
  }
  // Power going off is not instant: the request is a register write, and the
  // machine -- QEMU, and real boards too -- runs on for a while after it.
  // Only a machine still on ten seconds later did not go off.
  for (int i = 0; i < 100; i++)
    microdelay(100000);
  // Still here: the machine would not go off. The image stays valid, and the
  // running system carries on; the next boot will resume it, which is the
  // state the machine is in now anyway... except that it is not -- whatever
  // happens from here is lost then. Spoil the image instead.
  {
    uchar *pg = (uchar *)kalloc();
    if (pg && swap_io(sw, 0, pg, 1, 0) == 0) {
      memmove(pg + 4086, "SWAPSPACE2", 10);
      swap_io(sw, 0, pg, 1, 1);
      blkdev_flush(sw->dev);
    }
    if (pg)
      kfree((char *)pg);
  }
  FAIL("the machine did not power off", -EIO);

out:
  if (r < 0)
    klog("PM: hibernation failed: %s\n", hib_last_error);
  hib_epoch = 0;
  if (parked)
    unpark_others();
  if (barrier)
    blkdev_barrier_lower();
  cleanup(s_written || nruns ? 0 : -1);
  proc_pin(-1);
  swapout_resume();
  if (frozen)
    power_thaw();
  return r;
}

// Whether "disk" is offered: a swap area is on, and this kernel was started by
// the UEFI loader, which is what resumes an image.
int
hib_possible(void)
{
  if (*(volatile uint32 *)P2V(SCHBOOT_EFI_FLAG) != SCHBOOT_EFI_MAGIC &&
      !hib_ctx.cr3)
    return 0;
  uint64 t, f;
  swap_totals(&t, &f);
  return t > 0;
}
