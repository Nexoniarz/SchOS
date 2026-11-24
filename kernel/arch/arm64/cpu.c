#include "../arch.h"
#include "asm.h"

#define CHECK_OFFSET(type, field, offset) \
  _Static_assert(__builtin_offsetof(struct type, field) == offset, #type "." #field)
CHECK_OFFSET(arch_trapframe, sp, ARM64_TF_SP);
CHECK_OFFSET(arch_trapframe, pc, ARM64_TF_PC);
CHECK_OFFSET(arch_trapframe, status, ARM64_TF_STATUS);
CHECK_OFFSET(arch_trapframe, esr, ARM64_TF_ESR);
CHECK_OFFSET(arch_trapframe, far, ARM64_TF_FAR);
CHECK_OFFSET(arch_trapframe, vector, ARM64_TF_VECTOR);
CHECK_OFFSET(arch_context, sp, ARM64_CTX_SP);
CHECK_OFFSET(arch_fpstate, fpcr, ARM64_FP_FPCR);
CHECK_OFFSET(arch_fpstate, fpsr, ARM64_FP_FPSR);
_Static_assert(sizeof(struct arch_trapframe) == ARM64_TF_SIZE, "trapframe size");

extern const char arm64_vectors[];

void
arch_trap_init(void)
{
  __asm__ volatile("msr vbar_el1, %0; isb" :: "r"(arm64_vectors) : "memory");
}

struct arch_trap_info
arch_trap_decode(const struct arch_trapframe *tf)
{
  struct arch_trap_info info = {
    .kind = ARCH_TRAP_EXCEPTION,
    .cause = tf->esr,
    .user = (tf->status & 15) == 0,
  };

  if ((tf->vector & 3) == 1) {
    info.kind = ARCH_TRAP_IRQ;
    info.cause = tf->vector;
    return info;
  }
  if ((tf->vector & 3) != 0)
    return info;

  unsigned ec = (tf->esr >> 26) & 0x3f;
  if (ec == 0x15 && info.user) {
    info.kind = ARCH_TRAP_SYSCALL;
  } else if (ec == 0x20 || ec == 0x21 || ec == 0x24 || ec == 0x25) {
    unsigned fsc = tf->esr & 0x3f;
    info.instruction = ec == 0x20 || ec == 0x21;
    info.write = !info.instruction && (tf->esr & (1UL << 6)) != 0;
    if (!(tf->esr & (1UL << 10))) {  // FAR is valid
      info.address = tf->far;
      if (fsc >= 4 && fsc <= 15)
        info.kind = ARCH_TRAP_PAGE_FAULT;
    }
  }
  return info;
}

void
arch_user_init(struct arch_trapframe *tf, addr_t pc, addr_t sp)
{
  *tf = (struct arch_trapframe){ .pc = pc, .sp = sp };
}

void
arch_context_init(struct arch_context *ctx, addr_t stack_top, void (*entry)(void))
{
  *ctx = (struct arch_context){ .sp = stack_top, .x19_x30[11] = (addr_t)entry };
}

void
arch_fp_enable(void)
{
  uint64 cpacr;
  __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
  cpacr |= 3UL << 20;
  __asm__ volatile("msr cpacr_el1, %0; isb" :: "r"(cpacr) : "memory");
}

void
arch_cpu_local_set(void *local)
{
  __asm__ volatile("msr tpidr_el1, %0" :: "r"(local) : "memory");
}

void *
arch_cpu_local_get(void)
{
  void *local;
  __asm__ volatile("mrs %0, tpidr_el1" : "=r"(local) :: "memory");
  return local;
}

void
arm64_user_tls_set(addr_t tls)
{
  __asm__ volatile("msr tpidr_el0, %0" :: "r"(tls) : "memory");
}

addr_t
arm64_user_tls_get(void)
{
  addr_t tls;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tls) :: "memory");
  return tls;
}

uint64
arch_irq_save(void)
{
  uint64 state;
  __asm__ volatile("mrs %0, daif; msr daifset, #2" : "=r"(state) :: "memory");
  return state;
}

void
arch_irq_restore(uint64 state)
{
  if (state & (1UL << 7))
    arch_irq_disable();
  else
    arch_irq_enable();
}

void
arch_irq_enable(void)
{
  __asm__ volatile("msr daifclr, #2" ::: "memory");
}

void
arch_irq_disable(void)
{
  __asm__ volatile("msr daifset, #2" ::: "memory");
}

void
arch_cpu_wait(void)
{
  __asm__ volatile("wfi" ::: "memory");
}

uint64
arm64_cpu_id(void)
{
  uint64 mpidr;
  __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
  return mpidr & 0xff00ffffffUL;
}

uint64
arch_counter_read(void)
{
  uint64 ticks;
  __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(ticks) :: "memory");
  return ticks;
}

uint32
arm64_counter_frequency(void)
{
  uint64 freq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  return freq;
}

int
arch_timer_set(uint64 deadline)
{
  __asm__ volatile("msr cntp_cval_el0, %0; msr cntp_ctl_el0, %1; isb"
                   :: "r"(deadline), "r"(1UL) : "memory");
  return 0;
}

void
arch_timer_stop(void)
{
  __asm__ volatile("msr cntp_ctl_el0, xzr; isb" ::: "memory");
}

void
arch_icache_sync(const void *start, size_t length)
{
  if (length == 0)
    return;
  addr_t first = (addr_t)start;
  addr_t last = first + length - 1;
  uint64 ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  size_t dline = 4UL << ((ctr >> 16) & 15);
  size_t iline = 4UL << (ctr & 15);

  for (addr_t p = first & ~(dline - 1);; p += dline) {
    __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
    if (p == (last & ~(dline - 1)))
      break;
  }
  __asm__ volatile("dsb ish" ::: "memory");
  for (addr_t p = first & ~(iline - 1);; p += iline) {
    __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
    if (p == (last & ~(iline - 1)))
      break;
  }
  __asm__ volatile("dsb ish; isb" ::: "memory");
}
