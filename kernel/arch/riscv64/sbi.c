#include "../arch.h"

#define SBI_BASE   0x10
#define SBI_TIME   0x54494d45
#define SBI_IPI    0x735049
#define SBI_RFENCE 0x52464e43
#define SBI_HSM    0x48534d
#define SBI_SRST   0x53525354

struct sbi_result {
  int64 error;
  int64 value;
};

static struct sbi_result
sbi_call(uint64 ext, uint64 fn, uint64 arg0, uint64 arg1, uint64 arg2, uint64 arg3)
{
  register uint64 a0 __asm__("a0") = arg0;
  register uint64 a1 __asm__("a1") = arg1;
  register uint64 a2 __asm__("a2") = arg2;
  register uint64 a3 __asm__("a3") = arg3;
  register uint64 a6 __asm__("a6") = fn;
  register uint64 a7 __asm__("a7") = ext;
  __asm__ volatile("ecall" : "+r"(a0), "+r"(a1)
                   : "r"(a2), "r"(a3), "r"(a6), "r"(a7) : "memory");
  return (struct sbi_result){ (int64)a0, (int64)a1 };
}

int
arch_timer_set(uint64 deadline)
{
  return (int)sbi_call(SBI_TIME, 0, deadline, 0, 0, 0).error;
}

void
arch_timer_stop(void)
{
  arch_timer_set(~0UL);
}

int64
riscv64_sbi_probe(uint64 extension)
{
  struct sbi_result res = sbi_call(SBI_BASE, 3, extension, 0, 0, 0);
  return res.error ? res.error : res.value;
}

int64
riscv64_cpu_start(uint64 hart, addr_t entry, addr_t boot_record)
{
  __asm__ volatile("fence rw, rw" ::: "memory");
  return sbi_call(SBI_HSM, 0, hart, entry, boot_record, 0).error;
}

int64
riscv64_cpu_stop(void)
{
  return sbi_call(SBI_HSM, 1, 0, 0, 0, 0).error;
}

int64
riscv64_system_reset(void)
{
  return sbi_call(SBI_SRST, 0, 1, 0, 0, 0).error;
}

int64
riscv64_system_off(void)
{
  return sbi_call(SBI_SRST, 0, 0, 0, 0, 0).error;
}

int64
riscv64_send_ipi(uint64 hart_mask, uint64 hart_base)
{
  __asm__ volatile("fence rw, rw" ::: "memory");
  return sbi_call(SBI_IPI, 0, hart_mask, hart_base, 0, 0).error;
}

int64
riscv64_remote_tlb_sync(uint64 hart_mask, uint64 hart_base)
{
  __asm__ volatile("fence rw, rw" ::: "memory");
  return sbi_call(SBI_RFENCE, 1, hart_mask, hart_base, 0, 0).error;
}

int64
riscv64_remote_icache_sync(uint64 hart_mask, uint64 hart_base)
{
  __asm__ volatile("fence rw, rw" ::: "memory");
  return sbi_call(SBI_RFENCE, 0, hart_mask, hart_base, 0, 0).error;
}
