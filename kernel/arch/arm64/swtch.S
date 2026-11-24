#include "asm.h"

.text
.global arch_context_switch
.type arch_context_switch, %function
arch_context_switch:
    stp x19, x20, [x0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x2, sp
    str x2, [x0, #ARM64_CTX_SP]

    ldp x19, x20, [x1]
    ldp x21, x22, [x1, #16]
    ldp x23, x24, [x1, #32]
    ldp x25, x26, [x1, #48]
    ldp x27, x28, [x1, #64]
    ldp x29, x30, [x1, #80]
    ldr x2, [x1, #ARM64_CTX_SP]
    mov sp, x2
    ret
.size arch_context_switch, .-arch_context_switch

// Kernel C is built with -mgeneral-regs-only; these routines access FP/SIMD.
.arch armv8-a
.macro fp_pairs instruction
    \instruction q0, q1, [x0]
    \instruction q2, q3, [x0, #32]
    \instruction q4, q5, [x0, #64]
    \instruction q6, q7, [x0, #96]
    \instruction q8, q9, [x0, #128]
    \instruction q10, q11, [x0, #160]
    \instruction q12, q13, [x0, #192]
    \instruction q14, q15, [x0, #224]
    \instruction q16, q17, [x0, #256]
    \instruction q18, q19, [x0, #288]
    \instruction q20, q21, [x0, #320]
    \instruction q22, q23, [x0, #352]
    \instruction q24, q25, [x0, #384]
    \instruction q26, q27, [x0, #416]
    \instruction q28, q29, [x0, #448]
    \instruction q30, q31, [x0, #480]
.endm

.global arch_fp_save
.type arch_fp_save, %function
arch_fp_save:
    fp_pairs stp
    mrs x1, fpcr
    mrs x2, fpsr
    str x1, [x0, #ARM64_FP_FPCR]
    str x2, [x0, #ARM64_FP_FPSR]
    ret
.size arch_fp_save, .-arch_fp_save

.global arch_fp_restore
.type arch_fp_restore, %function
arch_fp_restore:
    fp_pairs ldp
    ldr x1, [x0, #ARM64_FP_FPCR]
    ldr x2, [x0, #ARM64_FP_FPSR]
    msr fpcr, x1
    msr fpsr, x2
    ret
.size arch_fp_restore, .-arch_fp_restore

.section .note.GNU-stack, "", %progbits
