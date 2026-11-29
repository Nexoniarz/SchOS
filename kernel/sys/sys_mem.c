#include "core/types.h"
#include "core/defs.h"
#include "arch/x86.h"
#include "gfx/gfx.h"
#include "core/param.h"
#include "uapi/stat.h"
#include "uapi/fcntl.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "core/syscall.h"
#include "uapi/errno.h"
#include "core/uaccess.h"
#include "uapi/posix.h"
#include "fs/pagecache.h"
#include "dev/swap.h"
#include "dev/pciuser.h"

extern int mappages(pml4e_t *pgdir, void *va, uint64 size, uint64 pa, int perm);

/* MAP_* and PROT_* now live in include/uapi/posix.h, so userspace and the kernel
   compare the same numbers. */

// Reject user mapping requests that fall outside user space. Without this,
// MAP_FIXED at an arbitrary address could create user-accessible PTEs over
// (or vm_unmap_range/kfree pages belonging to) the kernel half of the
// address space.
static int
bad_user_range(uint64 va, uint64 length)
{
    return length == 0 || va + length < va || va + length > KERNBASE;
}

// Anonymous memory -- pages this process owns outright, with no segment or
// device behind them. These are the only mappings that may be merged, trimmed
// or split, because for them the page table is the whole truth: fork copies
// and munmap frees whatever is present in a range and skips the holes.
static int
vma_anon(const struct vma *v)
{
    return v->used && !v->no_free && v->shmid < 0;
}

static struct spinlock faultlock = { .name = "vmfault" };

// The lock under which a user page table entry changes from missing to
// present, and -- in kernel/core/swapout.c -- from present to out in a swap
// area and back. Shared with the swapper through these two.
void
fault_lock(void)
{
    acquire(&faultlock);
}

void
fault_unlock(void)
{
    release(&faultlock);
}

void
fault_wait(void *chan)
{
    sleep(chan, &faultlock);
}

// --- the kernel writing into user memory ---------------------------------
//
// CR0.WP is set: the kernel's own stores obey a page's write bit, as the
// program's do. Two things follow.
//
// A syscall told to write into read-only memory faults in the kernel. It used
// to succeed silently, with WP clear, and that is kept: kernel_write_fixup()
// makes the page writable for the rest of the syscall and kernel_write_restore()
// makes it read-only again on the way out. Linux answers EFAULT through an
// exception table; this keeps the old answer without the old danger.
//
// The danger was the page cache. A page of a file mapped read-only is one copy
// for the whole machine (kernel/fs/pagecache.c); a write into it would land in
// every process's copy. So before the kernel writes into such a page -- through
// a fault here, or through the direct map, which the write bit cannot stop
// (copyout, uva2ka_w) -- the page is swapped for a private copy.

// The cached page mapped read-only at va, swapped for a private copy. 0 when
// there was none to swap, or it is done; -1 when there is no memory.
int
cache_page_private(pml4e_t *pgdir, uint64 va)
{
    va = PGROUNDDOWN(va);
    pte_t *pte = walkpte(pgdir, (void *)va);
    pte_t e = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
    if (!(e & PTE_P) || (e & PTE_W))
        return 0;
    uint64 pa = PTE_ADDR(e);
    if (!pagecache_is_pa(pa))
        return 0;
    char *mem = kalloc();
    if (!mem)
        return -1;
    memmove(mem, (char *)P2V(pa), PGSIZE);
    fault_lock();
    e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    if (!(e & PTE_P) || PTE_ADDR(e) != pa) {
        // Another thread made a private copy first.
        release(&faultlock);
        kfree(mem);
        return 0;
    }
    *pte = (e & ~PTE_ADDR(e)) | V2P(mem);
    invlpg((void *)va);
    release(&faultlock);
    pagecache_unmap_pa(pa);
    tlb_after_unmap(pgdir);
    return 0;
}

// A kernel store faulted on a present, read-only user page. 0 when it can
// retry; -1 for a fault that is real.
int
kernel_write_fixup(uint64 va)
{
    struct proc *p = myproc();
    if (!p || !p->pgdir)
        return -1;
    va = PGROUNDDOWN(va);
    pte_t *pte = walkpte(p->pgdir, (void *)va);
    pte_t e = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
    // A stale read-only TLB entry may have faulted as eviction began.
    if (pte_is_swap(e))
        return vm_fault(va);
    if (!(e & PTE_P))
        return -1;
    if (e & PTE_W)
        return 0;
    if (cache_page_private(p->pgdir, va) < 0)
        return -1;
    fault_lock();
    e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    if (!(e & PTE_P)) {
        fault_unlock();
        return pte_is_swap(e) ? vm_fault(va) : -1;
    }
    __atomic_fetch_or(pte, (pte_t)PTE_W, __ATOMIC_SEQ_CST);
    fault_unlock();
    invlpg((void *)va);
    // Remembered, to be made read-only again. Past sixteen in one syscall the
    // page stays writable: the program's own memory, its own business.
    if (p->nwp < (int)(sizeof(p->wp_va) / sizeof(p->wp_va[0])))
        p->wp_va[p->nwp++] = va;
    return 0;
}

void
kernel_write_restore(void)
{
    struct proc *p = myproc();
    if (!p || p->nwp == 0)
        return;
    for (int i = 0; i < p->nwp; i++) {
        pte_t *pte = p->pgdir ? walkpte(p->pgdir, (void *)p->wp_va[i]) : 0;
        if (!pte)
            continue;
        fault_lock();
        pte_t e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
        if (e & PTE_P) {
            __atomic_fetch_and(pte, ~(pte_t)PTE_W, __ATOMIC_SEQ_CST);
            invlpg((void *)p->wp_va[i]);
        } else if (pte_is_swap(e)) {
            __atomic_fetch_and(pte, ~(pte_t)PTE_SWAP_W, __ATOMIC_SEQ_CST);
        }
        fault_unlock();
    }
    p->nwp = 0;
}

// --- the table of records -----------------------------------------------
//
// NVMA_INLINE records live in struct mm; past them, a page of VMA_PER_PG at a
// time, taken when the inline ones are full and given back with the address
// space (include/core/proc.h).

struct vma vma_none = { .shmid = -1 };    // what an absent record reads as

struct vma *
vma_slot(struct mm *m, int i)
{
    if (i < 0 || i >= NVMA)
        return 0;
    if (i < NVMA_INLINE)
        return &m->vma_inline[i];
    int pg = (i - NVMA_INLINE) / VMA_PER_PG;
    if (!m->vmapg[pg]) {
        struct vma *v = (struct vma *)kalloc();
        if (!v)
            return 0;
        memset(v, 0, PGSIZE);
        for (int k = 0; k < VMA_PER_PG; k++)
            v[k].shmid = -1;
        m->vmapg[pg] = v;
        int end = NVMA_INLINE + (pg + 1) * VMA_PER_PG;
        if (m->vma_end < end)
            m->vma_end = end;
    }
    return vma_at(m, i);
}

void
vma_pages_free(struct mm *m)
{
    for (int pg = 0; pg < NVMA_PAGES; pg++)
        if (m->vmapg[pg]) {
            kfree((char *)m->vmapg[pg]);
            m->vmapg[pg] = 0;
        }
    m->vma_end = NVMA_INLINE;
}

static struct vma *
vma_free_slot(struct proc *p)
{
    // The pages already taken first; a new one only when they are all in use.
    for (int i = 0; i < NVMA; i++) {
        if (i >= vma_end(p->mm) && i < NVMA_INLINE)
            continue;
        if (!VMA(p->mm, i).used) {
            struct vma *v = vma_slot(p->mm, i);
            if (!v)
                return 0;
            v->ip = 0;
            v->foff = 0;
            v->shared = 0;
            return v;
        }
    }
    return 0;
}

// Record [va, va+len) as anonymous memory.
//
// Every mapping used to take a slot of its own, so a process could hold NVMA
// of them and no more -- and zsh takes one per 16 KB heap block, so splitting
// 30000 words into an array failed after 4 MB of heap with a silent exit 1.
// Addresses come from a bump allocator, so a new mapping almost always starts
// where the last one ended, and it extends that one instead. Linux merges
// neighbouring anonymous mappings for the same reason.
static int
vma_note_anon(struct proc *p, uint64 va, uint64 len)
{
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        // Never onto a file's record: its offset would carry on into the
        // new range, and memory that should read as zeroes would read as
        // whatever the file holds there.
        if (vma_anon(v) && !v->ip && v->addr + v->length == va) {
            v->length += len;
            return 0;
        }
    }
    struct vma *v = vma_free_slot(p);
    if (!v)
        return -ENOMEM;
    v->addr = va; v->length = len; v->used = 1;
    v->no_free = 0; v->shmid = -1; v->never_write = 0;
    v->ip = 0; v->foff = 0;
    return 0;
}

// --- file mappings, read on demand ----------------------------------------
//
// A private mapping of a regular file is recorded, not read: vm_fault() reads
// each page from the file the first time it is touched. Records of the same
// file at contiguous offsets merge, so musl's way of loading a library -- the
// whole span mapped once, each segment mapped over it with MAP_FIXED -- ends
// as one or two records rather than a handful per library.

// Record [va, va+len) as `ip` from file offset `foff`, MAP_SHARED or not.
// 0 or -ENOMEM.
static int
vma_note_file(struct proc *p, uint64 va, uint64 len, struct inode *ip, uint64 foff, int shared)
{
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (!vma_anon(v) || v->ip != ip || v->shared != shared)
            continue;
        if (v->addr + v->length == va && v->foff + v->length == foff) {
            v->length += len;
            return 0;
        }
        if (va + len == v->addr && foff + len == v->foff) {
            v->addr = va; v->foff = foff; v->length += len;
            return 0;
        }
    }
    struct vma *v = vma_free_slot(p);
    if (!v)
        return -ENOMEM;
    v->addr = va; v->length = len; v->used = 1;
    v->no_free = 0; v->shmid = -1; v->never_write = 0;
    v->ip = idup(ip); v->foff = foff; v->shared = shared;
    return 0;
}

// The files behind writable shared mappings that [addr, addr+len) touches,
// each held, so their pages can be written back once the range is unmapped
// -- unmapping first is what marks a page as needing it (pagecache_unmap_pa).
#define MAXFLUSH 16
static int
shared_files(struct proc *p, uint64 addr, uint64 len, struct inode **out)
{
    int n = 0;
    for (int i = 0; i < vma_end(p->mm) && n < MAXFLUSH; i++) {
        struct vma *v = &VMA(p->mm, i);
        if (!v->used || !v->ip || v->shared != 2 ||
            addr >= v->addr + v->length || addr + len <= v->addr)
            continue;
        int seen = 0;
        for (int k = 0; k < n; k++)
            seen |= out[k] == v->ip;
        if (!seen)
            out[n++] = idup(v->ip);
    }
    return n;
}

static int
flush_files(struct inode **v, int n)
{
    int error = 0;
    for (int i = 0; i < n; i++) {
        int rc = pagecache_flush(v[i]);
        if (rc < 0 && !error)
            error = rc;
        iput(v[i]);
    }
    return error;
}

// Whether va lies in a MAP_SHARED file mapping of the running process. For
// vm_protect_range(), which must not give a private mapping write access to
// a page of the cache.
int
vma_shared_at(uint64 va)
{
    struct proc *p = myproc();
    if (!p || !p->mm)
        return 0;
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (v->used && v->ip && v->addr <= va && va < v->addr + v->length)
            return v->shared == 2;      // shared through a writable descriptor
    }
    return 0;
}

// Take [va, va+len) out of every record of ordinary memory it touches,
// splitting one it falls in the middle of, keeping each piece's file offset
// right. With no slot for a split, the record keeps covering the hole, which
// for anonymous memory is harmless (fork and munmap skip absent pages).
static void
vma_carve(struct proc *p, uint64 addr, uint64 length)
{
    uint64 end = addr + length;
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (!vma_anon(v))
            continue;
        uint64 vs = v->addr, ve = v->addr + v->length;
        if (end <= vs || addr >= ve)
            continue;
        if (addr <= vs && end >= ve) {
            if (v->ip)
                iput(v->ip);
            v->used = v->addr = v->length = 0;
            v->ip = 0; v->foff = 0;
        } else if (addr <= vs) {
            if (v->ip)
                v->foff += end - vs;
            v->addr = end;
            v->length = ve - end;
        } else if (end >= ve) {
            v->length = addr - vs;
        } else {
            struct vma *w = vma_free_slot(p);
            if (w) {
                w->addr = end; w->length = ve - end; w->used = 1;
                w->no_free = 0; w->shmid = -1; w->never_write = 0;
                w->ip = v->ip ? idup(v->ip) : 0;
                w->foff = v->ip ? v->foff + (end - vs) : 0;
                w->shared = v->shared;
                v->length = addr - vs;
            }
        }
    }
}

// Device and DMA memory: a BAR or a /dev/pci DMA block, or a second mapping of
// one. Pages that are not this process's to free, in a record that can be cut
// like an anonymous one -- unlike the framebuffer (pinned as a whole) and a
// shared segment (detached as a whole).
static int
vma_device(const struct vma *v)
{
    return v->used && v->no_free && v->no_free != VMA_FRAMEBUFFER &&
           v->shmid < 0 && !v->ip;
}

// Take [addr, addr+length) out of every device mapping it touches: the PTEs
// go without the pages going to kfree(), and the record is trimmed or split.
// LKL unmaps a page at a time out of a run it mapped at once (its vmalloc),
// and a MAP_FIXED over a DMA block used to free the block into the page
// allocator while the arena still owned it. -ENOMEM, with nothing changed,
// when a split needs a record there is no room for.
static int
vma_carve_device(struct proc *p, uint64 addr, uint64 length)
{
    uint64 end = addr + length;
    int splits = 0;

    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (vma_device(v) && addr > v->addr && end < v->addr + v->length)
            splits++;
    }
    // Records do not overlap, so at most one is split: one free slot.
    if (splits && !vma_free_slot(p))
        return -ENOMEM;
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (!vma_device(v))
            continue;
        uint64 vs = v->addr, ve = v->addr + v->length;
        if (end <= vs || addr >= ve)
            continue;
        uint64 a = addr > vs ? addr : vs, b = end < ve ? end : ve;
        vm_unmap_norelease(p->pgdir, a, b - a);
        if (addr <= vs && end >= ve) {
            v->used = v->addr = v->length = 0;
            v->no_free = 0;
            v->shmid = -1;
        } else if (addr <= vs) {
            v->addr = end;
            v->length = ve - end;
        } else if (end >= ve) {
            v->length = addr - vs;
        } else {
            struct vma *w = vma_free_slot(p);
            if (!w)
                return -ENOMEM; // counted above; cannot happen
            *w = *v;
            w->addr = end;
            w->length = ve - end;
            v->length = addr - vs;
        }
    }
    return 0;
}

// Nothing recorded and nothing mapped anywhere in [va, va+len).
static int
range_free(struct proc *p, uint64 va, uint64 len)
{
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (v->used && va < v->addr + v->length && v->addr < va + len)
            return 0;
    }
    for (uint64 a = va; a < va + len; a += PGSIZE) {
        pte_t *pte = walkpte(p->pgdir, (void *)a);
        // A swap entry still occupies the address.
        pte_t e = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
        if ((e & (PTE_P | PTE_U)) == (PTE_P | PTE_U) || pte_is_swap(e))
            return 0;
    }
    return 1;
}

// Where a new mapping of `len` goes.
//
// Fresh addresses from the bump pointer, except for memory that can merge:
// that goes straight after an anonymous mapping whose end has room, so it
// extends the record rather than taking a slot. Without this a slot was
// spent each time the record that ended at the bump pointer had been trimmed,
// and every time munmap split one -- and musl's malloc frees 32 KB pieces out
// of the middle of larger ones all day. apk ran out of NVMA slots within a
// second of starting to install, with 780 MB free, and said "Out of memory".
// It also gives freed address space back, which the bump pointer never did.
static uint64
mmap_va(struct proc *p, uint64 len, int mergeable)
{
    if (p->mm->mmap_next == 0)
        p->mm->mmap_next = 0x40000000;
    if (mergeable) {
        for (int i = 0; i < vma_end(p->mm); i++) {
            struct vma *v = &VMA(p->mm, i);
            uint64 e = v->addr + v->length;
            if (vma_anon(v) && e >= 0x40000000 && e + len <= p->mm->mmap_next &&
                range_free(p, e, len))
                return e;
        }
    }
    uint64 va = p->mm->mmap_next;
    if (bad_user_range(va, len))
        return 0;
    p->mm->mmap_next += len;
    return va;
}

// --- protection --------------------------------------------------------------
//
// mprotect() used to be `return 0`, and PROT_NONE in mmap() reserved memory
// that became read-write the first time it was touched. So musl's guard page
// below every thread stack guarded nothing -- a thread that overflowed its
// stack wrote into whatever lay beneath -- RELRO left relocated data writable,
// and a JIT's read-only code could be overwritten.
//
// mm->prot records every range that is not plain read-write; a page that is
// present carries the same answer in its PTE (vm_protect_range() in vm.c),
// and a page that is not yet there gets it from vm_fault(). PROT_EXEC is
// enforced too, through NX (vm.c): memory that did not ask to run cannot.
//
// The default, and the one thing not recorded, is read-write and not
// executable -- what anonymous memory and a data mapping are on Linux.

#define PROT_RW (PROT_READ | PROT_WRITE)

// The record lives in pages taken as they are needed (mm->protpg), because the
// number of ranges is the number of things a program has loaded: every shared
// library brings its code, its read-only data and its RELRO, and they cannot
// merge with each other. A fixed table of 128 ran out inside Xorg once read-only
// and read-execute became different answers -- loading Mesa failed with "Out of
// memory" -- and a fixed table big enough for a browser's 150 libraries would
// cost every process slot its share whether it loaded one library or none.
#define PROT_PER_PG ((int)(PGSIZE / sizeof(struct prot_range)))
#define NPROT       (NPROTPG * PROT_PER_PG)     // 1360

static struct prot_range *
pr(struct mm *m, int i)
{
    return &m->protpg[i / PROT_PER_PG][i % PROT_PER_PG];
}

// Room for `more` ranges beyond those recorded: 0, or -ENOMEM.
static int
prot_reserve(struct mm *m, int more)
{
    int want = m->nprot + more;
    if (want > NPROT)
        return -ENOMEM;
    for (int pg = 0; pg * PROT_PER_PG < want; pg++)
        if (!m->protpg[pg] && (m->protpg[pg] = (struct prot_range *)kalloc()) == 0)
            return -ENOMEM;
    return 0;
}

// Give the pages back, at the end of an address space (mm_put()).
void
prot_free(struct mm *m)
{
    for (int pg = 0; pg < NPROTPG; pg++)
        if (m->protpg[pg]) {
            kfree((char *)m->protpg[pg]);
            m->protpg[pg] = 0;
        }
    m->nprot = 0;
}

// fork(): the child's record is a copy of the parent's. 0, or -ENOMEM.
int
prot_copy(struct mm *dst, struct mm *src)
{
    dst->nprot = 0;
    if (prot_reserve(dst, src->nprot) < 0)
        return -ENOMEM;
    for (int i = 0; i < src->nprot; i++)
        *pr(dst, i) = *pr(src, i);
    dst->nprot = src->nprot;
    return 0;
}

// What user code may do at va: some of PROT_READ, PROT_WRITE and PROT_EXEC.
static int
prot_at(struct mm *m, uint64 va)
{
    for (int i = 0; i < m->nprot; i++) {
        struct prot_range *r = pr(m, i);
        if (va >= r->addr && va - r->addr < r->len)
            return r->prot;
    }
    return PROT_RW;
}

// May the running process write at `va`, as far as what it mapped says?
// copy_to_user and access_ok_write ask this, so that a syscall told to write
// into memory the program made read-only says EFAULT, as Linux does, instead
// of writing through. A page that is read-only for the kernel's own reasons
// -- shared with the page cache, or copy-on-write -- belongs to a writable
// range and is answered yes; the copy routines make it private first.
int
user_may_write(uint64 va)
{
    struct proc *p = myproc();
    if (!p || !p->mm)
        return 1;
    return (prot_at(p->mm, va) & PROT_WRITE) != 0;
}

// The protection x86 can give: write implies read, and execute alone is
// readable.
static int
prot_effective(int prot)
{
    int p = prot & (PROT_RW | PROT_EXEC);
    if (p & (PROT_WRITE | PROT_EXEC))
        p |= PROT_READ;
    return p;
}

// Forget [va, va+len): trim the ranges it touches, split the one it falls in
// the middle of. When a split needs a slot there is not, the whole range is
// dropped and its pages opened up again: losing a guard is better than a
// program failing because it asked for more access than it had.
static void
prot_forget(struct mm *m, uint64 va, uint64 len)
{
    uint64 end = va + len;
    for (int i = 0; i < m->nprot; i++) {
        struct prot_range *r = pr(m, i);
        uint64 rs = r->addr, re = r->addr + r->len;
        if (end <= rs || va >= re)
            continue;
        if (va <= rs && end >= re) {
            *r = *pr(m, --m->nprot);
            i--;
        } else if (va <= rs) {
            r->addr = end; r->len = re - end;
        } else if (end >= re) {
            r->len = va - rs;
        } else if (prot_reserve(m, 1) == 0) {
            struct prot_range *n = pr(m, m->nprot);
            n->addr = end;
            n->len  = re - end;
            n->prot = r->prot;
            m->nprot++;
            r->len = va - rs;
        } else {
            vm_protect_range(m->pgdir, rs, re - rs, PROT_RW);
            *r = *pr(m, --m->nprot);
            i--;
        }
    }
}

// Record [va, va+len) as `prot`, which is not PROT_RW, after prot_forget() has
// cleared the way. Joins a neighbour with the same protection rather than
// taking a slot, which is what keeps a JIT's reservation one range as it is
// opened up and closed down piece by piece. -ENOMEM when there is no slot.
static int
prot_note(struct mm *m, uint64 va, uint64 len, int prot)
{
    for (int i = 0; i < m->nprot; i++) {
        struct prot_range *r = pr(m, i);
        if (r->prot != prot)
            continue;
        if (r->addr + r->len == va) { r->len += len; return 0; }
        if (va + len == r->addr)    { r->addr = va; r->len += len; return 0; }
    }
    if (prot_reserve(m, 1) < 0)
        return -ENOMEM;
    struct prot_range *n = pr(m, m->nprot);
    n->addr = va;
    n->len  = len;
    n->prot = prot;
    m->nprot++;
    return 0;
}

// Set [va, va+len) to `prot` in the record and in the page tables.
static int
prot_set(struct mm *m, uint64 va, uint64 len, int prot)
{
    prot = prot_effective(prot);
    if (prot != PROT_RW && prot_reserve(m, 2) < 0)
        return -ENOMEM;             // checked first, so nothing has changed yet
    prot_forget(m, va, len);
    if (prot != PROT_RW && prot_note(m, va, len, prot) < 0)
        return -ENOMEM;
    vm_protect_range(m->pgdir, va, len, prot);
    return 0;
}

// --- demand paging ---------------------------------------------------------
//
// Anonymous memory may be recorded without being backed: the page appears,
// zeroed, the first time it is touched -- by the program, through trap(), or
// by the kernel on its behalf, through uva2ka(). Large mappings are made this
// way, and so are the ones that say outright they will not all be used.
// WebKit reserves 4 GB of address space at start for its JIT and heaps and
// touches a sliver of it; backing all of it at mmap time failed with ENOMEM
// and Epiphany aborted. Go, Java and Firefox reserve the same way.
//
// fork and munmap already skip the holes in anonymous memory, so a page that
// was never touched is simply one they do not see, and a child that touches
// it gets zeroes -- which is what it would have read in the parent.

#define LAZY_MIN  (1024 * 1024)

static int
mmap_lazy(int prot, int flags, uint64 length)
{
    return (flags & MAP_NORESERVE) || prot == PROT_NONE || length >= LAZY_MIN;
}


// Back the page at va if it lies in this process's anonymous memory and is
// not there yet. 0 if it is there now, -1 if this is a real fault. Takes a
// spinlock and nothing that sleeps, so uva2ka() may call it from anywhere;
// the lock is what keeps two threads of one process from both mapping it.
char *shm_page_make(int id, int pg);

// A page of a memfd mapping that does not exist yet: made in the segment, so
// every process mapping it sees the same page, and mapped here. Past the end
// of the object it is a real fault, as on Linux (SIGBUS there, SIGSEGV here).
static int
shm_fault(struct proc *p, addr_t va)
{
    struct vma *v = 0;
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *c = &VMA(p->mm, i);
        if (c->used && c->shmid >= 0 && !c->ip && c->addr <= va && va < c->addr + c->length) {
            v = c;
            break;
        }
    }
    if (!v)
        return -1;
    int prot = prot_at(p->mm, va);
    if (prot == PROT_NONE)
        return -1;
    int writable = (prot & PROT_WRITE) && !v->never_write;
    char *mem = shm_page_make(v->shmid, (int)((v->foff + (va - v->addr)) / PGSIZE));
    if (!mem)
        return -1;
    fault_lock();
    pte_t *pte = walkpte(p->pgdir, (void *)va);
    if (pte && (*pte & PTE_P)) {
        int ours = (*pte & PTE_U) != 0;      // another thread mapped it first
        release(&faultlock);
        return ours ? 0 : -1;
    }
    if (mappages(p->pgdir, (void *)va, PGSIZE, V2P((uint64)mem),
                 writable ? PTE_W | PTE_U : PTE_U) < 0) {
        release(&faultlock);
        return -1;
    }
    if (nx_enabled && !(prot & PROT_EXEC)) {
        pte = walkpte(p->pgdir, (void *)va);
        *pte |= PTE_NX;
    }
    release(&faultlock);
    return 0;
}

int
vm_fault(addr_t va)
{
    struct proc *p = myproc();
    pte_t *pte;
    char *mem;
    int found = 0;

    struct inode *ip = 0;
    uint64 foff = 0;
    int shared = 0;

    if (!p || !p->mm || va >= KERNBASE)
        return -1;
    va = PGROUNDDOWN(va);
    // Out in a swap area (kernel/core/swapout.c). Before the records: a page of
    // the heap or the stack has none, and is swapped like any other.
    pte = walkpte(p->pgdir, (void *)va);
    pte_t e = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
    if (e & PTE_P)
        return (e & PTE_U) ? 0 : -1;
    if (pte_is_swap(e))
        return (e & PTE_SWAP_NOU) ? -1 : swapin_pte(p->pgdir, va);
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (vma_anon(v) && v->addr <= va && va < v->addr + v->length) {
            found = 1;
            if (v->ip) {
                ip = idup(v->ip);
                foff = v->foff + (va - v->addr);
                shared = v->shared;
            }
            break;
        }
    }
    if (!found)
        return shm_fault(p, va);
    // A guard page, or anything else made PROT_NONE, is a real fault however
    // lazily it was reserved; a read-only page appears read-only.
    int prot = prot_at(p->mm, va);
    if (prot == PROT_NONE) {
        if (ip)
            iput(ip);
        return -1;
    }
    // A page of a file mapping comes from the file, which means the disk,
    // which means sleeping. Not from under a spinlock -- the kernel touching
    // user memory while holding one: fileread() and filewrite() fault their
    // buffers in before they take any -- and not while this thread already
    // holds the file's own lock. Past the end of the file it stays zeroes.
    //
    // Through the page cache (kernel/fs/pagecache.c): a shared mapping gets the
    // file's page itself; a private one that is never written gets the copy
    // every process of its user shares; a private writable one gets a copy of
    // its own, made from the cached page rather than from the disk. One copy
    // for the whole machine: the kernel never writes into a read-only one
    // (kernel_write_fixup and cache_page_private above).
    int cached = 0;
    int writable = (prot & PROT_WRITE) != 0;
    if (ip) {
        if (mycpu()->ncli > 0 || holdingsleep(&ip->lock)) {
            iput(ip);
            return -1;
        }
        if (shared || !writable) {
            char *pg = pagecache_map(ip, foff / PGSIZE, shared == 2 && writable);
            if (pg) {
                mem = pg;
                cached = 1;
            } else if (shared == 2) {
                iput(ip);
                return -1;
            }
        }
        if (!cached) {
            if ((mem = kalloc()) == 0) {
                iput(ip);
                return -1;
            }
            memset(mem, 0, PGSIZE);
            char *pg = writable ? pagecache_map(ip, foff / PGSIZE, 0) : 0;
            if (pg) {
                memmove(mem, pg, PGSIZE);
                pagecache_unmap_pa(V2P((uint64)pg));
            } else {
                ilock(ip);
                int got = readi(ip, 0, (uint64)mem, foff, PGSIZE);
                iunlock(ip);
                if (got < 0) {
                    kfree(mem);
                    iput(ip);
                    return -1;
                }
            }
        }
        iput(ip);
    } else {
        if ((mem = kalloc_user()) == 0)
            return -1;
        memset(mem, 0, PGSIZE);
    }
    // A cached page is writable only through a shared mapping of a file open
    // for writing; anything else writing to it is the protection fault it is.
    int pte_w = cached ? (shared == 2 && writable) : writable;
    fault_lock();
    pte = walkpte(p->pgdir, (void *)va);
    if (pte && (*pte & PTE_P)) {
        // Another thread got here first, or the page was never missing and
        // this is a protection fault: either way, not ours to fix.
        int ours = (*pte & PTE_U) != 0;
        release(&faultlock);
        if (!cached || !pagecache_unmap_pa(V2P((uint64)mem)))
            kfree(mem);
        return ours ? 0 : -1;
    }
    if (pte && pte_is_swap(*pte)) {
        // Another thread made it, and the swapper took it, while this one was
        // reading: the page has contents, and they are in the swap area.
        release(&faultlock);
        if (!cached || !pagecache_unmap_pa(V2P((uint64)mem)))
            kfree(mem);
        return swapin_pte(p->pgdir, va);
    }
    if (mappages(p->pgdir, (void *)va, PGSIZE, V2P((uint64)mem),
                 pte_w ? PTE_W | PTE_U : PTE_U) < 0) {
        release(&faultlock);
        if (!cached || !pagecache_unmap_pa(V2P((uint64)mem)))
            kfree(mem);
        return -1;
    }
    if (nx_enabled && !(prot & PROT_EXEC)) {
        pte = walkpte(p->pgdir, (void *)va);
        *pte |= PTE_NX;
    }
    release(&faultlock);
    return 0;
}

// Record [va, va+len) as anonymous memory wherever no mapping already covers
// it, for a MAP_FIXED that may land anywhere: inside an earlier mapping, across
// the end of one, or in a gap. Below sz is the program image and its heap,
// which fork copies as [0, sz) and needs no record -- a second one there would
// have fork map those pages twice.
static int
vma_cover_anon(struct proc *p, uint64 va, uint64 len)
{
    uint64 cur = va, end = va + len;

    if (cur < PGROUNDUP(p->sz))
        cur = PGROUNDUP(p->sz);
    while (cur < end) {
        uint64 next = end;
        int inside = -1;
        for (int i = 0; i < vma_end(p->mm); i++) {
            struct vma *v = &VMA(p->mm, i);
            if (!v->used)
                continue;
            if (v->addr <= cur && cur < v->addr + v->length)
                inside = i;
            else if (v->addr > cur && v->addr < next)
                next = v->addr;
        }
        if (inside >= 0) {
            cur = VMA(p->mm, inside).addr + VMA(p->mm, inside).length;
            continue;
        }
        if (vma_note_anon(p, cur, next - cur) < 0)
            return -ENOMEM;
        cur = next;
    }
    return 0;
}

addr_t
sys_sbrk(void)
{
    int n;
    if (argint(0, &n) < 0)
        return -1;
    addr_t addr = myproc()->sz;
    if (growproc(n) < 0)
        return -1;
    return addr;
}

addr_t
sys_brk(void)
{
    addr_t addr;
    if (argaddr(0, &addr) < 0 || addr == 0)
        return myproc()->sz;
    if (addr > myproc()->sz && growproc(addr - myproc()->sz) < 0)
        return myproc()->sz;
    return myproc()->sz;
}

// /dev/pci: the offset is the physical address of a BAR, or of a DMA block
// the process holds (pciuser_dma_ok), at `va` in record `v`.
//
// Checked against the BARs of the devices *this process has claimed*,
// which is what stops it being /dev/mem with extra steps -- without that
// test a process could map the kernel's own memory and call it a driver.
static addr_t
pci_map(struct vma *v, uint64 va, uint64 length, uint64 offset)
{
    uint64 phys = PGROUNDDOWN(offset);
    uint64 len  = PGROUNDUP(length);
    // Or inside a DMA block of its own: RAM, so cached.
    int dma = !pciuser_mmio_ok(phys, len);
    if (dma && !pciuser_dma_ok(phys, len))
        return -EACCES;
    if (!v)
        return -ENOMEM;
    // PAT entry 3 is uncacheable, including BARs above the PCI hole.
    if (mappages(myproc()->pgdir, (void*)va, len, phys,
                 PTE_W | PTE_U | (dma ? 0 : PTE_PCD | PTE_PWT)) < 0) {
        vm_unmap_norelease(myproc()->pgdir, va, len);
        return -ENOMEM;
    }
    *v = (struct vma){ .addr = va, .length = len, .used = 1,
                       .no_free = 1,     // not ours to free
                       .shmid = -1 };
    return va;
}

static addr_t
mmap_locked(void)
{
    uint64 addr, length, offset;
    int prot, flags, fd;
    struct file *f = 0;

    if (argaddr(0, &addr) < 0 || argaddr(1, &length) < 0 ||
        argint(2, &prot) < 0   || argint(3, &flags) < 0  ||
        argint(4, &fd) < 0     || argaddr(5, &offset) < 0)
        return -1;

    if (fd >= 0 && fd < NOFILE)
        f = myproc()->files->ofile[fd];
    int framebuffer = f && f->type == FD_INODE && f->ip->type == T_DEV && f->ip->major == 2;
    if (framebuffer && gfx_scanout_retired())
        return -ENODEV;

    length = PGROUNDUP(length);
    uint64 va = addr;
    if (length == 0 || length > KERNBASE)
        return -EINVAL;

    if (flags & MAP_FIXED) {
        if (bad_user_range(va, length) || (va % PGSIZE))
            return -EINVAL;
        // Over the framebuffer or a shared segment: refused, because the
        // anonymous unmap below would free their pages. Over device or DMA
        // memory: cut out first, its pages kept.
        for (int i = 0; i < vma_end(myproc()->mm); i++) {
            struct vma *v = &VMA(myproc()->mm, i);
            if (v->used && (v->no_free == VMA_FRAMEBUFFER || v->shmid >= 0) &&
                va < v->addr + v->length && v->addr < va + length)
                return -EBUSY;
        }
        if (vma_carve_device(myproc(), va, length) < 0)
            return -ENOMEM;
        if (f && f->type == FD_INODE && f->ip->type == T_DEV &&
            f->ip->major == PCIUSER_MAJOR) {
            vm_unmap_range(myproc()->pgdir, va, length);
            vma_carve(myproc(), va, length);
            mapname_unmap(myproc()->mm, va, length);
            return pci_map(vma_free_slot(myproc()), va, length, offset);
        }
        struct inode *was[MAXFLUSH];
        int nwas = shared_files(myproc(), va, length, was);
        vm_unmap_range(myproc()->pgdir, va, length);
        flush_files(was, nwas);
        int fixed_file = f && f->type == FD_INODE && f->ip->type != T_DEV &&
                         !(flags & MAP_ANONYMOUS);
        // Whatever recorded these addresses before no longer describes them.
        // Above all a file's record: left in place, it would fill this range
        // from the file when it is touched -- musl maps a library's .bss
        // anonymously inside the span it first mapped from the file, and that
        // must read as zeroes.
        if (!fixed_file)
            vma_carve(myproc(), va, length);
        if (fixed_file)
            mapname_add(myproc()->mm, va, length, offset, f->path);
        else
            mapname_unmap(myproc()->mm, va, length);
        // Reserved, not backed. PROT_NONE is recorded too: mprotect() does not
        // change pages here, so a range reserved PROT_NONE and opened up later
        // has to be memory that can appear when it is touched.
        if (!fixed_file && mmap_lazy(prot, flags, length)) {
            if (vma_cover_anon(myproc(), va, length) < 0)
                return -ENOMEM;
            return va;
        }
        // A file: recorded, and read a page at a time as it is touched. When
        // there is no slot for the record, read now, as it always was.
        // Shared through a descriptor open for writing: the file's own pages,
        // stores and all. Through a read-only one: shared, never written.
        if (fixed_file && f->readable) {
            int sh = !(flags & MAP_SHARED) ? 0 : f->writable ? 2 : 1;
            if (sh == 1 && (prot & PROT_WRITE))
                return -EACCES;
            vma_carve(myproc(), va, length);
            if (vma_note_file(myproc(), va, length, f->ip, offset, sh) == 0)
                return va;
            if (sh)
                return -ENOMEM;          // a shared mapping cannot be a copy
        }
        for (uint64 a = va; a < va + length; a += PGSIZE) {
            char *mem = kalloc();
            if (!mem) return -ENOMEM;
            memset(mem, 0, PGSIZE);
            if (mappages(myproc()->pgdir, (void*)a, PGSIZE, V2P((uint64)mem), PTE_W | PTE_U) < 0) {
                kfree(mem);
                return -ENOMEM;
            }
        }

        // The file, when there is one. This path used to ignore it and hand
        // back zeroed pages whatever fd said -- and a dynamic linker maps
        // every segment of every library after the first exactly this way,
        // MAP_FIXED at an offset into the file, so libc came up as a library
        // of zeros. A private copy, as in the non-fixed path below.
        if (f && f->type == FD_INODE && f->ip->type != T_DEV &&
            !(flags & MAP_ANONYMOUS)) {
            if ((flags & MAP_SHARED) && (prot & PROT_WRITE))
                return -ENODEV;
            if (!f->readable)
                return -EACCES;
            ilock(f->ip);
            readi(f->ip, 0, va, offset, length);
            iunlock(f->ip);
        }

        // And remembered. Without a record fork() did not copy these pages,
        // so a child of a dynamically linked program had no libc.
        if (vma_cover_anon(myproc(), va, length) < 0)
            return -ENOMEM;
        return va;
    }

    // A slot of its own, for the mappings that cannot be merged: a segment,
    // device memory, the framebuffer. Anonymous memory goes through
    // vma_note_anon() instead and usually needs none.
    //
    // -ENOMEM, not -1. A bare -1 reaches musl as -EPERM, so a process that
    // had simply used all NVMA slots was told "operation not permitted" --
    // which sends you looking for a permission model this system does not
    // have. malloc() turns either into NULL, but only one of them is a clue.
    struct vma *v = vma_free_slot(myproc());

    // Ignore non-zero hint addresses (not MAP_FIXED); always pick a fresh VA.
    // Bump-allocated: each mapping gets its own disjoint, exactly-length-sized
    // range, so a single mmap() can never run into a neighboring live mapping
    // regardless of size (the old scheme assigned a fixed 8MB window per vma[]
    // slot index, which a single allocation bigger than 8MB — e.g. a large
    // realloc() growth — could map straight past, panicking mappages("remap")
    // when it hit an already-present PTE in the next slot's territory).
    // Anonymous memory and private file copies may also reuse a freed range
    // next to an existing one; see mmap_va().
    int mergeable = !(f && (f->type == FD_MEMFD ||
                            (f->type == FD_INODE && f->ip->type == T_DEV)));
    va = mmap_va(myproc(), length, mergeable);
    if (va == 0)
        return -ENOMEM;

    // A memfd. The pages already exist and belong to the segment, so this maps
    // them rather than allocating -- which is the entire point: the other
    // process that maps the same segment gets the same physical pages, and a
    // store by one is a load by the other because there is only one copy.
    //
    // A private mapping is allowed read-only, and is then the same pages
    // mapped without write access: until somebody writes, a private mapping
    // sees the object's stores on Linux too. GLib's GMappedFile maps a memfd
    // this way, and that is how gdk-pixbuf reads every image glycin decodes.
    // Private and writable would need a copy that is not made; it is refused.
    // A DRM dumb buffer: a memfd segment the driver made, named by the fake
    // offset MAP_DUMB gave out. From here it maps exactly like a memfd.
    int drm_seg = -1;
    if (f && f->type == FD_INODE && f->ip->type == T_DEV && f->ip->major == DRM_MAJOR) {
        extern int drm_mmap_segment(uint64 offset, uint64 *inner);
        uint64 inner;
        drm_seg = drm_mmap_segment(offset, &inner);
        if (drm_seg < 0)
            return drm_seg;
        offset = inner;
        if (!(flags & MAP_SHARED))
            return -EINVAL;
    }
    if (f && (f->type == FD_MEMFD || drm_seg >= 0)) {
        int id = drm_seg >= 0 ? drm_seg : f->memfd_seg;
        uint64 have = PGROUNDUP(memfd_size(id));    // the tail page maps whole

        if (!(flags & MAP_SHARED) && (prot & PROT_WRITE))
            return -EINVAL;
        int pte = (flags & MAP_SHARED) ? PTE_W | PTE_U : PTE_U;
        if ((prot & PROT_WRITE) &&
            (memfd_seals(id, -1) & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)))
            return -EPERM;
        if (offset % PGSIZE)
            return -EINVAL;
        // Mapping past the end is not an error on Linux -- the pages simply
        // fault -- but there is no fault handler here to make that true, so
        // it is refused with the errno that says the range is wrong.
        if (offset + length > have)
            return -EINVAL;
        if (!v)
            return -ENOMEM;

        shm_ref(id);
        // The pages that exist are mapped now; a hole is made, and mapped, by
        // vm_fault when it is first touched (shm_page_make), so a sparse 512 MB
        // memfd maps without 512 MB behind it.
        for (uint64 o = 0; o < length; o += PGSIZE) {
            char *pg = shm_page(id, (int)((offset + o) / PGSIZE));
            if (!pg)
                continue;
            if (mappages(myproc()->pgdir, (void*)(va + o), PGSIZE,
                         V2P((uint64)pg), pte) < 0) {
                vm_unmap_norelease(myproc()->pgdir, va, o);
                shm_detach(id);
                return -ENOMEM;
            }
        }
        v->addr = va; v->length = length; v->used = 1;
        v->no_free = 1;                  // the segment owns these pages
        v->foff = offset;                // where in the segment, for vm_fault
        v->ip = 0;
        v->shmid = id;
        v->never_write = !(flags & MAP_SHARED);
        return va;
    }
    // File-backed mapping of a regular file.
    //
    // This used to be ignored entirely: any file mapping silently returned
    // zeroed anonymous pages, so a program that mmap'd a font or a config
    // file got a buffer full of nothing and no error to explain it. Reading
    // the contents in is not demand paging and never will be without a page
    // cache -- but it is the difference between a wrong answer and a right
    // one.
    //
    // MAP_SHARED that is also writable is refused rather than faked. Its
    // whole contract is that stores land in the file and other mappers see
    // them, and there is nothing here that could make that true; quietly
    // giving back a private copy would be the same lie in a new place.
    if (f && f->type == FD_INODE && f->ip->type != T_DEV) {
        if (!f->readable)
            return -EACCES;
        int sh = !(flags & MAP_SHARED) ? 0 : f->writable ? 2 : 1;
        if (sh == 1 && (prot & PROT_WRITE))
            return -EACCES;              // Linux's answer: the descriptor cannot write

        // Recorded, and read as it is touched (vm_fault), through the page
        // cache. Read now only when there is no slot for the record -- and a
        // shared mapping, which must be the file's own pages, cannot be.
        if (vma_note_file(myproc(), va, length, f->ip, offset, sh) == 0) {
            mapname_add(myproc()->mm, va, length, offset, f->path);
            return va;
        }
        if (sh)
            return -ENOMEM;

        for (uint64 a = va; a < va + length; a += PGSIZE) {
            char *mem = kalloc();
            if (!mem) {
                vm_unmap_range(myproc()->pgdir, va, a - va);
                return -ENOMEM;
            }
            memset(mem, 0, PGSIZE);
            if (mappages(myproc()->pgdir, (void*)a, PGSIZE, V2P((uint64)mem), PTE_W | PTE_U) < 0) {
                kfree(mem);
                vm_unmap_range(myproc()->pgdir, va, a - va);
                return -ENOMEM;
            }
        }

        // Read through the file's own offset-independent path, so this does
        // not disturb a descriptor the caller is also reading normally.
        ilock(f->ip);
        readi(f->ip, 0, va, offset, length);
        iunlock(f->ip);

        // A private copy, so from here it is anonymous memory like any other.
        if (vma_note_anon(myproc(), va, length) < 0) {
            vm_unmap_range(myproc()->pgdir, va, length);
            return -ENOMEM;
        }
        mapname_add(myproc()->mm, va, length, offset, f->path);
        return va;
    }

    // /dev/pci: the offset is the physical address of a BAR. See pci_map().
    if (f && f->type == FD_INODE && f->ip->type == T_DEV &&
        f->ip->major == PCIUSER_MAJOR)
        return pci_map(v, va, length, offset);

    if (framebuffer) {
        // Map the framebuffer where it actually is. This used to map a
        // hardcoded 0xfd000000 for a hardcoded length, so a request for more
        // than the screen holds handed out user-writable PTEs to whatever
        // MMIO sits above the framebuffer, and any machine that put the LFB
        // somewhere else got a window onto the wrong device entirely.
        if (!v)
            return -ENOMEM;
        if (!gfx_scanout_pin())
            return -ENODEV;
        uint64 fb   = gfx_fb_phys();
        uint64 fbsz = PGROUNDUP(gfx_fb_size());
        if (fb == 0 || fbsz == 0) {
            gfx_scanout_unpin();
            return -ENODEV;
        }
        if (length > fbsz)
            length = fbsz;
        // Write-combined, like the kernel's own mapping of it (ioremap_wc)
        // and like Linux's fbdev. With the default type the screen was
        // whatever the MTRRs said: uncached and slow, or on firmware that
        // covers the aperture with write-back, cached -- pixels stayed in
        // the CPU's cache and reached the screen late, so dragged windows
        // left pieces behind. A cached alias of a WC page is undefined, too.
        if (mappages(myproc()->pgdir, (void*)va, length, fb, PTE_W | PTE_U | PTE_PAT_WC) < 0) {
            vm_unmap_norelease(myproc()->pgdir, va, length);
            gfx_scanout_unpin();
            return -ENOMEM;
        }
        *v = (struct vma){ .addr = va, .length = length, .used = 1,
                           .no_free = VMA_FRAMEBUFFER, .shmid = -1 };
        // From here the drawing happens with no further syscalls, so this is
        // the kernel's only chance to notice that the screen no longer belongs
        // to the text console. fbclose() puts it back.
        fb_mapped();
        // Named in /proc/<pid>/maps, as on Linux: while it is mapped the
        // screen cannot be handed to a GPU driver, and this says who has it.
        mapname_add(myproc()->mm, va, length, 0, "/dev/fb0");
        return va;
    }
    if (mmap_lazy(prot, flags, length)) {
        if (vma_note_anon(myproc(), va, length) < 0)
            return -ENOMEM;
        return va;
    }
    for (uint64 a = va; a < va + length; a += PGSIZE) {
        char *mem = kalloc();
        if (!mem) {
            vm_unmap_range(myproc()->pgdir, va, a - va);
            return -ENOMEM;
        }
        memset(mem, 0, PGSIZE);
        if (mappages(myproc()->pgdir, (void*)a, PGSIZE, V2P((uint64)mem), PTE_W | PTE_U) < 0) {
            kfree(mem);
            vm_unmap_range(myproc()->pgdir, va, a - va);
            return -ENOMEM;
        }
    }
    if (vma_note_anon(myproc(), va, length) < 0) {
        vm_unmap_range(myproc()->pgdir, va, length);
        return -ENOMEM;
    }
    return va;
}

static addr_t
munmap_locked(void)
{
    uint64 addr, length;
    struct proc *p = myproc();
    if (argaddr(0, &addr) < 0 || argaddr(1, &length) < 0)
        return -1;
    length = PGROUNDUP(length);
    if (bad_user_range(addr, length) || (addr % PGSIZE))
        return -EINVAL;
    uint64 end = addr + length;
    mapname_unmap(p->mm, addr, length);

    // Device and DMA memory: cut out exactly the range, pages kept.
    if (vma_carve_device(p, addr, length) < 0)
        return -ENOMEM;

    // A segment or the framebuffer goes only as a whole, by its own address.
    // Part of one is refused: unmapping it the anonymous way below would kfree
    // pages that are the framebuffer's or another process's.
    for (int i = 0; i < vma_end(p->mm); i++) {
        struct vma *v = &VMA(p->mm, i);
        if (!v->used || vma_anon(v) || vma_device(v))
            continue;
        if (v->addr == addr) {
            if (v->shmid >= 0)
                shm_detach(v->shmid);
            if (v->no_free)
                vm_unmap_norelease(p->pgdir, addr, v->length);
            else
                vm_unmap_range(p->pgdir, addr, v->length);
            if (v->no_free == VMA_FRAMEBUFFER)
                gfx_scanout_unpin();
            v->used = v->addr = v->length = 0;
            v->no_free = 0;
            v->shmid = -1;
            return 0;
        }
        if (addr < v->addr + v->length && end > v->addr)
            return -EINVAL;
    }

    // Anonymous memory and file mappings: trim every record the range
    // touches, splitting one it falls in the middle of. See vma_carve().
    // A writable shared mapping's pages reach its file once they are unmapped.
    struct inode *was[MAXFLUSH];
    int nwas = shared_files(p, addr, length, was);
    vma_carve(p, addr, length);
    vm_unmap_range(p->pgdir, addr, length);
    flush_files(was, nwas);
    return 0;
}

// Is every page of [va, va+len) something this process has mapped: the image
// and heap below sz, or a VMA?
static int
range_mapped(struct proc *p, uint64 va, uint64 len)
{
    uint64 a = va, end = va + len;
    while (a < end) {
        if (a < PGROUNDUP(p->sz)) { a = PGROUNDUP(p->sz); continue; }
        int hit = 0;
        for (int i = 0; i < vma_end(p->mm); i++) {
            struct vma *v = &VMA(p->mm, i);
            if (v->used && a >= v->addr && a < v->addr + v->length) {
                a = v->addr + v->length;
                hit = 1;
                break;
            }
        }
        if (!hit)
            return 0;
    }
    return 1;
}

// mprotect(addr, len, prot). Linux's errors: EINVAL for an unaligned address
// or a flag it does not know, ENOMEM for a page that is not mapped, EACCES for
// write access to a mapping that may never have it.
static addr_t
mprotect_locked(void)
{
    uint64 addr, len;
    int prot;
    struct proc *p = myproc();

    if (argaddr(0, &addr) < 0 || argaddr(1, &len) < 0 || argint(2, &prot) < 0)
        return -EINVAL;
    if (addr % PGSIZE || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)))
        return -EINVAL;
    len = PGROUNDUP(len);
    if (len == 0)
        return 0;
    if (bad_user_range(addr, len) || !range_mapped(p, addr, len))
        return -ENOMEM;
    if (prot_effective(prot) & PROT_WRITE)
        for (int i = 0; i < vma_end(p->mm); i++) {
            struct vma *v = &VMA(p->mm, i);
            if (v->used && (v->never_write || (v->ip && v->shared == 1)) &&
                addr < v->addr + v->length &&
                v->addr < addr + len)
                return -EACCES;
        }
    return prot_set(p->mm, addr, len, prot);
}

// After a mapping is made: give it the protection mmap() was asked for, and
// forget whatever an earlier mapping at these addresses had.
static addr_t
mmap_prot_locked(void)
{
    uint64 len;
    int prot;
    struct mm *m = myproc()->mm;

    argaddr(1, &len);
    argint(2, &prot);
    len = PGROUNDUP(len);
    // Room for the record is checked before anything is mapped, so that what
    // follows cannot fail: a mapping made and then found unprotectable would
    // have to be taken down again, and taking down a shared one is not this
    // function's to do. Three slots: forgetting the old range may split one,
    // and prot_set() wants two.
    if (prot_effective(prot) != PROT_RW && prot_reserve(m, 3) < 0)
        return -ENOMEM;

    addr_t r = mmap_locked();
    if (r >= KERNBASE)                  // -errno
        return r;
    prot_forget(m, r, len);
    if (prot_effective(prot) != PROT_RW)
        prot_set(m, r, len, prot);
    else
        vm_protect_range(m->pgdir, r, len, PROT_RW);    // NX, for what is present
    return r;
}

static addr_t
munmap_prot_locked(void)
{
    uint64 addr, len;
    addr_t r = munmap_locked();

    if (r == 0) {
        argaddr(0, &addr);
        argaddr(1, &len);
        prot_forget(myproc()->mm, addr, PGROUNDUP(len));
    }
    return r;
}

// ---------------------------------------------------------------------------
// Shared memory
//
// Two processes mapping the same physical pages. This is what a display
// server and its clients need: without it every frame is a copy through a
// pipe, and the copy is the entire cost of drawing anything.
//
// Deliberately simple. Pages are allocated up front rather than on demand,
// there is no swapping, and a segment lives until the last attachment goes
// away. What it does have is the property that matters: a store by one
// process is visible to the other, because it is the same page.
// ---------------------------------------------------------------------------

// A segment is as large as a window can be: 32 MB holds a 3840x2160 surface at
// 32 bits. It was 2 MB, sized for 800x600, and a 960x560 window (2.15 MB) was
// refused -- so Window Maker's image library and every MIT-SHM client fell back
// to sending each frame through the X socket. The page table below is what this
// costs, 64 KB a segment, 2 MB in all; the pages themselves are only allocated
// for what is asked.
// Segments, System V and memfd together. 32 was too few the moment there is a
// display server: every Wayland client buffer is a memfd, and so is every DRM
// dumb buffer (kernel/dev/drm.c). A segment with no pages costs a few dozen
// bytes now that its page table is allocated as it grows.
#define NSHM        256         // segments
// A memfd can be up to 1 GB long. It is sparse, as on Linux: a page exists
// once something touches it (memfd_rw, or a fault in a mapping -- see
// shm_page_make), so ftruncate to 512 MB costs nothing until it is used.
// foot reserves exactly that for its scrollback and grows into it. A System V
// segment is still allocated whole at shmget.
#define SHM_MAXPAGES 262144     // 1 GB each
#define IPC_PRIVATE  0
#define IPC_CREAT    01000
#define IPC_EXCL     02000

struct shmseg {
    int    used;
    int    key;
    uint64 size;                // rounded up to a page
    uint64 bytes;               // a memfd's length as ftruncate gave it
    int    seals;               // a memfd's F_SEAL_* bits
    int    npages;
    int    nattach;             // live attachments across all processes
    // What shmctl(IPC_STAT) reports. Xorg's MIT-SHM asks for these before it
    // attaches a client's segment, to check the client may hand it over.
    int    memfd;               // a memfd_create object, not a System V segment
    int    removed;             // IPC_RMID while attached: gone at last detach
    uint   uid, gid, cuid, cgid, mode;
    int    cpid, lpid;
    uint64 atime, dtime, ctime;
    // Kernel virtual addresses, two levels: dir[i / 512] is a page of 512
    // page pointers, allocated when the segment first grows into it. A flat
    // array of SHM_MAXPAGES made every segment 64 KB whether it held a page or
    // not, which is what kept NSHM at 32.
    char **dir[SHM_MAXPAGES / 512];
};

// The slot holding page i, made when `make` says so. A table page that cannot
// be allocated gives a scratch slot that reads as no page.
static char *shm_noslot;
static char **
pg_slot(struct shmseg *s, int i, int make)
{
    char ***d = &s->dir[i / 512];
    if (!*d) {
        if (!make || !(*d = (char **)kalloc())) {
            shm_noslot = 0;
            return &shm_noslot;
        }
        memset(*d, 0, PGSIZE);
    }
    return &(*d)[i % 512];
}
#define SPG(s, i) (*pg_slot((s), (i), 1))

static uint64
shm_now(void)
{
    uint64 sec;
    wallclock(&sec, 0);
    return sec;
}

static struct shmseg shm[NSHM];
static struct spinlock shmlock;
static int shm_ready;

static void
shm_init_once(void)
{
    if (!shm_ready) {
        initlock(&shmlock, "shm");
        shm_ready = 1;
    }
}

static void
shm_free(struct shmseg *s)
{
    for (int i = 0; i < s->npages; i++) {
        char **slot = pg_slot(s, i, 0);
        if (*slot)
            kfree(*slot);
    }
    for (int d = 0; d < SHM_MAXPAGES / 512; d++)
        if (s->dir[d])
            kfree((char *)s->dir[d]);
    memset(s, 0, sizeof(*s));
}

// fork() gives the child its own attachment to the same segment. Without
// this the count would say one attachment while two processes had it mapped,
// and the first to exit would free the pages under the other.
void
shm_ref(int id)
{
    if (id < 0 || id >= NSHM)
        return;
    shm_init_once();
    acquire(&shmlock);
    if (shm[id].used)
        shm[id].nattach++;
    release(&shmlock);
}

// Called from munmap and from exit, once per detached mapping.
void
shm_detach(int id)
{
    if (id < 0 || id >= NSHM)
        return;
    shm_init_once();
    acquire(&shmlock);
    if (shm[id].used && shm[id].nattach > 0) {
        shm[id].dtime = shm_now();
        if (myproc())
            shm[id].lpid = myproc()->pid;
        if (--shm[id].nattach == 0)
            shm_free(&shm[id]);
    }
    release(&shmlock);
}

// --- memfd ------------------------------------------------------------------
//
// memfd_create(2): a shared memory object reached by *descriptor* rather than
// by name or by System V key. That is the whole difference and the whole
// reason it exists -- two processes share memory by passing the fd over a
// socket (SCM_RIGHTS, which already works), so neither has to agree on a path
// or race to invent a key.
//
// It is the same segment machinery underneath, which is exactly what
// docs/architecture/kernel.md proposed: shmget()'s pages, refcounts, no_free
// VMAs and the fork/exit accounting are all already right. What memfd adds is
// a segment that starts empty and is sized by ftruncate(), and a file that
// owns one reference to it.
//
// This is narrower than a page cache and deliberately so. Writable MAP_SHARED
// of a *real file* still returns ENODEV, because nothing here could make its
// contract true. An anonymous object has no such contract to break.

// Grow or shrink a segment. Growing allocates zeroed pages; shrinking frees
// from the end.
//
// Only legal while nothing has it mapped. Linux allows shrinking a mapped
// memfd and faults the truncated pages out from under the mapper, which needs
// a page fault handler that can say "this page is gone"; here there is no such
// handler and a freed page would simply stay mapped to memory somebody else
// now owns. Refusing is the honest version.
static int
shm_resize(int id, uint64 newsize)
{
    struct shmseg *sg;
    int want, i;
    uint64 len = newsize;

    if (id < 0 || id >= NSHM)
        return -EINVAL;
    newsize = PGROUNDUP(newsize);
    want = (int)(newsize / PGSIZE);
    if (want > SHM_MAXPAGES)
        return -ENOMEM;

    shm_init_once();
    acquire(&shmlock);
    sg = &shm[id];
    if (!sg->used) { release(&shmlock); return -EINVAL; }
    // nattach is 1 for the file itself; anything above that is a live mapping.
    if (sg->nattach > 1 && want < sg->npages) {
        release(&shmlock);
        return -EBUSY;
    }
    release(&shmlock);

    // A memfd grows sparse: its new pages are made when first touched.
    // Allocate outside the lock: kalloc takes its own, and a page allocator
    // called with a spinlock held is how the two orders meet.
    for (i = sg->npages; !sg->memfd && i < want; i++) {
        char *pg = kalloc();
        if (!pg) {
            // Undo this call's own allocations. Anything from an earlier
            // successful resize stays: the object is still that size.
            for (int j = sg->npages; j < i; j++) { kfree(SPG(sg, j)); SPG(sg, j) = 0; }
            return -ENOMEM;
        }
        memset(pg, 0, PGSIZE);
        SPG(sg, i) = pg;
    }
    for (i = want; i < sg->npages; i++) {
        char **slot = pg_slot(sg, i, 0);
        if (*slot) { kfree(*slot); *slot = 0; }
    }

    acquire(&shmlock);
    sg->npages = want;
    sg->size   = newsize;
    sg->bytes  = len;
    release(&shmlock);
    return 0;
}

// One page of a segment, by index. Used by the mmap path; the caller has
// already taken a reference, so the page cannot go away underneath it.
char *
shm_page(int id, int pg)
{
    char *p;
    if (id < 0 || id >= NSHM || pg < 0)
        return 0;
    shm_init_once();
    acquire(&shmlock);
    p = (shm[id].used && pg < shm[id].npages) ? *pg_slot(&shm[id], pg, 0) : 0;
    release(&shmlock);
    return p;
}

// Page `pg` of segment `id`, made (zeroed) if it does not exist yet. 0 past
// the end. Both allocations happen before shmlock is taken -- see the note in
// shm_resize -- and whichever lost a race is given back.
char *
shm_page_make(int id, int pg)
{
    struct shmseg *sg;
    char *page, *dir = 0, *ret;

    if (id < 0 || id >= NSHM || pg < 0 || pg >= SHM_MAXPAGES)
        return 0;
    shm_init_once();
    sg = &shm[id];
    if ((ret = shm_page(id, pg)) != 0)
        return ret;
    if (!(page = kalloc()))
        return 0;
    memset(page, 0, PGSIZE);
    if (!sg->dir[pg / 512]) {
        if (!(dir = kalloc())) { kfree(page); return 0; }
        memset(dir, 0, PGSIZE);
    }
    acquire(&shmlock);
    if (!sg->used || pg >= sg->npages) {
        release(&shmlock);
        kfree(page);
        if (dir) kfree(dir);
        return 0;
    }
    if (!sg->dir[pg / 512] && dir) {
        sg->dir[pg / 512] = (char **)dir;
        dir = 0;
    }
    char **slot = pg_slot(sg, pg, 0);
    if (slot == &shm_noslot) {
        ret = 0;
    } else if (!*slot) {
        *slot = page;
        page = 0;
        ret = *slot;
    } else {
        ret = *slot;
    }
    release(&shmlock);
    if (page) kfree(page);
    if (dir) kfree(dir);
    return ret;
}

uint64
memfd_size(int id)
{
    uint64 n;
    if (id < 0 || id >= NSHM)
        return 0;
    shm_init_once();
    acquire(&shmlock);
    // The length asked for, not the pages behind it. fstat reports this, and
    // memmap2 -- which glycin uses to share every decoded image -- sizes its
    // mapping by it: 24x24 icons came back as 4096 bytes instead of 2304, and
    // the PNG decoder asserted.
    n = shm[id].used ? shm[id].bytes : 0;
    release(&shmlock);
    return n;
}

int
memfd_truncate(int id, uint64 len)
{
    if (id < 0 || id >= NSHM)
        return -EINVAL;
    uint64 now = memfd_size(id);
    if ((len < now && (shm[id].seals & F_SEAL_SHRINK)) ||
        (len > now && (shm[id].seals & F_SEAL_GROW)))
        return -EPERM;
    return shm_resize(id, len);
}

// File seals: promises about a memfd that whoever receives it can rely on.
// glycin seals each decoded image before handing it over, and gdk-pixbuf
// first asks for the seals just to learn the descriptor is a memfd at all.
//
// Linux refuses F_SEAL_WRITE while a writable mapping exists (EBUSY). That
// needs every mapping of the segment to be made read-only on the spot, which
// takes the page fault handling this kernel does not have, so the seal is
// recorded and later writes, truncates and writable mappings are refused --
// the mapping that already exists keeps writing.
int
memfd_seals(int id, int add)
{
    int r;
    if (id < 0 || id >= NSHM)
        return -EINVAL;
    acquire(&shmlock);
    if (!shm[id].used)
        r = -EINVAL;
    else if (add < 0)
        r = shm[id].seals;
    else if (shm[id].seals & F_SEAL_SEAL)
        r = -EPERM;
    else if (add & ~(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
        r = -EINVAL;
    else {
        shm[id].seals |= add;
        r = 0;
    }
    release(&shmlock);
    return r;
}

// read()/write() on a memfd, so it is a file rather than a token that only
// mmap understands. Wayland clients use ftruncate and mmap, but a descriptor
// that refuses read() is a surprise nobody needs.
int
memfd_rw(int id, int user, uint64 buf, uint64 off, int n, int writing)
{
    struct shmseg *sg;
    int done = 0;

    if (id < 0 || id >= NSHM || n <= 0)
        return 0;
    shm_init_once();
    sg = &shm[id];
    if (!sg->used)
        return -EINVAL;
    if (writing && (sg->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)))
        return -EPERM;
    // A write past the end makes the file longer, as on any file. It used to
    // write nothing and say 0, and WebKit -- which hands its web process its
    // arguments in a memfd it writes from empty -- gave up with "Failed to
    // write all args to memfd". F_SEAL_GROW is the one thing that refuses.
    if (writing && off + (uint64)n > sg->bytes) {
        if (sg->seals & F_SEAL_GROW) {
            if (off >= sg->bytes)
                return -EPERM;
        } else {
            int r = shm_resize(id, off + (uint64)n);
            if (r < 0)
                return r;
        }
    }
    if (off >= sg->bytes)
        return 0;                       // EOF
    if (off + (uint64)n > sg->bytes)
        n = (int)(sg->bytes - off);

    while (done < n) {
        uint64 pos   = off + (uint64)done;
        int    pg    = (int)(pos / PGSIZE);
        int    inpg  = (int)(pos % PGSIZE);
        int    want  = PGSIZE - inpg;
        if (want > n - done)
            want = n - done;
        // A hole reads as zeroes, and is made when written.
        char *base = writing ? shm_page_make(id, pg) : shm_page(id, pg);
        if (writing && !base)
            return done ? done : -ENOMEM;
        if (!base) {
            if (user) {
                static const char zeros[512];
                for (int z = 0; z < want; z += (int)sizeof zeros) {
                    int c = want - z < (int)sizeof zeros ? want - z : (int)sizeof zeros;
                    if (copy_to_user(buf + done + z, zeros, c) < 0) return -EFAULT;
                }
            } else {
                memset((char*)(buf + done), 0, want);
            }
            done += want;
            continue;
        }
        char *p = base + inpg;

        if (writing) {
            if (user) { if (copy_from_user(p, buf + done, want) < 0) return -EFAULT; }
            else      memmove(p, (char*)(buf + done), want);
        } else {
            if (user) { if (copy_to_user(buf + done, p, want) < 0) return -EFAULT; }
            else      memmove((char*)(buf + done), p, want);
        }
        done += want;
    }
    return done;
}

// A memfd segment made by the kernel, for a driver: a DRM dumb buffer
// (kernel/dev/drm.c). Zeroed pages, `size` bytes, sealed against resizing; the
// caller holds the one reference, and mmap takes more as for any memfd.
int
memfd_kernel(uint64 size)
{
    int id = -1;
    shm_init_once();
    acquire(&shmlock);
    for (int i = 0; i < NSHM; i++)
        if (!shm[i].used) {
            memset(&shm[i], 0, sizeof(shm[i]));
            shm[i].used = 1;
            shm[i].key = IPC_PRIVATE;
            shm[i].nattach = 1;
            shm[i].memfd = 1;
            id = i;
            break;
        }
    release(&shmlock);
    if (id < 0)
        return -ENFILE;
    if (shm_resize(id, size) < 0) {
        shm_detach(id);
        return -ENOMEM;
    }
    shm[id].seals = F_SEAL_SEAL | F_SEAL_GROW | F_SEAL_SHRINK;
    return id;
}

addr_t
sys_memfd_create(void)
{
    addr_t namep;
    int flags, id = -1, fd;
    struct file *f;

    argaddr(0, &namep);
    argint(1, &flags);
    // The name is for /proc and for debuggers. There is no /proc/<pid>/fd
    // here, so it is read for validation and dropped -- which is honest, and
    // better than storing a string nothing will ever show.
    if (namep) {
        char *nm;
        if (fetchstr(namep, &nm) < 0)
            return -EFAULT;
    }

    shm_init_once();
    acquire(&shmlock);
    for (int i = 0; i < NSHM; i++)
        if (!shm[i].used) {
            memset(&shm[i], 0, sizeof(shm[i]));
            shm[i].used    = 1;
            shm[i].key     = IPC_PRIVATE;
            shm[i].size    = 0;
            shm[i].npages  = 0;
            shm[i].nattach = 1;         // the file holds this one
            shm[i].memfd   = 1;
            // Without MFD_ALLOW_SEALING the object is sealed against sealing.
            shm[i].seals   = (flags & MFD_ALLOW_SEALING) ? 0 : F_SEAL_SEAL;
            id = i;
            break;
        }
    release(&shmlock);
    if (id < 0)
        return -ENFILE;

    if ((f = filealloc()) == 0) { shm_detach(id); return -ENFILE; }
    if ((fd = fdalloc(f)) < 0)  { fileclose(f); return -EMFILE; }

    if (flags & MFD_CLOEXEC)
        myproc()->files->flags[fd] = FD_CLOEXEC;
    f->type       = FD_MEMFD;
    f->memfd_seg  = id;
    f->readable   = 1;
    f->writable   = 1;
    f->off        = 0;
    return fd;
}

addr_t
sys_shmget(void)
{
    int key, flags;
    addr_t size;

    if (argint(0, &key) < 0 || argaddr(1, &size) < 0 || argint(2, &flags) < 0)
        return -EINVAL;

    size = PGROUNDUP(size);
    if (size == 0 || size > (uint64)SHM_MAXPAGES * PGSIZE)
        return -EINVAL;

    shm_init_once();
    acquire(&shmlock);

    if (key != IPC_PRIVATE) {
        for (int i = 0; i < NSHM; i++) {
            if (shm[i].used && !shm[i].removed && shm[i].key == key) {
                if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) {
                    release(&shmlock);
                    return -EEXIST;
                }
                if (shm[i].size < size) {
                    release(&shmlock);
                    return -EINVAL;
                }
                release(&shmlock);
                return i;
            }
        }
        if (!(flags & IPC_CREAT)) {
            release(&shmlock);
            return -ENOENT;
        }
    }

    for (int i = 0; i < NSHM; i++) {
        if (shm[i].used)
            continue;
        struct shmseg *s = &shm[i];
        s->npages = (int)(size / PGSIZE);
        for (int pg = 0; pg < s->npages; pg++) {
            SPG(s, pg) = kalloc();
            if (!SPG(s, pg)) {
                for (int j = 0; j < pg; j++) kfree(SPG(s, j));
                memset(s, 0, sizeof(*s));
                release(&shmlock);
                return -ENOMEM;
            }
            // Zeroed, because a fresh segment handing out the last tenant's
            // bytes would leak them between processes.
            memset(SPG(s, pg), 0, PGSIZE);
        }
        s->used = 1;
        s->key  = key;
        s->size = size;
        s->nattach = 0;
        s->uid  = s->cuid = myproc()->euid;
        s->gid  = s->cgid = myproc()->egid;
        s->mode = (uint)flags & 0777;
        s->cpid = myproc()->pid;
        s->ctime = shm_now();
        release(&shmlock);
        return i;
    }

    release(&shmlock);
    return -ENOSPC;
}

static addr_t
shmat_locked(void)
{
    int id, flags;
    addr_t addr;

    if (argint(0, &id) < 0 || argaddr(1, &addr) < 0 || argint(2, &flags) < 0)
        return -EINVAL;
    if (id < 0 || id >= NSHM)
        return -EINVAL;

    shm_init_once();
    acquire(&shmlock);
    if (!shm[id].used) {
        release(&shmlock);
        return -EINVAL;
    }
    uint64 len = shm[id].size;
    int npages = shm[id].npages;
    shm[id].nattach++;                  // claimed before the lock is dropped
    shm[id].lpid  = myproc()->pid;
    shm[id].atime = shm_now();
    release(&shmlock);

    struct vma *v = 0;
    for (int i = 0; i < vma_end(myproc()->mm); i++)
        if (!VMA(myproc()->mm, i).used) { v = &VMA(myproc()->mm, i); break; }
    if (!v) { shm_detach(id); return -ENOMEM; }

    // Ignore the hint and take a fresh range, the same way mmap does.
    if (myproc()->mm->mmap_next == 0)
        myproc()->mm->mmap_next = 0x40000000;
    uint64 va = myproc()->mm->mmap_next;
    if (bad_user_range(va, len)) { shm_detach(id); return -ENOMEM; }
    myproc()->mm->mmap_next += len;

    for (int pg = 0; pg < npages; pg++) {
        if (mappages(myproc()->pgdir, (void*)(va + (uint64)pg * PGSIZE), PGSIZE,
                     V2P((uint64)SPG(&shm[id], pg)), PTE_W | PTE_U) < 0) {
            vm_unmap_norelease(myproc()->pgdir, va, (uint64)pg * PGSIZE);
            shm_detach(id);
            return -ENOMEM;
        }
    }

    v->addr = va; v->length = len; v->used = 1;
    v->no_free = 1;                     // the segment owns these pages
    v->shmid = id; v->never_write = 0;
    return va;
}

// Drop every mapping this process holds that it does not own the pages of,
// before its page tables are torn down.
//
// freevm() frees any mapped page below PHYSTOP, which is right for the heap
// and the stack and wrong for anything shared. The framebuffer survived only
// because it sits above PHYSTOP and was skipped by accident; shared memory is
// kalloc'd, sits below it, and would be handed to kfree while another process
// was still using it -- the worst kind of bug, silent and remote.
//
// Called from exit() and from exec() before the old address space goes away.
// Writable shared mappings unmapped, and what they held written to their
// files: from exit() and exec(), in the process's own context, while it is
// the address space's only user. Not from mm_release_shared(), which wait()
// can reach holding the process table's lock, where writing to a disk cannot
// sleep. A page a later teardown unmaps without this is not lost either: it
// is marked, and the next read, write or flush of its file writes it.
void
mm_flush_shared(struct mm *m)
{
    if (!m || mm_users(m) != 1)
        return;
    for (int i = 0; i < vma_end(m); i++) {
        struct vma *v = &VMA(m, i);
        if (v->used && v->ip && v->shared == 2) {
            if (m->pgdir)
                vm_unmap_range(m->pgdir, v->addr, v->length);
            pagecache_flush(v->ip);
        }
    }
}

void
mm_release_shared(struct mm *m)
{
    // The files behind file mappings: their references.
    for (int i = 0; i < vma_end(m); i++)
        if (VMA(m, i).used && VMA(m, i).ip) {
            iput(VMA(m, i).ip);
            VMA(m, i).ip = 0;
        }
    for (int i = 0; i < vma_end(m); i++) {
        struct vma *v = &VMA(m, i);
        if (!v->used || !v->no_free)
            continue;
        if (m->pgdir)
            vm_unmap_norelease(m->pgdir, v->addr, v->length);
        if (v->shmid >= 0)
            shm_detach(v->shmid);
        if (v->no_free == VMA_FRAMEBUFFER)
            gfx_scanout_unpin();
        v->used = 0;
        v->no_free = 0;
        v->shmid = -1;
    }
}

static addr_t
shmdt_locked(void)
{
    addr_t addr;
    if (argaddr(0, &addr) < 0)
        return -EINVAL;

    for (int i = 0; i < vma_end(myproc()->mm); i++) {
        if (VMA(myproc()->mm, i).used && VMA(myproc()->mm, i).addr == addr &&
            VMA(myproc()->mm, i).shmid >= 0) {
            vm_unmap_norelease(myproc()->pgdir, addr, VMA(myproc()->mm, i).length);
            prot_forget(myproc()->mm, addr, VMA(myproc()->mm, i).length);
            shm_detach(VMA(myproc()->mm, i).shmid);
            VMA(myproc()->mm, i).used = VMA(myproc()->mm, i).addr = VMA(myproc()->mm, i).length = 0;
            VMA(myproc()->mm, i).no_free = 0;
            VMA(myproc()->mm, i).shmid = -1;
            return 0;
        }
    }
    return -EINVAL;
}

// shmctl(2). Linux's x86-64 layouts, which are musl's: struct ipc64_perm is 48
// bytes and struct shmid64_ds 112.
struct linux_ipc_perm {
    int    key;
    uint   uid, gid, cuid, cgid, mode;
    ushort seq, pad;
    uint64 unused1, unused2;
};
struct linux_shmid_ds {
    struct linux_ipc_perm perm;
    uint64 segsz;
    int64  atime, dtime, ctime;
    int    cpid, lpid;
    uint64 nattch;
    uint64 unused4, unused5;
};
_Static_assert(sizeof(struct linux_ipc_perm) == 48, "ipc64_perm is 48 bytes");
_Static_assert(sizeof(struct linux_shmid_ds) == 112, "shmid64_ds is 112 bytes");

#define IPC_RMID 0
#define IPC_SET  1
#define IPC_STAT 2
#define IPC_64   0x100          // "the 64-bit layout", which is the only one here

// The creator, the owner and root may change or remove a segment.
static int
shm_owner(struct shmseg *s)
{
    uint e = myproc()->euid;
    return e == 0 || e == s->uid || e == s->cuid;
}

addr_t
sys_shmctl(void)
{
    int id, cmd;
    addr_t buf;
    struct shmseg *s;
    struct linux_shmid_ds ds;

    if (argint(0, &id) < 0 || argint(1, &cmd) < 0 || argaddr(2, &buf) < 0)
        return -EINVAL;
    cmd &= ~IPC_64;
    if (id < 0 || id >= NSHM)
        return -EINVAL;

    shm_init_once();
    if (cmd == IPC_SET) {
        if (copy_from_user(&ds, buf, sizeof ds) < 0)
            return -EFAULT;
    }

    acquire(&shmlock);
    s = &shm[id];
    // A memfd is a segment too, but not a System V one: it has no id anybody
    // was given, and removing it would pull the pages out from under its file.
    if (!s->used || s->memfd) {
        release(&shmlock);
        return -EINVAL;
    }

    switch (cmd) {
    case IPC_STAT:
        memset(&ds, 0, sizeof ds);
        ds.perm.key  = s->removed ? IPC_PRIVATE : s->key;
        ds.perm.uid  = s->uid;   ds.perm.gid  = s->gid;
        ds.perm.cuid = s->cuid;  ds.perm.cgid = s->cgid;
        // 01000 is SHM_DEST: removed, waiting for the last detach. ipcs shows it.
        ds.perm.mode = s->mode | (s->removed ? 01000 : 0);
        ds.segsz  = s->size;
        ds.atime  = (int64)s->atime;
        ds.dtime  = (int64)s->dtime;
        ds.ctime  = (int64)s->ctime;
        ds.cpid   = s->cpid;
        ds.lpid   = s->lpid;
        ds.nattch = (uint64)s->nattach;
        release(&shmlock);
        return copy_to_user(buf, &ds, sizeof ds) < 0 ? -EFAULT : 0;

    case IPC_SET:
        if (!shm_owner(s)) { release(&shmlock); return -EPERM; }
        s->uid   = ds.perm.uid;
        s->gid   = ds.perm.gid;
        s->mode  = ds.perm.mode & 0777;
        s->ctime = shm_now();
        release(&shmlock);
        return 0;

    case IPC_RMID:
        if (!shm_owner(s)) { release(&shmlock); return -EPERM; }
        // Unattached, it goes now. Attached, shmget stops finding it and the
        // last detach frees it -- which is when an attached segment is freed
        // here anyway. (Linux keeps an unremoved segment with nothing attached
        // until IPC_RMID; this kernel frees it at the last detach, so a program
        // that removes after detaching is told EINVAL instead of 0.)
        if (s->nattach == 0)
            shm_free(s);
        else
            s->removed = 1;
        release(&shmlock);
        return 0;
    }
    release(&shmlock);
    return -EINVAL;             // IPC_INFO, SHM_INFO, SHM_STAT, SHM_LOCK: not here
}

// madvise(addr, len, advice). Everything but the two pieces of advice that
// change what memory holds is a hint, and hints are taken as given.
//
// MADV_DONTNEED and MADV_FREE were hints here too, and they are not: after
// DONTNEED, Linux promises that anonymous memory reads back as zeros, and
// allocators that hand pages back this way (jemalloc, Go's runtime) rely on it
// to get clean memory without writing it. So the pages go, and the next touch
// faults in a zeroed one through vm_fault(), with the range's protection.
// Only anonymous memory: a private copy of a file reads back the *file* on
// Linux, which this kernel cannot do (there is no page cache), so it is left
// as it is; and the heap below sz is not demand-paged, so it is left too.
#define MADV_DONTNEED 4
#define MADV_FREE     8
#define MADV_PAGEOUT  21
static addr_t
madvise_locked(void)
{
    uint64 addr, len;
    int advice;
    struct proc *p = myproc();
    char name[8];

    argaddr(0, &addr); argaddr(1, &len); argint(2, &advice);
    if (addr % PGSIZE)
        return -EINVAL;
    len = PGROUNDUP(len);
    if (len == 0)
        return 0;
    if (bad_user_range(addr, len))
        return -ENOMEM;
    // Write eligible private pages out now, even if recently accessed.
    if (advice == MADV_PAGEOUT) {
        swapout_range(p->mm, addr, len);
        return 0;
    }
    if (advice != MADV_DONTNEED && advice != MADV_FREE)
        return 0;
    // Only the pages that are there are looked at. This used to ask, for every
    // page of the range, which record it was in and whether a file had named
    // it -- and WebKit gives back its reservations gigabytes at a time: a
    // million pages times several hundred records, all with interrupts off,
    // and the machine stood still for minutes with Epiphany starting. A range
    // never touched has no page tables, and walkpte_skip() steps over a
    // missing table in one go.
    uint64 end = addr + len;
    for (uint64 a = addr; a < end; ) {
        pte_t *pte = walkpte_skip(p->pgdir, &a);
        if (!pte)
            continue;                    // a missing table: a has moved past it
        pte_t e = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
        if ((!(e & PTE_P) && !pte_is_swap(e)) || a < PGROUNDUP(p->sz)) {
            a += PGSIZE;
            continue;
        }
        int anon = 0;
        for (int i = 0; i < vma_end(p->mm) && !anon; i++) {
            struct vma *v = &VMA(p->mm, i);
            anon = vma_anon(v) && a >= v->addr && a < v->addr + v->length;
        }
        if (anon && mapname_find(p->mm, a, name, sizeof(name), 0) < 0)
            vm_unmap_range(p->pgdir, a, PGSIZE);
        a += PGSIZE;
    }
    return 0;
}

// msync(): what writable shared mappings in the range hold reaches their files.
// MS_ASYNC and MS_SYNC alike, since the write is done before this returns.
addr_t
sys_msync(void)
{
    addr_t addr, len;
    if (argaddr(0, &addr) < 0 || argaddr(1, &len) < 0)
        return -EINVAL;
    if (addr % PGSIZE)
        return -EINVAL;
    struct mm *m = myproc()->mm;
    struct inode *v[MAXFLUSH];
    mm_lock(m);
    int n = shared_files(myproc(), addr, PGROUNDUP(len), v);
    mm_unlock(m);
    return flush_files(v, n);
}
addr_t sys_mincore(void)   { return 0; }
addr_t sys_mlock(void)     { return 0; }
addr_t sys_munlock(void)   { return 0; }
addr_t sys_mlockall(void)  { return 0; }
addr_t sys_munlockall(void){ return 0; }
addr_t sys_fadvise64(void) { return 0; }

// mremap: not done; ENOMEM is what Linux says when a mapping cannot move, and
// every caller (musl's realloc among them) falls back to allocate and copy.
addr_t sys_mremap(void) { return -ENOMEM; }

// setrlimit: accepted and not enforced. getrlimit reports what is really
// there (sys_compat.c); a shell's `ulimit -c 0` in a profile must not fail.
addr_t sys_setrlimit(void) { return 0; }

// Process priority. These returned a flat 0 for as long as the scheduler had
// no notion of priority to report; it has one now (kernel/proc/proc.c), and a
// stub that says "everything is nice 0" is a lie the moment `renice` works.
//
// PRIO_PROCESS is 0, and `who` of 0 means the caller -- both from POSIX.
#define PRIO_PROCESS 0

addr_t
sys_getpriority(void)
{
  int which, who, nice = 0, r;

  argint(0, &which); argint(1, &who);
  if (which != PRIO_PROCESS)
    return -EINVAL;
  if ((r = proc_getnice(who, &nice)) < 0)
    return r;

  // getpriority(2) returns the nice value *offset by 20*, because -1 is a
  // legal nice level and also how a syscall says "error". libc subtracts the
  // 20 back off. Returning the raw nice value here makes `renice -n -1` look
  // like a failure to every caller that checks.
  return (addr_t)(20 - nice);
}

addr_t
sys_setpriority(void)
{
  int which, who, nice;

  argint(0, &which); argint(1, &who); argint(2, &nice);
  if (which != PRIO_PROCESS)
    return -EINVAL;
  return (addr_t)proc_setnice(who, nice);
}

// One mapping change at a time per address space: threads share the VMA table
// and the page tables, and two of them allocating the same missing page-table
// level at once would each install their own and lose the other's mappings.
#define MM_LOCKED(name)                     \
addr_t                                      \
sys_##name(void)                            \
{                                           \
    struct mm *m = myproc()->mm;            \
    mm_lock(m);                             \
    addr_t r = name##_locked();             \
    mm_unlock(m);                           \
    return r;                               \
}
MM_LOCKED(mmap_prot)
MM_LOCKED(munmap_prot)
MM_LOCKED(mprotect)
MM_LOCKED(madvise)
MM_LOCKED(shmat)
MM_LOCKED(shmdt)

// The syscall names: mmap and munmap keep the protection record in step.
addr_t sys_mmap(void)   { return sys_mmap_prot(); }
addr_t sys_munmap(void) { return sys_munmap_prot(); }
