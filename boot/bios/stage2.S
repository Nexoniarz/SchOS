# Stage 2 — loaded by stage1 at 0x7E00, still in 16-bit real mode. Does the
# VBE mode setup, A20 line, and real->protected mode switch that used to
# live directly in the boot sector, then hands off to stage2main() (C) to
# draw a splash and load the actual kernel. Not sector-size-constrained —
# only bounded by STAGE2_SECTORS in bootasm.S / the Makefile.
#include "../include/asm.h"
#include "../include/memlayout.h"
#include "../include/mmu.h"

.code16
.global stage2start
stage2start:
  # Segments are already zeroed by stage1; %sp is inherited too.

  movw    $bootmsg, %si
  call    print16

  # VBE Setup. Mode info block goes at 0x30000, not 0x9000 — stage2 itself
  # is loaded starting at 0x7E00 and, with the boot-menu/progress-bar code,
  # is now big enough to reach 0x9000, so writing the VBE block there would
  # clobber stage2's own tail end. 0x30000 is clear of stage2 (ends well
  # under 0xA000), the multiboot kernel-search buffer (0x10000-0x14000),
  # and the kernel's own load address (0x100000).
  # Which mode. 0x143 is 800x600x32 and stays the default: it is the smallest
  # the system is meant to run at, and the one every path has been tested
  # against. Press R at the prompt to pick another.
  movw    $0x0143, %cx
  call    res_menu            # may return a different mode in CX

  movw    $0x3000, %ax
  movw    %ax, %es
  xorw    %di, %di            # ES:DI = 3000:0000 = flat 0x30000
  movw    $0x4F01, %ax
  int     $0x10

  # Two ways this goes wrong, and only one of them is an error return.
  #
  # A mode number the BIOS does not know fails outright, which is easy. But a
  # number it *does* know may be nothing like what was asked for: 0x146 was
  # written here as 1600x1200x32 and this VBE returns 320x200x8 for it. That
  # boots, and then the framebuffer console and Schcom both render garbage,
  # because everything above assumes 32bpp. So the depth reported in the mode
  # info block is checked before the mode is set, not after.
  cmpw    $0x004F, %ax
  jne     res_fallback
  cmpb    $32, %es:25(%di)    # mode info +25: bits per pixel
  je      res_ok

res_fallback:
  cmpw    $0x0143, %cx
  je      e820                # the fallback itself failed; give up on VBE
  movw    $0x0143, %cx
  xorw    %di, %di
  movw    $0x4F01, %ax
  int     $0x10
  cmpw    $0x004F, %ax
  jne     e820
  cmpb    $32, %es:25(%di)
  jne     e820

res_ok:
  movw    %cx, %bx
  orw     $0x4000, %bx        # bit 14: linear framebuffer
  movw    $0x4F02, %ax
  int     $0x10

  # BIOS E820 memory map — the standard firmware interface every serious
  # loader (GRUB, Linux's own boot stub, the BSDs) uses to learn the real
  # RAM layout instead of guessing. Entry count goes to flat 0x30200,
  # 24-byte entries start at 0x30208 (both inside the 0x3000 segment the
  # VBE block already claimed; verbose flag sits at +0x100). Capped at 32
  # entries so a pathological BIOS can't run us past the buffer.
e820:
  movw    $0x3000, %ax
  movw    %ax, %es
  xorl    %ebx, %ebx          # continuation cookie, 0 = first call
  movw    $0x208, %di
  xorl    %ebp, %ebp          # entry count
e820loop:
  movl    $0xE820, %eax
  movl    $0x534D4150, %edx   # 'SMAP'
  movl    $24, %ecx
  int     $0x15
  jc      e820done            # carry = end of map (or unsupported BIOS)
  cmpl    $0x534D4150, %eax
  jne     e820done
  addw    $24, %di
  incl    %ebp
  cmpl    $32, %ebp
  jae     e820done
  testl   %ebx, %ebx
  jnz     e820loop
e820done:
  movl    %ebp, %es:(0x200)
  xorw    %ax, %ax
  movw    %ax, %es

seta20.1:
  inb     $0x64, %al
  testb   $0x2, %al
  jnz     seta20.1
  movb    $0xd1, %al
  outb    %al, $0x64
seta20.2:
  inb     $0x64, %al
  testb   $0x2, %al
  jnz     seta20.2
  movb    $0xdf, %al
  outb    %al, $0x60

  lgdt    gdtdesc
  movl    %cr0, %eax
  orl     $CR0_PE, %eax
  movl    %eax, %cr0

  ljmp    $(SEG_KCODE<<3), $start32

# Print null-terminated string at DS:SI, to the screen *and* the serial port.
# Clobbers AX, BX, DX, SI.
#
# Both, because neither one alone is where the person is looking. BIOS teletype
# goes to the VGA text screen -- but `make qemu` attaches virtio-gpu alongside
# stdvga and shows that one, so the text lands on a display nobody sees. And
# `make qemu` puts the serial line on stdio, which is the terminal the developer
# is actually sitting in front of.
print16:
.Lp16loop:
  lodsb
  testb   %al, %al
  jz      .Lp16done
  pushw   %ax
  movb    $0x0E, %ah
  movw    $0x0007, %bx
  int     $0x10
  popw    %ax
  call    serial_putc
  jmp     .Lp16loop
.Lp16done:
  ret

# Write AL to COM1, preserving AX.
#
# The wait for the transmitter is bounded. A machine with no serial port reads
# 0xFF from the status register forever, and an unbounded wait there would hang
# the loader on exactly the hardware that cannot tell you why.
serial_putc:
  pushw   %ax
  pushw   %cx
  pushw   %dx
  movb    %al, %ah            # stash the character; AL is about to be an input
  movw    $0xFFFF, %cx
  movw    $0x3FD, %dx         # LSR
.Lspw:
  inb     %dx, %al
  testb   $0x20, %al          # transmitter holding register empty
  jnz     .Lspgo
  loop    .Lspw
  jmp     .Lspdone            # never drained: no port, or nothing listening
.Lspgo:
  movb    %ah, %al
  movw    $0x3F8, %dx
  outb    %al, %dx
.Lspdone:
  popw    %dx
  popw    %cx
  popw    %ax
  ret

# CF=1 and AL=byte if COM1 has one waiting, CF=0 otherwise. Clobbers AX, DX.
serial_getc:
  pushw   %dx
  movw    $0x3FD, %dx         # LSR
  inb     %dx, %al
  testb   $0x01, %al          # data ready
  jz      .Lsgnone
  movw    $0x3F8, %dx
  inb     %dx, %al
  popw    %dx
  stc
  ret
.Lsgnone:
  popw    %dx
  clc
  ret

# CF=1 and AL=key from either the BIOS keyboard or the serial line.
# Clobbers AX, DX.
#
# Both, because the menu has to answer whoever is typing. Under `make qemu` the
# serial line is stdio -- the terminal the developer is in -- while a real
# machine, or a QEMU window, has a keyboard and no serial at all. Listening to
# only one is how this shipped "working" and did nothing for the person using it.
anykey:
  movb    $0x01, %ah
  int     $0x16               # ZF=0 if the keyboard has one
  jz      .Lakserial
  xorw    %ax, %ax
  int     $0x16               # consume it
  stc
  ret
.Lakserial:
  call    serial_getc
  ret

# Offer a resolution choice, briefly.
#
# In real mode because this is the only place it can be: setting a VBE mode is
# INT 10h, and by the time stage2main.c runs we are in protected mode with no
# BIOS left to call. The kernel cannot change it either -- there is no modeset
# path, so whatever is chosen here is what the framebuffer, the console and the
# compositor all get.
#
# Four seconds, then it boots on its own. A loader that waits for a keypress is
# a machine that does not come back up after a power cut.
#
# In:  CX = default mode.  Out: CX = chosen mode.  Clobbers AX, BX, DX, SI.
res_menu:
  pushw   %cx
  movw    $resprompt, %si
  call    print16

  # Poll for ~4s. INT 1Ah tick count runs at 18.2 Hz, so 72 ticks is four
  # seconds and needs no calibration against CPU speed -- a delay loop would be
  # a different length on every machine.
  movb    $0x00, %ah
  int     $0x1A               # CX:DX = ticks since midnight
  movw    %dx, %bx            # BX = starting tick, low word
.Lrwait:
  call    anykey
  jc      .Lrkey
  movb    $0x00, %ah
  int     $0x1A
  subw    %bx, %dx
  cmpw    $72, %dx
  jb      .Lrwait
  movw    $restimeout, %si
  call    print16
  popw    %cx                 # timed out: keep the default
  ret

.Lrkey:
  orb     $0x20, %al          # crude tolower: 'R' and 'r' both land on 'r'
  cmpb    $'r', %al
  je      .Lrshow
  movw    $restimeout, %si
  call    print16
  popw    %cx                 # some other key: boot with the default
  ret

.Lrshow:
  popw    %cx                 # default is no longer needed; a pick replaces it
  movw    $resmenu, %si
  call    print16
.Lrpick:
  call    anykey
  jnc     .Lrpick
  cmpb    $'1', %al
  jb      .Lrpick
  cmpb    $'3', %al
  ja      .Lrpick

  # Echo the digit: over serial there is no local echo, so without this the
  # menu looks like it ignored the key.
  call    serial_putc
  pushw   %ax
  movb    $0x0E, %ah
  movw    $0x0007, %bx
  int     $0x10
  popw    %ax

  # Index the table: (key - '1') * 2, because each entry is one 16-bit mode.
  subb    $'1', %al
  movzbw  %al, %bx
  shlw    $1, %bx
  movw    resmodes(%bx), %cx

  movw    $resok, %si
  call    print16
  ret

# 32-bit colour throughout: the framebuffer console, the fbdev ioctls and
# Schcom all assume 32bpp, and a 24bpp mode would be a different renderer
# rather than a different number here.
#
# Numbers are the VESA/Bochs 0x140 block, and only ones actually verified to
# come back as the advertised size at 32bpp are listed. 0x146 was in here as
# 1600x1200 and returns 320x200x8, which is why the caller now checks the depth
# rather than trusting the table.
#
# Adding a preset means checking it the same way -- boot it and read the
# kernel's "VGA:" line. The real fix is to enumerate the BIOS's own mode list
# (INT 10h AX=4F00) and match on width/height, which would also allow typing an
# arbitrary size; that is the next step here, not a guess at more numbers.
resmodes:
  .word 0x0143                # 800x600    verified
  .word 0x0144                # 1024x768   verified
  .word 0x0145                # 1280x1024  verified

resprompt:
  .asciz "Press R within 4s to choose a resolution... "
restimeout:
  .asciz "keeping 800x600\r\n"
resmenu:
  .asciz "\r\n  1) 800x600  2) 1024x768  3) 1280x1024\r\n  choice: "
resok:
  .asciz "\r\n"

bootmsg:
  .asciz "SchOS booting...\r\n"

.code32
start32:
  movw    $(SEG_KDATA<<3), %ax
  movw    %ax, %ds
  movw    %ax, %es
  movw    %ax, %ss
  xorw    %ax, %ax
  movw    %ax, %fs
  movw    %ax, %gs

  movl    $0x7c00, %esp
  call    stage2main

spin:
  jmp     spin

.p2align 2
gdt:
  SEG_NULLASM
  SEG_ASM(STA_X|STA_R, 0x0, 0xffffffff)
  SEG_ASM(STA_W, 0x0, 0xffffffff)

gdtdesc:
  .word   (gdtdesc - gdt - 1)
  .long   gdt
