#include "asm.h"

.text
.global arch_context_switch
.type arch_context_switch, @function
arch_context_switch:
    sd ra, 0(a0)
    sd sp, RV_CTX_SP(a0)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11
    sd s\n, (RV_CTX_S + 8 * \n)(a0)
    .endr

    ld ra, 0(a1)
    ld sp, RV_CTX_SP(a1)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11
    ld s\n, (RV_CTX_S + 8 * \n)(a1)
    .endr
    ret
.size arch_context_switch, .-arch_context_switch

// The kernel uses the integer ABI; these two routines access the D extension.
.option push
.option arch, +d
.global arch_fp_save
.type arch_fp_save, @function
arch_fp_save:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fsd f\n, (8 * \n)(a0)
    .endr
    frcsr a1
    sd a1, RV_FP_FCSR(a0)
    ret
.size arch_fp_save, .-arch_fp_save

.global arch_fp_restore
.type arch_fp_restore, @function
arch_fp_restore:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fld f\n, (8 * \n)(a0)
    .endr
    ld a1, RV_FP_FCSR(a0)
    fscsr a1
    ret
.size arch_fp_restore, .-arch_fp_restore
.option pop

.section .note.GNU-stack, "", @progbits
