#include "asm.h"

.section .text.arch_vectors, "ax"
.balign 4
.global riscv64_trap_entry
.type riscv64_trap_entry, @function
riscv64_trap_entry:
    // sscratch is zero in supervisor mode and holds the kernel stack
    // pointer (below the gp/tp trailer) while executing in user mode.
    csrrw sp, sscratch, sp
    beqz sp, .Lsupervisor
    addi sp, sp, -RV_TF_SIZE
    sd t0, 40(sp)
    csrrw t0, sscratch, zero
    sd t0, 16(sp)
    sd gp, 24(sp)
    sd tp, 32(sp)
    ld gp, RV_TF_SIZE(sp)
    ld tp, (RV_TF_SIZE + 8)(sp)
    j .Lsave

.Lsupervisor:
    csrrw sp, sscratch, sp
    addi sp, sp, -RV_TF_SIZE
    sd t0, 40(sp)
    addi t0, sp, RV_TF_SIZE
    sd t0, 16(sp)
    sd gp, 24(sp)
    sd tp, 32(sp)

.Lsave:
    sd zero, 0(sp)
    sd ra, 8(sp)
    sd t1, 48(sp)
    sd t2, 56(sp)
    sd s0, 64(sp)
    sd s1, 72(sp)
    sd a0, 80(sp)
    sd a1, 88(sp)
    sd a2, 96(sp)
    sd a3, 104(sp)
    sd a4, 112(sp)
    sd a5, 120(sp)
    sd a6, 128(sp)
    sd a7, 136(sp)
    sd s2, 144(sp)
    sd s3, 152(sp)
    sd s4, 160(sp)
    sd s5, 168(sp)
    sd s6, 176(sp)
    sd s7, 184(sp)
    sd s8, 192(sp)
    sd s9, 200(sp)
    sd s10, 208(sp)
    sd s11, 216(sp)
    sd t3, 224(sp)
    sd t4, 232(sp)
    sd t5, 240(sp)
    sd t6, 248(sp)

    csrr t0, sepc
    csrr t1, sstatus
    csrr t2, scause
    sd t1, RV_TF_STATUS(sp)
    sd t2, RV_TF_CAUSE(sp)
    csrr t1, stval
    sd t1, RV_TF_TVAL(sp)
    li t1, 8                    // ECALL from U-mode; instruction is 4 bytes.
    bne t2, t1, 1f
    addi t0, t0, 4
1:
    sd t0, RV_TF_PC(sp)

    mv a0, sp
    call arch_trap
    csrci sstatus, RV_SSTATUS_SIE
    j .Lrestore
.size riscv64_trap_entry, .-riscv64_trap_entry

.global arch_user_enter
.type arch_user_enter, @function
arch_user_enter:
    csrci sstatus, RV_SSTATUS_SIE
    mv sp, a0
.Lrestore:
    ld t0, RV_TF_STATUS(sp)
    andi t1, t0, RV_SSTATUS_SPP
    bnez t1, 1f
    // A process can return on a different hart than the one it trapped on.
    addi t1, sp, RV_TF_SIZE
    sd gp, 0(t1)
    sd tp, 8(t1)
    csrw sscratch, t1
1:
    andi t0, t0, -3             // SIE stays masked until SRET restores SPIE.
    csrw sstatus, t0
    ld t0, RV_TF_PC(sp)
    csrw sepc, t0
    ld ra, 8(sp)
    ld gp, 24(sp)
    csrr t0, sscratch
    beqz t0, 2f                 // Kernel tp belongs to the current hart.
    ld tp, 32(sp)
2:
    ld t0, 40(sp)
    ld t1, 48(sp)
    ld t2, 56(sp)
    ld s0, 64(sp)
    ld s1, 72(sp)
    ld a0, 80(sp)
    ld a1, 88(sp)
    ld a2, 96(sp)
    ld a3, 104(sp)
    ld a4, 112(sp)
    ld a5, 120(sp)
    ld a6, 128(sp)
    ld a7, 136(sp)
    ld s2, 144(sp)
    ld s3, 152(sp)
    ld s4, 160(sp)
    ld s5, 168(sp)
    ld s6, 176(sp)
    ld s7, 184(sp)
    ld s8, 192(sp)
    ld s9, 200(sp)
    ld s10, 208(sp)
    ld s11, 216(sp)
    ld t3, 224(sp)
    ld t4, 232(sp)
    ld t5, 240(sp)
    ld t6, 248(sp)
    ld sp, 16(sp)
    sret
.size arch_user_enter, .-arch_user_enter

.section .note.GNU-stack, "", @progbits
