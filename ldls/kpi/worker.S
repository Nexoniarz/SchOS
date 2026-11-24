// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/syscall.h"

.text
.globl kpi_spawn_worker
kpi_spawn_worker:
    // clone(flags, stack, 0, child_tid, 0). The child has its own stack.
    sub $16, %rsi
    mov %rdx, (%rsi)
    mov %rcx, 8(%rsi)
    xor %edx, %edx
    mov %r8, %r10
    xor %r8d, %r8d
    mov $SYS_clone, %eax
    syscall
    test %rax, %rax
    jz .Lchild
    ret
.Lchild:
    xor %ebp, %ebp
    pop %rax
    pop %rdi
    call *%rax
    xor %edi, %edi
    mov $SYS_exit, %eax
    syscall
    ud2

.globl kpi_thread_id
kpi_thread_id:
    mov $SYS_gettid, %eax
    syscall
    ret

.globl kpi_thread_yield
kpi_thread_yield:
    mov $SYS_sched_yield, %eax
    syscall
    ret

.section .note.GNU-stack,"",@progbits
