#include "../arch.h"

// 4 KiB granules, 48-bit input addresses, inner-shareable write-back walks.
#define TCR_WALKS ((16UL << 16) | 16UL | (2UL << 30) | (3UL << 28) | \
                   (1UL << 26) | (1UL << 24) | (3UL << 12) | (1UL << 10) | (1UL << 8))
#define MAIR_RAM   0xffUL   // normal, inner/outer write-back, read/write allocate
#define MAIR_MMIO  0x04UL   // Device-nGnRE

void
arch_tlb_sync(void)
{
  __asm__ volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

void
arch_vm_activate(const struct arch_vm *kernel, const struct arch_vm *user)
{
  // A missing user root disables TTBR0 walks while the kernel runs alone.
  uint64 tcr;
  __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
  tcr = (tcr & ~(1UL << 7)) | (user ? 0 : 1UL << 7);
  __asm__ volatile("dsb ishst; msr ttbr0_el1, %0; msr ttbr1_el1, %1; msr tcr_el1, %2; isb"
                   :: "r"(user ? user->root : 0), "r"(kernel->root), "r"(tcr) : "memory");
  // Roots all use ASID zero. Invalidate locally so context switches do not
  // discard unrelated translations on other CPUs.
  __asm__ volatile("tlbi vmalle1; dsb nsh; isb" ::: "memory");
}

void
arch_mmu_enable(const struct arch_vm *kernel, const struct arch_vm *user)
{
  uint64 mmfr, sctlr;
  __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr));
  uint64 ips = mmfr & 15;
  if (ips > 5)
    ips = 5; // Ordinary descriptors here carry at most 48 PA bits.
  uint64 tcr = TCR_WALKS | (ips << 32);

  __asm__ volatile("msr mair_el1, %0; msr tcr_el1, %1; isb"
                   :: "r"(MAIR_RAM | (MAIR_MMIO << 8)), "r"(tcr) : "memory");
  arch_vm_activate(kernel, user);
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  sctlr |= (1UL << 12) | (1UL << 2) | 1;  // I-cache, D-cache, MMU
  __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(sctlr) : "memory");
}
