#include "../arch.h"
#include "asm.h"

#define CHECK_OFFSET(type, field, offset) \
  _Static_assert(__builtin_offsetof(struct type, field) == offset, #type "." #field)
CHECK_OFFSET(arch_trapframe, pc, RV_TF_PC);
CHECK_OFFSET(arch_trapframe, status, RV_TF_STATUS);
CHECK_OFFSET(arch_trapframe, cause, RV_TF_CAUSE);
CHECK_OFFSET(arch_trapframe, tval, RV_TF_TVAL);
CHECK_OFFSET(arch_context, sp, RV_CTX_SP);
CHECK_OFFSET(arch_context, s, RV_CTX_S);
CHECK_OFFSET(arch_fpstate, fcsr, RV_FP_FCSR);
_Static_assert(sizeof(struct arch_trapframe) == RV_TF_SIZE, "trapframe size");

extern void riscv64_trap_entry(void);

void
arch_trap_init(void)
{
  __asm__ volatile("csrw sscratch, zero; csrw stvec, %0" :: "r"(riscv64_trap_entry) : "memory");
}

struct arch_trap_info
arch_trap_decode(const struct arch_trapframe *tf)
{
  const uint64 interrupt = 1UL << 63;
  struct arch_trap_info info = {
    .kind = ARCH_TRAP_EXCEPTION,
    .cause = tf->cause & ~interrupt,
    .address = tf->tval,
    .user = (tf->status & RV_SSTATUS_SPP) == 0,
  };

  if (tf->cause & interrupt) {
    switch (info.cause) {
    case RISCV64_IRQ_SOFTWARE: info.kind = ARCH_TRAP_IPI; break;
    case RISCV64_IRQ_TIMER:    info.kind = ARCH_TRAP_TIMER; break;
    default:                  info.kind = ARCH_TRAP_IRQ; break;
    }
  } else {
    switch (info.cause) {
    case 8:  info.kind = ARCH_TRAP_SYSCALL; break;
    case 12: info.kind = ARCH_TRAP_PAGE_FAULT; info.instruction = 1; break;
    case 13: info.kind = ARCH_TRAP_PAGE_FAULT; break;
    case 15: info.kind = ARCH_TRAP_PAGE_FAULT; info.write = 1; break;
    }
  }
  return info;
}

void
arch_user_init(struct arch_trapframe *tf, addr_t pc, addr_t sp)
{
  *tf = (struct arch_trapframe){ .pc = pc, .status = RV_SSTATUS_SPIE, .x[2] = sp };
}

void
arch_context_init(struct arch_context *ctx, addr_t stack_top, void (*entry)(void))
{
  *ctx = (struct arch_context){ .sp = stack_top, .ra = (addr_t)entry };
}

void
arch_fp_enable(void)
{
  __asm__ volatile("csrs sstatus, %0" :: "r"((uint64)RV_SSTATUS_FS) : "memory");
}

void
riscv64_user_fp_enable(struct arch_trapframe *tf)
{
  tf->status = (tf->status & ~((uint64)RV_SSTATUS_FS)) | (2UL << 13);
}

void
arch_cpu_local_set(void *local)
{
  __asm__ volatile("mv tp, %0" :: "r"(local) : "memory");
}

void *
arch_cpu_local_get(void)
{
  void *local;
  __asm__ volatile("mv %0, tp" : "=r"(local) :: "memory");
  return local;
}

uint64
arch_irq_save(void)
{
  uint64 state;
  __asm__ volatile("csrrci %0, sstatus, %1" : "=r"(state) : "i"(RV_SSTATUS_SIE) : "memory");
  return state;
}

void
arch_irq_restore(uint64 state)
{
  if (state & RV_SSTATUS_SIE)
    arch_irq_enable();
  else
    arch_irq_disable();
}

void
arch_irq_enable(void)
{
  __asm__ volatile("csrsi sstatus, %0" :: "i"(RV_SSTATUS_SIE) : "memory");
}

void
arch_irq_disable(void)
{
  __asm__ volatile("csrci sstatus, %0" :: "i"(RV_SSTATUS_SIE) : "memory");
}

void
riscv64_irq_enable(enum riscv64_irq irq)
{
  __asm__ volatile("csrs sie, %0" :: "r"(1UL << irq) : "memory");
}

void
riscv64_irq_disable(enum riscv64_irq irq)
{
  __asm__ volatile("csrc sie, %0" :: "r"(1UL << irq) : "memory");
}

void
riscv64_ipi_ack(void)
{
  __asm__ volatile("csrci sip, 2" ::: "memory");
}

void
arch_cpu_wait(void)
{
  __asm__ volatile("wfi" ::: "memory");
}

uint64
arch_counter_read(void)
{
  uint64 ticks;
  __asm__ volatile("rdtime %0" : "=r"(ticks) :: "memory");
  return ticks;
}

void
arch_icache_sync(const void *start, size_t length)
{
  (void)start;
  if (length != 0)
    __asm__ volatile("fence rw, rw; fence.i" ::: "memory");
}
