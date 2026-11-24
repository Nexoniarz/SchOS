# SPDX-License-Identifier: GPL-2.0-or-later
#
# Hibernation's two pieces of assembly (kernel/core/hibernate.c).
#
# hib_save(ctx) is setjmp for the whole processor: it keeps the callee-saved
# registers, the stack, where to return to, and the system state a firmware
# boot throws away -- CR0, CR3, CR4, the descriptor tables, EFER, PAT, the FS
# and GS bases, the FPU -- and returns 0. The image of memory is taken right
# after, so that this record is in it.
#
# hib_resume_entry is where the boot loader jumps once it has put that image
# back (boot/uefi/main.c). It arrives on the loader's page tables, which map
# the kernel's half like the kernel's own, with interrupts off and the loader's
# stack and descriptor tables. It puts the record back and returns from
# hib_save a second time, with 1.
#
# Offsets: struct hib_ctx in include/dev/power.h.

.code64
.text

.globl hib_save
hib_save:
    mov     %rbx,   0(%rdi)
    mov     %rbp,   8(%rdi)
    mov     %r12,  16(%rdi)
    mov     %r13,  24(%rdi)
    mov     %r14,  32(%rdi)
    mov     %r15,  40(%rdi)
    lea     8(%rsp), %rax
    mov     %rax,  48(%rdi)            # the stack as the caller will see it
    mov     (%rsp), %rax
    mov     %rax,  56(%rdi)            # where hib_save returns to
    pushfq
    pop     %rax
    mov     %rax,  64(%rdi)
    mov     %cr0, %rax
    mov     %rax,  72(%rdi)
    mov     %cr3, %rax
    mov     %rax,  80(%rdi)
    mov     %cr4, %rax
    mov     %rax,  88(%rdi)
    sgdt    96(%rdi)
    sidt    112(%rdi)
    mov     %cs, %ax
    mov     %ax, 128(%rdi)
    mov     %ss, %ax
    mov     %ax, 130(%rdi)
    mov     %ds, %ax
    mov     %ax, 132(%rdi)
    mov     %es, %ax
    mov     %ax, 134(%rdi)

    mov     $0xC0000080, %ecx          # EFER
    rdmsr
    mov     %eax, 136(%rdi)
    mov     %edx, 140(%rdi)
    mov     $0x277, %ecx               # PAT
    rdmsr
    mov     %eax, 144(%rdi)
    mov     %edx, 148(%rdi)
    mov     $0xC0000100, %ecx          # FS base
    rdmsr
    mov     %eax, 152(%rdi)
    mov     %edx, 156(%rdi)
    mov     $0xC0000101, %ecx          # GS base
    rdmsr
    mov     %eax, 160(%rdi)
    mov     %edx, 164(%rdi)
    mov     $0xC0000102, %ecx          # kernel GS base
    rdmsr
    mov     %eax, 168(%rdi)
    mov     %edx, 172(%rdi)
    rdtsc
    mov     %eax, 176(%rdi)
    mov     %edx, 180(%rdi)
    fxsave64 192(%rdi)

    xor     %eax, %eax
    ret

.globl hib_resume_entry
hib_resume_entry:
    cli
    cld
    movabs  $hib_ctx, %rdi

    # The control registers and EFER, then the kernel's own page tables. Both
    # map this code and hib_ctx where they are, so the next instruction is
    # where it should be either way.
    mov     88(%rdi), %rax
    mov     %rax, %cr4
    mov     $0xC0000080, %ecx
    mov     136(%rdi), %eax
    mov     140(%rdi), %edx
    wrmsr
    mov     72(%rdi), %rax
    mov     %rax, %cr0
    mov     80(%rdi), %rax
    mov     %rax, %cr3

    # The loader's stack is not mapped any more: the saved one, before
    # anything is pushed.
    mov     48(%rdi), %rsp
    sub     $64, %rsp

    lgdt    96(%rdi)
    lidt    112(%rdi)
    movzwl  130(%rdi), %eax
    mov     %ax, %ss
    movzwl  132(%rdi), %eax
    mov     %ax, %ds
    movzwl  134(%rdi), %eax
    mov     %ax, %es
    xor     %eax, %eax
    mov     %ax, %fs
    mov     %ax, %gs
    movzwl  128(%rdi), %eax
    push    %rax
    movabs  $1f, %rax
    push    %rax
    lretq
1:
    mov     $0x277, %ecx
    mov     144(%rdi), %eax
    mov     148(%rdi), %edx
    wrmsr
    mov     $0xC0000100, %ecx
    mov     152(%rdi), %eax
    mov     156(%rdi), %edx
    wrmsr
    mov     $0xC0000101, %ecx
    mov     160(%rdi), %eax
    mov     164(%rdi), %edx
    wrmsr
    mov     $0xC0000102, %ecx
    mov     168(%rdi), %eax
    mov     172(%rdi), %edx
    wrmsr
    fxrstor64 192(%rdi)

    mov      0(%rdi), %rbx
    mov      8(%rdi), %rbp
    mov     16(%rdi), %r12
    mov     24(%rdi), %r13
    mov     32(%rdi), %r14
    mov     40(%rdi), %r15
    mov     48(%rdi), %rsp
    pushq   64(%rdi)
    popfq
    mov     $1, %eax
    jmp     *56(%rdi)
