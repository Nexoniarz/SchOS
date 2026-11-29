#pragma once

// Eflags register
#define FL_CF           0x00000001      // Carry Flag
#define FL_PF           0x00000004      // Parity Flag
#define FL_AF           0x00000010      // Auxiliary carry Flag
#define FL_ZF           0x00000040      // Zero Flag
#define FL_SF           0x00000080      // Sign Flag
#define FL_TF           0x00000100      // Trap Flag
#define FL_IF           0x00000200      // Interrupt Enable
#define FL_DF           0x00000400      // Direction Flag
#define FL_OF           0x00000800      // Overflow Flag
#define FL_IOPL_MASK    0x00003000      // I/O Privilege Level bitmask
#define FL_NT           0x00004000      // Nested Task
#define FL_RF           0x00010000      // Resume Flag
#define FL_VM           0x00020000      // Virtual 8086 mode
#define FL_AC           0x00040000      // Alignment Check
#define FL_VIF          0x00080000      // Virtual Interrupt Flag
#define FL_VIP          0x00100000      // Virtual Interrupt Pending
#define FL_ID           0x00200000      // ID flag

// Control Register flags
#define CR0_PE          0x00000001      // Protection Enable
#define CR0_MP          0x00000002      // Monitor coProcessor
#define CR0_EM          0x00000004      // Emulation
#define CR0_TS          0x00000008      // Task Switched
#define CR0_ET          0x00000010      // Extension Type
#define CR0_NE          0x00000020      // Numeric Errror
#define CR0_WP          0x00010000      // Write Protect
#define CR0_AM          0x00040000      // Alignment Mask
#define CR0_NW          0x20000000      // Not Writethrough
#define CR0_CD          0x40000000      // Cache Disable
#define CR0_PG          0x80000000      // Paging

#define CR4_PSE         0x00000010      // Page size extension
#define CR4_PAE         0x00000020      // Physical address extensions
#define CR4_OSXFSR      0x00000200      // OS supports FXSAVE and FXRSTOR
#define CR4_OSXMMEXCPT  0x00000400      // OS supports SSE exceptions

// Model specific registers
#define MSR_EFER        0xC0000080      // Extended Feature Enable Register
#define MSR_STAR        0xC0000081      // Legacy Mode SYSCALL Target
#define MSR_LSTAR       0xC0000082      // Long Mode SYSCALL Target
#define MSR_CSTAR       0xC0000083      // Compatibility Mode SYSCALL Target
#define MSR_SFMASK      0xC0000084      // SYSCALL Flag Mask

// Segment selectors
#define SEG_KCODE    1  
#define SEG_KDATA    2  
#define SEG_UCODE32  3  
#define SEG_UDATA    4  
#define SEG_UCODE    5  
#define SEG_KCPU     6  
#define SEG_TSS      7  // TSS takes 2 slots in 64-bit GDT

#define NSEGS        9

#define DPL_USER     0x3

#define USER_CS      ((SEG_UCODE<<3)|DPL_USER)
#define USER_DS      ((SEG_UDATA<<3)|DPL_USER)
#define KERNEL_CS    (SEG_KCODE<<3)

#ifndef __ASSEMBLER__
// Segment Descriptor
struct segdesc {
  uint32 lim_15_0 : 16;  // Low bits of segment limit
  uint32 base_15_0 : 16; // Low bits of segment base address
  uint32 base_23_16 : 8; // Middle bits of segment base address
  uint32 type : 4;       // Segment type
  uint32 s : 1;          // 0 = system, 1 = application
  uint32 dpl : 2;        // Descriptor Privilege Level
  uint32 p : 1;          // Present
  uint32 lim_19_16 : 4;  // High bits of segment limit
  uint32 avl : 1;        // Available for software use
  uint32 l : 1;          // 1 = 64-bit segment (Long mode)
  uint32 db : 1;         // 0 = 16-bit, 1 = 32-bit
  uint32 g : 1;          // Granularity
  uint32 base_31_24 : 8; // High bits of segment base address
};

// 64-bit System Segment Descriptor (e.g., TSS)
struct desclong {
  struct segdesc sd;
  uint32 base_63_32;     // High bits of 64-bit base address
  uint32 res;            // Reserved
};

#define SEG(type, base, lim, dpl) (struct segdesc)    \
{ ((lim) >> 12) & 0xffff, (uint32)(base) & 0xffff,    \
  ((uint32)(base) >> 16) & 0xff, type, 1, dpl, 1,     \
  (uint32)(lim) >> 28, 0, 1, 0, 1, (uint32)(base) >> 24 }

#endif

// Application segment type bits
#define STA_X        0x8     // Executable segment
#define STA_W        0x2     // Writeable (non-executable)
#define STA_R        0x2     // Readable (executable)

// System segment type bits
#define STS_T64A     0x9     // Available 64-bit TSS
#define STS_T64B     0xB     // Busy 64-bit TSS
#define STS_IG64     0xE     // 64-bit Interrupt Gate
#define STS_TG64     0xF     // 64-bit Trap Gate

// Page table structure: 4 levels
#define PMX(va)         (((addr_t)(va) >> 39) & 0x1FF)
#define PDPX(va)        (((addr_t)(va) >> 30) & 0x1FF)
#define PDX(va)         (((addr_t)(va) >> 21) & 0x1FF)
#define PTX(va)         (((addr_t)(va) >> 12) & 0x1FF)

#define PGSIZE          4096
#define PXMASK          0x1FF

#define PGROUNDUP(sz)  (((sz)+((addr_t)PGSIZE-1)) & ~((addr_t)(PGSIZE-1)))
#define PGROUNDDOWN(a) (((a)) & ~((addr_t)(PGSIZE-1)))

// Page table/directory entry flags
#define PTE_P           0x001   // Present
#define PTE_W           0x002   // Writeable
#define PTE_U           0x004   // User
#define PTE_PWT         0x008   // Write-Through
#define PTE_PCD         0x010   // Cache-Disable
#define PTE_A           0x020   // Accessed
#define PTE_D           0x040   // Dirty
#define PTE_PS          0x080   // Page Size (Huge Page)
// The same bit in a 4 KB entry is PAT bit 2: with PCD=PWT=0 it selects PAT
// entry 4, which pat_init() makes write-combining.
#define PTE_PAT_WC      0x080
// No execute. Bit 63, so it is not in PTE_FLAGS() and not in an int: set it
// with vm_set_nx() or vm_protect_range(), and only while nx_enabled -- with
// EFER.NXE clear it is a reserved bit and the page faults on every access.
#define PTE_NX          (1ULL << 63)
#define EFER_NXE        (1ULL << 11)

#define PTE_ADDR(pte) ((addr_t)(pte) & 0x000FFFFFFFFFF000ull)
#define PTE_FLAGS(pte)  ((addr_t)(pte) &  0xFFF)

// A page written out to a swap area (kernel/core/swapout.c). The entry is not
// present, so the processor ignores every other bit, and these say where the
// page went: the slot in bits 12-51, the area in 52-55, and what the page was
// allowed to do in two of the bits the processor leaves to software. PTE_U is
// left clear on purpose -- several paths read it as "something is mapped here".
// A non-present entry that is not 0 and not this is a bug.
#define PTE_SWAP_NOU    0x100ULL       // mprotect() made it PROT_NONE while out
#define PTE_SWAP        0x200ULL       // AVL bit 9: this is a swap entry
#define PTE_SWAP_W      0x400ULL       // the page was writable
#define PTE_SWAP_NX     0x800ULL       // the page was not executable
#define pte_is_swap(e)  (((e) & (PTE_P | PTE_SWAP)) == PTE_SWAP)
#define pte_swap_slot(e) (((uint64)(e) >> 12) & 0xFFFFFFFFFFULL)
#define pte_swap_area(e) ((int)(((uint64)(e) >> 52) & 0xF))
#define pte_mkswap(area, slot, old)                                     \
  (PTE_SWAP | ((uint64)(slot) << 12) | ((uint64)(area) << 52) |         \
   (((old) & PTE_W) ? PTE_SWAP_W : 0) | (((old) & PTE_NX) ? PTE_SWAP_NX : 0) | \
   (((old) & PTE_U) ? 0 : PTE_SWAP_NOU))
// What a swap entry maps back as, with the frame at pa.
#define pte_unswap(e, pa)                                               \
  ((pa) | PTE_P | (((e) & PTE_SWAP_NOU) ? 0 : PTE_U) |                  \
   (((e) & PTE_SWAP_W) ? PTE_W : 0) | (((e) & PTE_SWAP_NX) ? PTE_NX : 0))
