#include "asm.h"

.section .text.arch_entry, "ax"
.balign 4
.global arch_primary_entry
.type arch_primary_entry, @function
arch_primary_entry:
    csrci sstatus, RV_SSTATUS_SIE
    csrw sie, zero
    csrw sscratch, zero
    la sp, .Lboot_stack_top
    li a2, 0
    li a3, 0
    call arch_boot
    j .Lhalt
.size arch_primary_entry, .-arch_primary_entry

.global arch_secondary_entry
.type arch_secondary_entry, @function
arch_secondary_entry:
    csrci sstatus, RV_SSTATUS_SIE
    csrw sie, zero
    csrw sscratch, zero
    ld sp, 0(a1)
    ld a1, 8(a1)
    call arch_secondary
.size arch_secondary_entry, .-arch_secondary_entry

.Lhalt:
    wfi
    j .Lhalt

.section .bss.arch_stack, "aw", @nobits
.balign 16
    .skip 16384
.Lboot_stack_top:

.section .note.GNU-stack, "", @progbits
