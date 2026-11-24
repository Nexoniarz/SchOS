#include "../arch.h"

#define PLIC_ENABLE_BASE     0x002000
#define PLIC_ENABLE_STRIDE   0x80
#define PLIC_CONTEXT_BASE    0x200000
#define PLIC_CONTEXT_STRIDE  0x1000
#define PLIC_CLAIM           4
#define PLIC_MAX_SOURCE      1023
#define PLIC_MAX_CONTEXTS    15872

static int
valid_context(const struct riscv64_plic *plic, unsigned context)
{
  return plic->base && plic->sources <= PLIC_MAX_SOURCE &&
         context < plic->contexts && context < PLIC_MAX_CONTEXTS;
}

static int
valid_source(const struct riscv64_plic *plic, unsigned irq)
{
  return plic->base && irq > 0 && irq <= plic->sources && irq <= PLIC_MAX_SOURCE;
}

static volatile uint32 *
plic_reg(const struct riscv64_plic *plic, size_t offset)
{
  return (volatile uint32 *)(plic->base + offset);
}

static void
plic_barrier(void)
{
  __asm__ volatile("fence iorw, iorw" ::: "memory");
}

int
riscv64_plic_init_context(const struct riscv64_plic *plic, unsigned context)
{
  if (!valid_context(plic, context))
    return -1;
  size_t enables = PLIC_ENABLE_BASE + context * PLIC_ENABLE_STRIDE;
  for (unsigned word = 0; word <= plic->sources / 32; word++)
    *plic_reg(plic, enables + 4 * word) = 0;
  *plic_reg(plic, PLIC_CONTEXT_BASE + context * PLIC_CONTEXT_STRIDE) = 0;
  plic_barrier();
  return 0;
}

int
riscv64_plic_priority(const struct riscv64_plic *plic, unsigned irq, unsigned priority)
{
  if (!valid_source(plic, irq))
    return -1;
  volatile uint32 *reg = plic_reg(plic, 4 * irq);
  *reg = priority;
  plic_barrier();
  return *reg == priority ? 0 : -1;
}

int
riscv64_plic_enable(const struct riscv64_plic *plic, unsigned context, unsigned irq, int enable)
{
  if (!valid_context(plic, context) || !valid_source(plic, irq))
    return -1;
  size_t offset = PLIC_ENABLE_BASE + context * PLIC_ENABLE_STRIDE + 4 * (irq / 32);
  volatile uint32 *reg = plic_reg(plic, offset);
  uint32 bit = 1U << (irq % 32);
  *reg = (*reg & ~bit) | (enable ? bit : 0);
  plic_barrier();
  return 0;
}

unsigned
riscv64_plic_claim(const struct riscv64_plic *plic, unsigned context)
{
  if (!valid_context(plic, context))
    return 0;
  unsigned irq = *plic_reg(plic, PLIC_CONTEXT_BASE + context * PLIC_CONTEXT_STRIDE + PLIC_CLAIM);
  plic_barrier();
  return irq;
}

void
riscv64_plic_complete(const struct riscv64_plic *plic, unsigned context, unsigned irq)
{
  if (valid_context(plic, context) && valid_source(plic, irq)) {
    plic_barrier();
    *plic_reg(plic, PLIC_CONTEXT_BASE + context * PLIC_CONTEXT_STRIDE + PLIC_CLAIM) = irq;
    plic_barrier();
  }
}
