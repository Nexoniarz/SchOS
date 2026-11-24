# Paging to swap

Swap areas work: Linux's format, `mkswap`/`swapon`/`swapoff`, `/proc/swaps`,
and hibernation writes its image into one ([power.md](../architecture/power.md)).
What is missing is the other half of swap: when memory runs low, nothing is
written out, and an allocation that finds no free page fails.

This is the plan for that half, and the reason it was not done in the same
session as hibernation: the memory manager is missing two things it needs
first.

## What makes it more than a write and a fault

Found reading `kernel/arch/x86_64/vm.c` and `kernel/sys/sys_mem.c` on
2026-11-24.

1. **Nothing pins a page.** `copyin`, `copyout` and `uva2ka` turn a user
   address into a pointer into the direct map and use it. A page written out
   while a system call holds that pointer is written out *with the store still
   to come*, and the store then lands in a freed page. Linux's answer is page
   references (`get_user_pages`); this kernel has no per-frame metadata at all.
2. **No reverse map, and private pages are copied at fork.** Every anonymous
   page has exactly one page table entry. That is the good news: no shared
   anonymous pages to track. The bad news is that the swapper has to find the
   entry by walking each process's page tables forward, with the process's
   `mm` held so `munmap` and exit cannot free the tables under it.
3. **About sixty places read a user PTE** and treat "not present" as "nothing
   there": `freevm`, `deallocuvm`, `vm_unmap_range`, `copyuvm`,
   `copy_vma_range`, `vm_protect_range`, `vm_set_nx`, `vm_walk_user`,
   `uva2ka`, `vm_fault` and the users in `sys_mem.c`, `sys_sig.c` and
   `proc.c`. A swapped-out page is a non-present entry that is *not* empty,
   and each of them has to know.
4. **Faults under a spinlock.** A kernel access to a user page that is not
   there is handled by `vm_fault` from the trap. Reading from the swap area
   means sleeping on the disk, which cannot happen with a spinlock held.
   File-backed pages already have this rule and `user_prefault` exists for it;
   anonymous memory never needed it, so callers may not be prefaulting.

## The design

**Swap entries.** A non-present PTE with an available bit as the marker:
area in bits 1-4, slot in bits 12-51, the page's write and NX bits kept in
bits 5-6 (PTE_U must stay clear: several paths read PTE_U as "mapped").
One helper, `pte_is_swap()`, and every site in point 3 handles it:

| site | what a swap entry means there |
|---|---|
| `freevm`, `deallocuvm`, `vm_unmap_range` | free the slot (`swap_free`) |
| `copyuvm`, `copy_vma_range` (fork) | read it into a new page for the child; the parent keeps its entry |
| `vm_protect_range`, `vm_set_nx` | update the kept W/NX bits |
| `vm_fault`, `uva2ka` | swap in: allocate, read, map, free the slot |
| `vm_walk_user` (hibernation, `whose`) | skip, as now |

**Pinning.** A per-frame pin count, in a table beside the page allocator
(two bytes a frame is 0.05% of memory). `uva2ka` and the copy loops pin the
page for the length of their `memmove` and unpin after; the swapper skips a
pinned page and checks the pin again after it has replaced the entry, before
it writes, putting the page back if the count moved.

**The swapper.** A kernel thread, `kswapd`, woken when free memory falls
under a low watermark and running until it is over a high one (Linux's
`min_free_kbytes` scaled: 1% and 2% of memory to start). It walks processes
round-robin, a clock over each one's pages using the accessed bit: clear it
on the first pass, take the page if it is still clear on the next. Only
private anonymous pages: not page cache (`pagecache_is_pa`), not shared
memory, not the DMA arena, nothing below `KERNPHYS`.

Writing one page:

1. Under `faultlock`, check the entry is unchanged and the page unpinned,
   replace it with the swap entry, note the slot in a small **swap cache**
   (slot → frame) marked "writing".
2. Shoot down the TLBs of the process's CPUs (outside the lock: the IPI
   waits for CPUs that may be spinning on it).
3. Write the page, through the same `swap_io` hibernation uses (64 KB
   transfers, so the swapper batches neighbouring pages of one process).
4. Under `faultlock` again: if nothing faulted on it meanwhile, drop the
   swap-cache entry and free the frame. If something did, the fault took the
   frame back from the swap cache and mapped it; free the slot instead.

**Swap-in.** `vm_fault` finds the swap entry. A frame still in the swap
cache is mapped back straight away. Otherwise it allocates, reads the slot
(sleeping), and maps under `faultlock`, re-checking the entry first in case
another thread of the process did the same. Under a spinlock it cannot
sleep, so it fails as file-backed faults already do; step 0 of the work is
auditing the copy paths that run under spinlocks (pipes, sockets, ttys) and
moving their `user_prefault` calls before the lock.

**Hibernation** is unaffected: swapped-out pages are not in memory, so not
in the image, and their slots are left alone (`release_slots` frees only the
image's own). `pick_area` already counts used slots.

## Order of work

1. The spinlock audit and `user_prefault` calls (useful on its own: it
   closes the same hole for file mappings).
2. Pin counts in the copy paths.
3. Swap entries in every PTE site, with a debug knob that writes out one
   chosen page (`echo PID ADDR > /proc/sys/vm/swapout`) so each site can be
   tested alone.
4. `kswapd` and the watermarks; `/proc/sys/vm/swappiness` with Linux's
   meaning; `vmstat`'s `si`/`so` and `/proc/vmstat`'s `pswpin`/`pswpout`.
5. A stress check (`make swap-check`): QEMU with 512 MB, a program that
   dirties 1 GB in a pattern and verifies it, forks in the middle, and a
   pipe pump running beside it.
