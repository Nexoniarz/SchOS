#pragma once

#define RISCV64_KERNEL_BASE 0xffffffc000000000UL
#define ARCH_USER_STACK_RESERVE 16  // kernel gp and tp, saved above the user frame

struct arch_context {
  uint64 ra;
  uint64 sp;
  uint64 s[12];
};

struct arch_trapframe {
  uint64 x[32];  // indexed by architectural register number
  uint64 pc;
  uint64 status;
  uint64 cause;
  uint64 tval;
};

struct arch_fpstate {
  uint64 f[32];
  uint64 fcsr;
};

enum riscv64_irq {
  RISCV64_IRQ_SOFTWARE = 1,
  RISCV64_IRQ_TIMER = 5,
  RISCV64_IRQ_EXTERNAL = 9,
};

void riscv64_irq_enable(enum riscv64_irq irq);
void riscv64_irq_disable(enum riscv64_irq irq);
void riscv64_ipi_ack(void);
// Install this thread's FP image before allowing user FP instructions.
void riscv64_user_fp_enable(struct arch_trapframe *tf);

// Modern SBI, with the TIME, IPI, RFENCE, HSM and SRST extensions as needed.
// Read the time counter's frequency from the platform's firmware description.
int64 riscv64_sbi_probe(uint64 extension);
int64 riscv64_cpu_start(uint64 hart, addr_t entry, addr_t boot_record);
int64 riscv64_cpu_stop(void);
int64 riscv64_system_reset(void);
int64 riscv64_system_off(void);
int64 riscv64_send_ipi(uint64 hart_mask, uint64 hart_base);
int64 riscv64_remote_tlb_sync(uint64 hart_mask, uint64 hart_base);
int64 riscv64_remote_icache_sync(uint64 hart_mask, uint64 hart_base);

// Reserve slots needed for future kernel mappings before sharing. Sharing
// freezes the upper-level slots; updates to their subtables are shared. Both
// roots must use the same arch_vm_ops so they see the same kernel tables.
// The kernel uses PMAs for MMIO (the backend does not assume Svpbmt).
struct arch_vm;
int riscv64_vm_reserve_kernel_slot(struct arch_vm *kernel, addr_t va);
int riscv64_vm_share_kernel(struct arch_vm *kernel, struct arch_vm *user);

struct riscv64_plic {
  addr_t base;       // mapped MMIO
  unsigned sources; // highest interrupt source ID
  unsigned contexts;
};

// Context indices come from the platform. Serialize enable updates to each
// context because its source bits share registers.
int riscv64_plic_init_context(const struct riscv64_plic *plic, unsigned context);
int riscv64_plic_priority(const struct riscv64_plic *plic, unsigned irq, unsigned priority);
int riscv64_plic_enable(const struct riscv64_plic *plic, unsigned context, unsigned irq, int enable);
unsigned riscv64_plic_claim(const struct riscv64_plic *plic, unsigned context);
void riscv64_plic_complete(const struct riscv64_plic *plic, unsigned context, unsigned irq);
