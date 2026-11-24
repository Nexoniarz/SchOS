#include "asm.h"

.section .text.arch_vectors, "ax"
.balign 2048
.global arm64_vectors
.type arm64_vectors, %object
arm64_vectors:
.macro vector number
    .balign 128
    msr spsel, #1
    sub sp, sp, #ARM64_TF_SIZE
    stp x0, x1, [sp]
    mov x0, #\number
    b .Lsave
.endm
    vector 0
    vector 1
    vector 2
    vector 3
    vector 4
    vector 5
    vector 6
    vector 7
    vector 8
    vector 9
    vector 10
    vector 11
    vector 12
    vector 13
    vector 14
    vector 15
.balign 2048
.size arm64_vectors, .-arm64_vectors

.Lsave:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    str x0, [sp, #ARM64_TF_VECTOR]
    str xzr, [sp, #(ARM64_TF_VECTOR + 8)]

    // EL1h used this stack. EL1t and lower levels used SP_EL0.
    and x0, x0, #12
    cmp x0, #4
    mrs x1, sp_el0
    add x2, sp, #ARM64_TF_SIZE
    csel x1, x2, x1, eq
    mrs x2, elr_el1
    stp x1, x2, [sp, #ARM64_TF_SP]
    mrs x1, spsr_el1
    mrs x2, esr_el1
    stp x1, x2, [sp, #ARM64_TF_STATUS]
    mrs x1, far_el1
    str x1, [sp, #ARM64_TF_FAR]

    mov x0, sp
    bl arch_trap
    msr daifset, #0xf
    b .Lrestore

.global arch_user_enter
.type arch_user_enter, %function
arch_user_enter:
    msr daifset, #0xf
    mov sp, x0
.Lrestore:
    ldp x1, x2, [sp, #ARM64_TF_SP]
    ldr x0, [sp, #ARM64_TF_STATUS]
    tbnz x0, #0, 1f             // EL1h resumes with SP_EL1
    msr sp_el0, x1
1:
    msr elr_el1, x2
    msr spsr_el1, x0
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    add sp, sp, #ARM64_TF_SIZE
    eret
.size arch_user_enter, .-arch_user_enter

.section .note.GNU-stack, "", %progbits
