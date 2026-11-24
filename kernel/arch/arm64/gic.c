#include "../arch.h"

#define GICD_CTLR        0x0000
#define GICD_TYPER       0x0004
#define GICD_IGROUPR     0x0080
#define GICD_ISENABLER   0x0100
#define GICD_ICENABLER   0x0180
#define GICD_ICPENDR     0x0280
#define GICD_ICACTIVER   0x0380
#define GICD_IPRIORITYR  0x0400
#define GICD_ICFGR       0x0c00
#define GICD_IROUTER     0x6000

#define GICD_RWP         (1U << 31)
#define GICD_DS          (1U << 6)
#define GICD_ARE         (1U << 4)
#define GICD_GROUP1_NS   (1U << 0)
#define GICD_GROUP1      (1U << 1)

#define GICR_CTLR        0x0000
#define GICR_TYPER       0x0008
#define GICR_WAKER       0x0014
#define GICR_RWP         (1U << 3)
#define GICR_SLEEP       (1U << 1)
#define GICR_ASLEEP      (1U << 2)
#define GICR_VLPIS       (1UL << 1)
#define GICR_LAST        (1UL << 4)
#define GICR_SGI         0x10000
#define GICR_FRAME_SIZE  0x20000

static volatile uint32 *
reg32(addr_t base, size_t offset)
{
  return (volatile uint32 *)(base + offset);
}

static void
gic_barrier(void)
{
  __asm__ volatile("dsb sy" ::: "memory");
}

static int
wait_clear(volatile uint32 *reg, uint32 bits)
{
  for (unsigned retry = 0; retry < 1000000; retry++) {
    if (!(*reg & bits))
      return 0;
    __asm__ volatile("yield");
  }
  return -1;
}

static void
set_priority(addr_t base, unsigned irq)
{
  *(volatile uint8 *)(base + GICD_IPRIORITYR + irq) = 0xa0;
}

static void
set_trigger(addr_t base, unsigned irq, int edge)
{
  volatile uint32 *reg = reg32(base, GICD_ICFGR + 4 * (irq / 16));
  uint32 bit = 2U << (2 * (irq % 16));
  *reg = (*reg & ~bit) | (edge ? bit : 0);
}

int
arm64_gic_init(struct arm64_gic *gic)
{
  addr_t dist = gic->distributor;
  gic->irq_count = 0;
  if (!dist || !gic->redistributors || gic->redistributor_size < GICR_FRAME_SIZE)
    return -1;
  volatile uint32 *ctlr = reg32(dist, GICD_CTLR);
  uint32 security = *ctlr & GICD_DS;
  *ctlr = security;
  if (wait_clear(ctlr, GICD_RWP) < 0)
    return -1;

  *ctlr = security | GICD_ARE;
  if (wait_clear(ctlr, GICD_RWP) < 0 || !(*ctlr & GICD_ARE))
    return -1;

  unsigned count = ((*reg32(dist, GICD_TYPER) & 31) + 1) * 32;
  for (unsigned irq = 32; irq < count; irq += 32) {
    unsigned offset = 4 * (irq / 32);
    *reg32(dist, GICD_ICENABLER + offset) = ~0U;
    *reg32(dist, GICD_IGROUPR + offset) = ~0U;
    *reg32(dist, GICD_ICPENDR + offset) = ~0U;
    *reg32(dist, GICD_ICACTIVER + offset) = ~0U;
  }
  if (wait_clear(ctlr, GICD_RWP) < 0)
    return -1;
  *ctlr = security | GICD_ARE | (security ? GICD_GROUP1 : GICD_GROUP1_NS);
  gic_barrier();
  gic->irq_count = count < 1020 ? count : 1020;
  return 0;
}

static addr_t
find_redistributor(const struct arm64_gic *gic)
{
  uint64 mpidr = arm64_cpu_id();
  uint32 affinity = ((mpidr >> 8) & 0xff000000) | (mpidr & 0xffffff);
  addr_t redist = gic->redistributors;
  size_t remaining = gic->redistributor_size;
  while (remaining >= GICR_FRAME_SIZE) {
    uint64 typer = *(volatile uint64 *)(redist + GICR_TYPER);
    if ((uint32)(typer >> 32) == affinity)
      return redist;
    size_t stride = (typer & GICR_VLPIS) ? 2 * GICR_FRAME_SIZE : GICR_FRAME_SIZE;
    if ((typer & GICR_LAST) || remaining < stride)
      break;
    redist += stride;
    remaining -= stride;
  }
  return 0;
}

addr_t
arm64_gic_local_init(const struct arm64_gic *gic)
{
  if (!gic->irq_count)
    return 0;
  addr_t redist = find_redistributor(gic);
  if (!redist)
    return 0;
  volatile uint32 *waker = reg32(redist, GICR_WAKER);
  *waker &= ~GICR_SLEEP;
  if (wait_clear(waker, GICR_ASLEEP) < 0)
    return 0;

  addr_t sgi = redist + GICR_SGI;
  *reg32(sgi, GICD_ICENABLER) = ~0U;
  if (wait_clear(reg32(redist, GICR_CTLR), GICR_RWP) < 0)
    return 0;
  *reg32(sgi, GICD_IGROUPR) = ~0U;
  *reg32(sgi, GICD_ICPENDR) = ~0U;
  *reg32(sgi, GICD_ICACTIVER) = ~0U;
  gic_barrier();

  uint64 sre;
  __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(sre));
  sre |= 1;
  __asm__ volatile("msr icc_sre_el1, %0; isb; mrs %0, icc_sre_el1"
                   : "+r"(sre) :: "memory");
  if (!(sre & 1))
    return 0;
  // EOI mode 0 drops priority and deactivates the interrupt together.
  __asm__ volatile("msr icc_ctlr_el1, xzr; msr icc_bpr1_el1, xzr; "
                   "msr icc_pmr_el1, %0; msr icc_igrpen1_el1, %1; isb"
                   :: "r"(0xffUL), "r"(1UL) : "memory");
  return redist;
}

int
arm64_gic_spi_disable(const struct arm64_gic *gic, unsigned irq)
{
  if (irq < 32 || irq >= gic->irq_count)
    return -1;
  addr_t dist = gic->distributor;
  *reg32(dist, GICD_ICENABLER + 4 * (irq / 32)) = 1U << (irq % 32);
  return wait_clear(reg32(dist, GICD_CTLR), GICD_RWP);
}

int
arm64_gic_spi_enable(const struct arm64_gic *gic, unsigned irq, uint64 mpidr, int edge)
{
  if (arm64_gic_spi_disable(gic, irq) < 0)
    return -1;
  addr_t dist = gic->distributor;
  *(volatile uint64 *)(dist + GICD_IROUTER + 8 * irq) = mpidr & 0xff00ffffffUL;
  set_priority(dist, irq);
  set_trigger(dist, irq, edge);
  gic_barrier();
  *reg32(dist, GICD_ISENABLER + 4 * (irq / 32)) = 1U << (irq % 32);
  gic_barrier();
  return 0;
}

int
arm64_gic_local_disable(addr_t redist, unsigned irq)
{
  if (!redist || irq >= 32)
    return -1;
  *reg32(redist + GICR_SGI, GICD_ICENABLER) = 1U << irq;
  return wait_clear(reg32(redist, GICR_CTLR), GICR_RWP);
}

int
arm64_gic_local_enable(addr_t redist, unsigned irq, int edge)
{
  if (arm64_gic_local_disable(redist, irq) < 0)
    return -1;
  addr_t sgi = redist + GICR_SGI;
  set_priority(sgi, irq);
  if (irq >= 16)
    set_trigger(sgi, irq, edge);
  gic_barrier();
  *reg32(sgi, GICD_ISENABLER) = 1U << irq;
  gic_barrier();
  return 0;
}

unsigned
arm64_gic_claim(void)
{
  uint64 irq;
  __asm__ volatile("mrs %0, icc_iar1_el1; dsb sy" : "=r"(irq) :: "memory");
  return irq < 1020 ? irq : ARM64_GIC_SPURIOUS;
}

void
arm64_gic_complete(unsigned irq)
{
  if (irq < 1020)
    __asm__ volatile("dsb sy; msr icc_eoir1_el1, %0; isb" :: "r"((uint64)irq) : "memory");
}

int
arm64_gic_send_sgi(unsigned irq, uint64 mpidr)
{
  unsigned target = mpidr & 0xff;
  if (irq >= 16 || target >= 16)
    return -1;
  uint64 route = ((mpidr & 0xff00000000UL) << 16)
               | ((mpidr & 0xff0000UL) << 16)
               | ((mpidr & 0xff00UL) << 8)
               | ((uint64)irq << 24) | (1UL << target);
  __asm__ volatile("dsb ishst; msr icc_sgi1r_el1, %0; isb" :: "r"(route) : "memory");
  return 0;
}
