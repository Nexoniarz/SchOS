.section .text.arch_entry, "ax"
.balign 16
.global arch_primary_entry
.type arch_primary_entry, %function
arch_primary_entry:
    adrp x4, .Lboot_stack_top
    add x4, x4, :lo12:.Lboot_stack_top
    bl .Lenter_el1
    bl arch_boot
    b .Lhalt
.size arch_primary_entry, .-arch_primary_entry

.global arch_secondary_entry
.type arch_secondary_entry, %function
arch_secondary_entry:
    ldp x4, x1, [x0]
    bl .Lenter_el1
    mrs x0, mpidr_el1
    movz x5, #0xffff
    movk x5, #0xff, lsl #16
    movk x5, #0xff, lsl #32
    and x0, x0, x5
    bl arch_secondary
    b .Lhalt
.size arch_secondary_entry, .-arch_secondary_entry

// Enter EL1h from a firmware handoff at EL1 or EL2 with the MMU off.
// Only x4 and higher are scratch; preserve the firmware arguments.
.Lenter_el1:
    msr daifset, #0xf
    mrs x5, CurrentEL
    cmp x5, #8
    b.eq .Lfrom_el2
    cmp x5, #4
    b.ne .Lhalt
    msr spsel, #1
    mov sp, x4
    ret

.Lfrom_el2:
    mov x5, #(1 << 31)           // EL1 executes AArch64
    msr hcr_el2, x5
    mov x5, #3                   // Permit EL1 physical counter/timer access
    msr cnthctl_el2, x5
    msr cntvoff_el2, xzr
    mov x5, #0x33ff              // Reset trap controls, preserving RES1 bits
    msr cptr_el2, x5
    mov x5, #9                   // Enable GICv3 system register access at EL1
    msr icc_sre_el2, x5
    isb
    movz x5, #0x0800
    movk x5, #0x30d0, lsl #16    // SCTLR_EL1 required RES1 bits
    msr sctlr_el1, x5
    msr sp_el1, x4
    mov x5, #0x3c5               // EL1h with DAIF masked
    msr spsr_el2, x5
    msr elr_el2, x30
    eret

.Lhalt:
    wfe
    b .Lhalt

.section .bss.arch_stack, "aw", %nobits
.balign 16
    .skip 16384
.Lboot_stack_top:

.section .note.GNU-stack, "", %progbits
