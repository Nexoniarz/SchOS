#include "syscall.h"
#include "traps.h"

.code64
.section .text
.global start

start:
  lea init(%rip), %rdi
  lea argv(%rip), %rsi
  mov $SYS_exec, %rax
  syscall

exit:
  mov $SYS_exit, %rax
  syscall
  jmp exit

init:
  .string "/bin/init"

.p2align 3
argv:
  .quad init
  .quad 0