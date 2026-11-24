#pragma once

#define VM_LEVELS 3
#define VM_PA_LIMIT (1UL << 56)
#define PTE_PA_MASK ((1UL << 44) - 1)

#define PTE_VALID  (1UL << 0)
#define PTE_READ   (1UL << 1)
#define PTE_WRITE  (1UL << 2)
#define PTE_EXEC   (1UL << 3)
#define PTE_USER   (1UL << 4)
#define PTE_A      (1UL << 6)
#define PTE_D      (1UL << 7)
#define PTE_DEVICE (1UL << 8)   // RSW metadata; the platform PMA controls MMIO

static inline int
vm_va_allowed(const struct arch_vm *vm, addr_t va, int edit)
{
  if (va < (1UL << 38))
    return 1;
  return va >= RISCV64_KERNEL_BASE && (vm->kernel || (!edit && vm->shared_kernel));
}

static inline uint64
pte_table(addr_t pa)
{
  return (pa >> 2) | PTE_VALID;
}

static inline int
pte_is_table(uint64 pte, unsigned level)
{
  return level > 0 && !(pte & (PTE_READ | PTE_WRITE | PTE_EXEC));
}

static inline addr_t
pte_pa(uint64 pte)
{
  return ((pte >> 10) & PTE_PA_MASK) << 12;
}

static inline uint64
pte_leaf(addr_t pa, unsigned level, unsigned flags)
{
  (void)level;
  uint64 pte = pte_table(pa) | PTE_READ | PTE_A;
  if (flags & ARCH_VM_WRITE)
    pte |= PTE_WRITE | PTE_D;
  if (flags & ARCH_VM_EXEC)
    pte |= PTE_EXEC;
  if (flags & ARCH_VM_USER)
    pte |= PTE_USER;
  if (flags & ARCH_VM_DEVICE)
    pte |= PTE_DEVICE;
  return pte;
}

static inline unsigned
pte_flags(uint64 pte)
{
  unsigned flags = 0;
  if (pte & PTE_WRITE)
    flags |= ARCH_VM_WRITE;
  if (pte & PTE_EXEC)
    flags |= ARCH_VM_EXEC;
  if (pte & PTE_USER)
    flags |= ARCH_VM_USER;
  if (pte & PTE_DEVICE)
    flags |= ARCH_VM_DEVICE;
  return flags;
}

static inline void
pte_link(uint64 *slot, addr_t child)
{
  __asm__ volatile("fence w, w" ::: "memory");
  *slot = pte_table(child);
}

static inline void
pte_replace(uint64 *slot, uint64 value)
{
  *slot = value;
  arch_tlb_sync();
}
