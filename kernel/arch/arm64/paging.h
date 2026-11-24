#pragma once

#define VM_LEVELS 4
#define VM_PA_LIMIT (1UL << 48)
#define PTE_PA_MASK (VM_PA_LIMIT - ARCH_PAGE_SIZE)

#define PTE_VALID  (1UL << 0)
#define PTE_TABLE  (1UL << 1)
#define PTE_DEVICE (1UL << 2)   // MAIR AttrIndx 1; normal RAM uses index 0
#define PTE_USER   (1UL << 6)
#define PTE_RO     (1UL << 7)
#define PTE_ISH    (3UL << 8)
#define PTE_AF     (1UL << 10)
#define PTE_NG     (1UL << 11)
#define PTE_PXN    (1UL << 53)
#define PTE_UXN    (1UL << 54)

static inline int
vm_va_allowed(const struct arch_vm *vm, addr_t va, int edit)
{
  (void)edit;
  return vm->kernel ? va >= ARM64_KERNEL_BASE : va < (1UL << 48);
}

static inline uint64
pte_table(addr_t pa)
{
  return pa | PTE_VALID | PTE_TABLE;
}

static inline int
pte_is_table(uint64 pte, unsigned level)
{
  return level > 0 && (pte & PTE_TABLE) != 0;
}

static inline addr_t
pte_pa(uint64 pte)
{
  return pte & PTE_PA_MASK;
}

static inline uint64
pte_leaf(addr_t pa, unsigned level, unsigned flags)
{
  uint64 pte = pa | PTE_VALID | PTE_AF;
  if (level == 0)
    pte |= PTE_TABLE;  // L3 uses the page descriptor type
  pte |= flags & ARCH_VM_DEVICE ? PTE_DEVICE : PTE_ISH;
  if (!(flags & ARCH_VM_WRITE))
    pte |= PTE_RO;
  if (flags & ARCH_VM_USER)
    pte |= PTE_USER | PTE_NG | PTE_PXN;
  else
    pte |= PTE_UXN;
  if (!(flags & ARCH_VM_EXEC))
    pte |= PTE_PXN | PTE_UXN;
  return pte;
}

static inline unsigned
pte_flags(uint64 pte)
{
  unsigned flags = 0;
  if (!(pte & PTE_RO))
    flags |= ARCH_VM_WRITE;
  if (pte & PTE_USER)
    flags |= ARCH_VM_USER;
  if (!(pte & (pte & PTE_USER ? PTE_UXN : PTE_PXN)))
    flags |= ARCH_VM_EXEC;
  if (pte & PTE_DEVICE)
    flags |= ARCH_VM_DEVICE;
  return flags;
}

static inline void
pte_link(uint64 *slot, addr_t child)
{
  // Make the completed child table visible before a hardware walk reaches it.
  __asm__ volatile("dsb ishst" ::: "memory");
  *slot = pte_table(child);
}

static inline void
pte_replace(uint64 *slot, uint64 value)
{
  // Break before make, broadcasting the invalidation to the shareable domain.
  *slot = 0;
  arch_tlb_sync();
  if (value) {
    *slot = value;
    arch_tlb_sync();
  }
}
