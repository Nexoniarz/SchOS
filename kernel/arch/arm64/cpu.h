#pragma once

#define ARM64_KERNEL_BASE 0xffff000000000000UL
#define ARCH_USER_STACK_RESERVE 0

struct arch_context {
  uint64 x19_x30[12];
  uint64 sp;
};

struct arch_trapframe {
  uint64 x[31];
  uint64 sp;     // interrupted stack pointer
  uint64 pc;
  uint64 status;
  uint64 esr;
  uint64 far;
  uint64 vector;
  uint64 reserved;
};

struct arch_fpstate {
  _Alignas(16) uint64 q[32][2];
  uint64 fpcr;
  uint64 fpsr;
};

enum arm64_psci_conduit {
  ARM64_PSCI_HVC,
  ARM64_PSCI_SMC,
};

uint64 arm64_cpu_id(void);
void arm64_user_tls_set(addr_t tls);
addr_t arm64_user_tls_get(void);
uint32 arm64_counter_frequency(void);
int64 arm64_cpu_start(enum arm64_psci_conduit conduit, uint64 mpidr,
                      addr_t entry, addr_t boot_record);
int64 arm64_cpu_stop(enum arm64_psci_conduit conduit);
int64 arm64_system_reset(enum arm64_psci_conduit conduit);
int64 arm64_system_off(enum arm64_psci_conduit conduit);

// GICv3 Group 1 SGIs, PPIs and SPIs with affinity routing. Supply mapped MMIO
// addresses and the redistributor region size described by the platform.
// Serialize interrupt configuration that modifies shared GIC registers.
struct arm64_gic {
  addr_t distributor;
  addr_t redistributors;
  size_t redistributor_size;
  unsigned irq_count;
};

#define ARM64_GIC_SPURIOUS 1023
#define ARM64_PHYS_TIMER_IRQ 30

int arm64_gic_init(struct arm64_gic *gic);
addr_t arm64_gic_local_init(const struct arm64_gic *gic);
int arm64_gic_spi_enable(const struct arm64_gic *gic, unsigned irq, uint64 mpidr, int edge);
int arm64_gic_spi_disable(const struct arm64_gic *gic, unsigned irq);
int arm64_gic_local_enable(addr_t redistributor, unsigned irq, int edge);
int arm64_gic_local_disable(addr_t redistributor, unsigned irq);
unsigned arm64_gic_claim(void);
void arm64_gic_complete(unsigned irq);
// The target's Aff0 must fit in the 16-bit SGI target list.
int arm64_gic_send_sgi(unsigned irq, uint64 mpidr);
