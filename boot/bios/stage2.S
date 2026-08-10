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


# Echo AL to both the screen and the serial line. Clobbers nothing.
echo_char:
  pushw   %ax
  pushw   %bx
  movb    $0x0E, %ah
  movw    $0x0007, %bx
  int     $0x10
  popw    %bx
  popw    %ax
  call    serial_putc
  ret

# Read a decimal number, echoing as it goes. Returns it in AX.
# Ends on Enter; anything that is not a digit is ignored rather than aborting,
# so a stray keystroke does not silently truncate the number.
read_num:
  pushw   %bx
  pushw   %cx
  pushw   %dx
  xorw    %bx, %bx
.Lrn_loop:
  call    anykey
  jnc     .Lrn_loop
  cmpb    $0x0D, %al          # Enter (both the keyboard and a serial line)
  je      .Lrn_done
  cmpb    $0x0A, %al
  je      .Lrn_done
  cmpb    $'0', %al
  jb      .Lrn_loop
  cmpb    $'9', %al
  ja      .Lrn_loop
  call    echo_char
  subb    $'0', %al
  movzbw  %al, %cx
  movw    %bx, %ax
  movw    $10, %dx
  mulw    %dx                 # DX:AX = AX * 10
  addw    %cx, %ax
  movw    %ax, %bx
  jmp     .Lrn_loop
.Lrn_done:
  movw    %bx, %ax
  popw    %dx
  popw    %cx
  popw    %bx
  ret

# Find a VBE mode matching reqw x reqh at 32bpp. Returns CX = mode, or 0.
#
# This asks the BIOS for its own list rather than carrying a table of numbers.
# The table was wrong the first time it was written -- 0x146 was "1600x1200" and
# is 320x200x8 on this VBE -- and a table can only ever describe the machines
# somebody happened to test. AX=4F00 returns a controller info block whose
# VideoModePtr is a far pointer to a 0xFFFF-terminated list of mode numbers;
# each one is then asked what it actually is.
#
# Scratch buffers live at 0x31000 and 0x31200, clear of the mode info block at
# 0x30000, the flags at +0x100, the e820 map at +0x208 and the RSDP slot at
# +0x600.
find_mode:
  pushw   %ax
  pushw   %bx
  pushw   %dx
  pushw   %si
  pushw   %di

  movw    $0x3100, %ax
  movw    %ax, %es
  xorw    %di, %di
  movw    $0x4F00, %ax
  int     $0x10
  cmpw    $0x004F, %ax
  jne     .Lfm_none

  # VideoModePtr: offset at +14, segment at +16.
  movw    %es:14(%di), %si
  movw    %es:16(%di), %ax
  movw    %ax, %fs

.Lfm_next:
  movw    %fs:(%si), %cx
  addw    $2, %si
  cmpw    $0xFFFF, %cx
  je      .Lfm_none

  # CX and SI have to survive the BIOS call; VBE only promises AX back.
  pushw   %cx
  pushw   %si
  movw    $0x3120, %ax
  movw    %ax, %es
  xorw    %di, %di
  movw    $0x4F01, %ax
  int     $0x10
  popw    %si
  popw    %cx
  cmpw    $0x004F, %ax
  jne     .Lfm_next

  movw    $0x3120, %ax
  movw    %ax, %es
  xorw    %di, %di
  cmpb    $32, %es:25(%di)    # bits per pixel
  jne     .Lfm_next
  movw    %es:18(%di), %ax    # width
  cmpw    reqw, %ax
  jne     .Lfm_next
  movw    %es:20(%di), %ax    # height
  cmpw    reqh, %ax
  jne     .Lfm_next
  jmp     .Lfm_done           # CX is the answer

.Lfm_none:
  xorw    %cx, %cx
.Lfm_done:
  popw    %di
  popw    %si
  popw    %dx
  popw    %bx
  popw    %ax
  ret

reqw:
  .word 0
reqh:
  .word 0

# Offer a resolution choice, briefly.
#
# In real mode because this is the only place it can be: setting a VBE mode is
# INT 10h, and by the time stage2main.c runs we are in protected mode with no
# BIOS left to call. The kernel cannot change it either -- there is no modeset
# path, so whatever is chosen here is what the framebuffer, the console and the
# compositor all get.
#
# A second and a half, then it boots on its own. This was four seconds and that
# was simply too long: it is paid on every unattended boot, and a loader that
# adds four seconds to every start to offer a menu nobody usually wants has made
# the common case worse to serve the rare one.
#
# In:  CX = default mode.  Out: CX = chosen mode.  Clobbers AX, BX, DX, SI.
res_menu:
  pushw   %cx
  movw    $resprompt, %si
  call    print16

  # Poll for ~1.5s. INT 1Ah tick count runs at 18.2 Hz, so 27 ticks is a second
  # and a half and needs no calibration against CPU speed -- a delay loop would
  # be a different length on every machine.
  movb    $0x00, %ah
  int     $0x1A               # CX:DX = ticks since midnight
  movw    %dx, %bx            # BX = starting tick, low word
.Lrwait:
  call    anykey
  jc      .Lrkey
  movb    $0x00, %ah
  int     $0x1A
  subw    %bx, %dx
  cmpw    $27, %dx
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
  cmpb    $'4', %al
  je      .Lrcustom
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

# Type a size. Enumerated rather than looked up, so anything the BIOS can
# actually do is available -- not just the three that happen to be listed.
.Lrcustom:
  call    echo_char
  movw    $reswidth, %si
  call    print16
  call    read_num
  movw    %ax, reqw
  movw    $resheight, %si
  call    print16
  call    read_num
  movw    %ax, reqh

  movw    $resok, %si
  call    print16

  # 800x600 is the floor the system is built around: the console, the splash
  # and Schcom all assume at least that much, and a smaller mode would be a
  # different set of assumptions rather than a smaller number.
  cmpw    $800, reqw
  jb      .Lrcsmall
  cmpw    $600, reqh
  jb      .Lrcsmall

  call    find_mode
  testw   %cx, %cx
  jz      .Lrcnone
  ret

.Lrcsmall:
  movw    $resmin, %si
  call    print16
  movw    $0x0143, %cx
  ret

.Lrcnone:
  movw    $resnone, %si
  call    print16
  movw    $0x0143, %cx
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
  .asciz "Press R for resolution... "
restimeout:
  .asciz "keeping 800x600\r\n"
resmenu:
  .asciz "\r\n  1) 800x600  2) 1024x768  3) 1280x1024  4) type a size\r\n  choice: "
resok:
  .asciz "\r\n"
reswidth:
  .asciz "  width:  "
resheight:
  .asciz "\r\n  height: "
resmin:
  .asciz "  below the 800x600 minimum, keeping 800x600\r\n"
resnone:
  .asciz "  no such 32bpp mode, keeping 800x600\r\n"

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

  /* ---------------------------------------------------------------------
   * Climb into long mode here, rather than leaving it to the kernel.
   *
   * The kernel has always had a 32-bit multiboot entry that does this climb
   * itself, and the UEFI loader arrives already in long mode and uses a
   * separate 64-bit entry. Two entries meant two versions of the setup, and
   * that is exactly where EFER.SCE went missing on one of them for months:
   * the 32-bit path set it, the 64-bit path did not, and nothing noticed
   * until a program tried to return from a syscall.
   *
   * Climbing here means both loaders hand over in the same state, through the
   * same kernel entry, and there is one copy of these preconditions instead of
   * two that can drift.
   *
   * The tables are built exactly where the UEFI loader builds them, and mean
   * the same thing: 4 GB identity-mapped with 1 GB pages, and the same 4 GB
   * again at 0xffff800000000000, because entry64low's first instruction is a
   * movabs to a high address and identity alone triple faults on it.
   * ------------------------------------------------------------------- */

  /* Zero the two table pages at 0x1000-0x3000. */
  movl    $0x1000, %edi
  movl    $0x2000, %ecx
  xorl    %eax, %eax
  rep     stosb

  /* pml4[0] and pml4[256] both -> the one PDPT at 0x2000. Entry 256 is
   * 0xffff800000000000 >> 39, and its slot is at 0x1000 + 256*8 = 0x1800. */
  movl    $(0x2000 | PTE_P | PTE_W), 0x1000
  movl    $(0x2000 | PTE_P | PTE_W), 0x1800

  /* pdpt[0..3]: four 1 GB pages covering the low 4 GB. */
  movl    $(0x00000000 | PTE_P | PTE_W | PTE_PS), 0x2000
  movl    $(0x40000000 | PTE_P | PTE_W | PTE_PS), 0x2008
  movl    $(0x80000000 | PTE_P | PTE_W | PTE_PS), 0x2010
  movl    $(0xC0000000 | PTE_P | PTE_W | PTE_PS), 0x2018

  /* PAE. Long mode has no other paging format. */
  movl    %cr4, %eax
  bts     $5, %eax
  movl    %eax, %cr4

  movl    $0x1000, %eax
  movl    %eax, %cr3

  /* EFER: LME to enter long mode, SCE so SYSCALL works. SCE belongs here and
   * not in the kernel, so that whichever loader ran, the kernel starts able
   * to return from a system call. */
  movl    $MSR_EFER, %ecx
  rdmsr
  bts     $0, %eax                /* SCE */
  bts     $8, %eax                /* LME */
  wrmsr

  /* Paging on: this is the instruction that actually enters long mode. */
  movl    %cr0, %eax
  orl     $CR0_PG, %eax
  movl    %eax, %cr0

  lgdt    gdt64desc
  ljmp    $0x08, $start64

spin:
  jmp     spin

.code64
start64:
  movw    $0x10, %ax
  movw    %ax, %ds
  movw    %ax, %es
  movw    %ax, %ss
  xorw    %ax, %ax
  movw    %ax, %fs
  movw    %ax, %gs

  movq    $0x7c00, %rsp
  call    stage2main

spin64:
  jmp     spin64

/* A 64-bit GDT. The 32-bit one above got us into protected mode; long mode
 * needs a code descriptor with the L bit, which a 32-bit descriptor cannot
 * express. Selector 0x08 is code, 0x10 is data. */
.p2align 3
gdt64:
  .quad   0
  .quad   0x00209A0000000000      /* code: present, DPL0, executable, L=1 */
  .quad   0x0000920000000000      /* data: present, DPL0, writable       */
gdt64desc:
  .word   (gdt64desc - gdt64 - 1)
  .quad   gdt64

.p2align 2
gdt:
  SEG_NULLASM
  SEG_ASM(STA_X|STA_R, 0x0, 0xffffffff)
  SEG_ASM(STA_W, 0x0, 0xffffffff)

gdtdesc:
  .word   (gdtdesc - gdt - 1)
  .long   gdt
