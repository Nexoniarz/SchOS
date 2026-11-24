#pragma once

#include "core/types.h"

#define ARCH_PAGE_SIZE  4096
#define ARCH_BLOCK_SIZE (2UL << 20)
#define ARCH_GIGA_SIZE  (1UL << 30)

#if defined(__aarch64__)
#include "arm64/cpu.h"
#elif defined(__riscv) && __riscv_xlen == 64
#include "riscv64/cpu.h"
#else
#error "This interface is for the ARM64 and RV64 backends"
#endif

// Called with interrupts masked, translation off and a 16-byte aligned stack.
// ARM64 enters EL1 from an EL1 or EL2 handoff and forwards x0-x3. RV64 enters
// from an SBI handoff at S-mode and forwards a0 (hart ID) and a1 (FDT).
// The loader must zero the image's BSS before entering the primary entry point.
_Noreturn void arch_boot(uint64 arg0, uint64 arg1, uint64 arg2, uint64 arg3);

struct arch_secondary_boot {
  addr_t stack_top;  // 16-byte aligned, accessible with translation off
  uint64 arg;
};

// The firmware entry point takes the physical address of the boot record as
// its context/opaque parameter. Keep the record and stack live for startup.
void arch_primary_entry(void);
void arch_secondary_entry(void);
_Noreturn void arch_secondary(uint64 cpu_id, uint64 arg);

// The dispatcher runs on the current kernel stack with interrupts masked.
// arch_trap_decode() reports the source; policies such as syscall dispatch,
// fault resolution and scheduling belong in the dispatcher. It may edit tf.
void arch_trap(struct arch_trapframe *tf);

enum arch_trap_kind {
  ARCH_TRAP_EXCEPTION,
  ARCH_TRAP_SYSCALL,
  ARCH_TRAP_PAGE_FAULT,
  ARCH_TRAP_IRQ,
  ARCH_TRAP_TIMER,
  ARCH_TRAP_IPI,
};

struct arch_trap_info {
  enum arch_trap_kind kind;
  uint64 cause;
  addr_t address;
  int user;
  int write;
  int instruction;
};

struct arch_trap_info arch_trap_decode(const struct arch_trapframe *tf);
void arch_trap_init(void);
void arch_user_init(struct arch_trapframe *tf, addr_t pc, addr_t sp);
_Noreturn void arch_user_enter(struct arch_trapframe *tf);

// Keep the frame here for user entry and every subsequent trap from user mode.
static inline struct arch_trapframe *
arch_user_frame(addr_t kernel_stack_top)
{
  return (struct arch_trapframe *)(kernel_stack_top - ARCH_USER_STACK_RESERVE -
                                  sizeof(struct arch_trapframe));
}

// A newly scheduled entry must transfer control without returning.
void arch_context_init(struct arch_context *ctx, addr_t stack_top, void (*entry)(void));
void arch_context_switch(struct arch_context *old, const struct arch_context *next);
// The scheduler owns the FP image. Build kernel C without FP/SIMD register use.
void arch_fp_enable(void);
void arch_fp_save(struct arch_fpstate *state);
void arch_fp_restore(const struct arch_fpstate *state);

uint64 arch_irq_save(void);
void arch_irq_restore(uint64 state);
void arch_irq_enable(void);
void arch_irq_disable(void);
void arch_cpu_wait(void);
void arch_cpu_local_set(void *local);
void *arch_cpu_local_get(void);

uint64 arch_counter_read(void);
// Deadlines are absolute counter ticks. Enable the local interrupt separately.
int arch_timer_set(uint64 deadline);
void arch_timer_stop(void);
void arch_icache_sync(const void *start, size_t length);

#define ARCH_VM_WRITE  0x01
#define ARCH_VM_EXEC   0x02
#define ARCH_VM_USER   0x04
#define ARCH_VM_DEVICE 0x08

#define ARCH_VM_INVALID  (-1)
#define ARCH_VM_CONFLICT (-2)
#define ARCH_VM_NOMEM    (-3)
#define ARCH_VM_ABSENT   (-4)
#define ARCH_INVALID_PA  (~(addr_t)0)

// Allocations return a page-aligned PA or ARCH_INVALID_PA. table_va() must
// provide a permanent writable kernel alias for each allocated table page.
struct arch_vm_ops {
  void *ctx;
  addr_t (*alloc_table)(void *ctx);
  void (*free_table)(void *ctx, addr_t pa);
  uint64 *(*table_va)(void *ctx, addr_t pa);
};

struct arch_vm {
  const struct arch_vm_ops *ops;
  addr_t root;
  int kernel;
  int shared_kernel;
};

struct arch_mapping {
  addr_t pa;       // physical address corresponding to the queried VA
  size_t size;    // size of the leaf
  unsigned flags;
};

int arch_vm_init(struct arch_vm *vm, const struct arch_vm_ops *ops, int kernel);
// Release table pages after all CPUs have left this root. Leaf frames belong
// to their callers. On RV64, destroy users before destroying the shared root.
void arch_vm_destroy(struct arch_vm *vm);

// All mappings are readable. Map, protect and unmap act on a single aligned
// leaf (4 KiB, 2 MiB or 1 GiB). The caller serializes access to the tables.
// Empty subtables live until destroy, so unmap never frees a translation table.
// On RV64, fence remote harts before exposing a change or reclaiming a frame.
int arch_vm_map(struct arch_vm *vm, addr_t va, addr_t pa, size_t size, unsigned flags);
int arch_vm_unmap(struct arch_vm *vm, addr_t va, size_t size);
int arch_vm_protect(struct arch_vm *vm, addr_t va, size_t size, unsigned flags);
int arch_vm_lookup(const struct arch_vm *vm, addr_t va, struct arch_mapping *mapping);
void arch_tlb_sync(void);

// Enable translation once per CPU. Activate switches roots after that, using
// the kernel root alone if user is NULL. Mask interrupts for both operations
// and keep the running code and stack mapped at the same addresses throughout.
void arch_mmu_enable(const struct arch_vm *kernel, const struct arch_vm *user);
void arch_vm_activate(const struct arch_vm *kernel, const struct arch_vm *user);
