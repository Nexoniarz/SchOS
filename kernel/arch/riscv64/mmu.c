#include "../arch.h"

#define SATP_SV39 (8UL << 60)

void
arch_tlb_sync(void)
{
  __asm__ volatile("sfence.vma x0, x0" ::: "memory");
}

void
arch_vm_activate(const struct arch_vm *kernel, const struct arch_vm *user)
{
  uint64 satp = SATP_SV39 | ((user ? user : kernel)->root >> 12);
  // ASID zero is reused for every address space.
  __asm__ volatile("sfence.vma x0, x0; csrw satp, %0; sfence.vma x0, x0"
                   :: "r"(satp) : "memory");
}

void
arch_mmu_enable(const struct arch_vm *kernel, const struct arch_vm *user)
{
  arch_vm_activate(kernel, user);
}
