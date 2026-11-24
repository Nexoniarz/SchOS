#include "../arch.h"

static int64
psci_call(enum arm64_psci_conduit conduit, uint32 fn, uint64 arg0,
          uint64 arg1, uint64 arg2)
{
  register uint64 x0 __asm__("x0") = fn;
  register uint64 x1 __asm__("x1") = arg0;
  register uint64 x2 __asm__("x2") = arg1;
  register uint64 x3 __asm__("x3") = arg2;
#define PSCI_CALL(insn) \
  __asm__ volatile(insn " #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: \
                   "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", \
                   "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory")
  if (conduit == ARM64_PSCI_HVC)
    PSCI_CALL("hvc");
  else
    PSCI_CALL("smc");
#undef PSCI_CALL
  return (int32)x0;
}

int64
arm64_cpu_start(enum arm64_psci_conduit conduit, uint64 mpidr,
                addr_t entry, addr_t boot_record)
{
  __asm__ volatile("dsb sy" ::: "memory");
  return psci_call(conduit, 0xc4000003, mpidr, entry, boot_record);
}

int64
arm64_cpu_stop(enum arm64_psci_conduit conduit)
{
  return psci_call(conduit, 0x84000002, 0, 0, 0);
}

int64
arm64_system_reset(enum arm64_psci_conduit conduit)
{
  return psci_call(conduit, 0x84000009, 0, 0, 0);
}

int64
arm64_system_off(enum arm64_psci_conduit conduit)
{
  return psci_call(conduit, 0x84000008, 0, 0, 0);
}
