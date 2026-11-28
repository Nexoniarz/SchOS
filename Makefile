# Build entry points. Settings and source lists live under config/.
.DEFAULT_GOAL := all

include config/paths.mk
include config/toolchain.mk
include config/kernel.mk
include config/userland.mk
include config/qemu.mk
include config/images.mk
include config/ldls.mk

# Rewritten only when the choice changes, so registry.o is rebuilt then and not otherwise.
DRV_STAMP = $(BUILD)/kernel/drivers/.config
$(DRV_STAMP): FORCE
	@mkdir -p $(dir $@)
	@echo '$(DRV_DEFS)' | cmp -s - $@ || echo '$(DRV_DEFS)' > $@
$(BUILD)/kernel/drivers/registry.o: $(DRV_STAMP)
$(BUILD)/kernel/drivers/registry.o: CFLAGS += $(DRV_DEFS)

# The kernel keeps its hands off the FPU and SSE registers: they belong to
# whichever process is running, and are saved only when it is switched out
# (see "The FPU" in kernel/proc/proc.c). Without this GCC vectorises struct
# copies and memset into %xmm, and an interrupt then scribbles over the
# registers of the program it interrupted. Kernel objects only -- cmd/ is
# built with these CFLAGS too and is welcome to use SSE.
$(BUILD)/kernel/%.o $(BUILD)/lwip/%.o $(BUILD)/uacpi/%.o $(BUILD)/zstd/%.o: CFLAGS += -mgeneral-regs-only

# lwIP's own headers, plus ours (cc.h and lwipopts.h live in kernel/net/lwip).
# Only the network files are compiled with these: putting them in the global
# CFLAGS would let any kernel file include lwIP by accident, and the stack is
# meant to be reachable through kernel/net/ and nowhere else.
# shim/ comes first so lwIP's <string.h> and friends resolve to the kernel's
# functions rather than the host's headers, which declare incompatible
# prototypes and would otherwise be found on the default include path.
LWIP_CFLAGS = -I./kernel/net/lwip/shim -I$(LWIPDIR)/include -I./kernel/net/lwip
# lwIP is third-party and warns differently from this tree. Its warnings are
# not actionable here -- patching them would mean maintaining a fork -- so they
# are silenced for its files only, never for ours.
LWIP_QUIET  = -Wno-unused-parameter -Wno-sign-compare -Wno-unused-but-set-variable \
              -Wno-address-of-packed-member -Wno-constant-conversion

# sys/ also needs to find table.inc via a relative include
CFLAGS_SYS = $(CFLAGS) -I./kernel/sys

ifdef RAMROOT
CFLAGS  += -DRAMDISK_ROOT
RAMDISK_OBJ = $(BUILD)/kernel/ramdisk_obj
else
RAMDISK_OBJ =
endif

# Drop the objects when RAMROOT is toggled, in *either* direction.
#
# RAMROOT changes CFLAGS, and make cannot see that: an object compiled one way
# is happily reused the other way. The `ramroot` target already wiped on the way
# in, and nothing wiped on the way out -- so a plain `make` after `make ramroot`
# kept every RAMDISK_ROOT object and linked the 24 MB ramdisk back in. The
# result still booted, from the ramdisk, and the only outward symptom was that
# stage2 now had 25 MB to load through PIO one sector at a time. Measured:
# 25,413,120 bytes against 836,840 for the same kernel built clean.
#
# Evaluated when the Makefile is read, so the wipe happens before anything is
# compiled against the wrong setting.
#
# Only the two objects that read RAMDISK_ROOT are dropped: kernel/proc/proc.c
# (ROOTDEV is used nowhere else) and kernel/dev/ramdisk.c. The whole of
# build/kernel, build/lib and build/cmd used to go, which made every `make iso`
# recompile the kernel and every command, rebuild the root image from the new
# binaries and compress it again at zstd -19 -- minutes, for a one-line change.
# If another file ever starts to use ROOTDEV or RAMDISK_ROOT, add it here.
RAMROOT_STATE := $(if $(RAMROOT),on,off)
RAMROOT_STAMP := $(BUILD)/ramroot.state
ifneq ($(strip $(if $(MAKECMDGOALS),$(filter-out ldls ldls-check ldls-stage-gpu swap-check xprism xprism-lock xprism-check schwm,$(MAKECMDGOALS)),all)),)
$(shell mkdir -p $(BUILD); \
        if [ "$$(cat $(RAMROOT_STAMP) 2>/dev/null)" != "$(RAMROOT_STATE)" ]; then \
            rm -f $(BUILD)/kernel/proc/proc.o $(BUILD)/kernel/dev/ramdisk.o; \
            printf '%s' '$(RAMROOT_STATE)' > $(RAMROOT_STAMP); \
        fi)
endif

# -----------------------------------------------------------------------
# The root filesystem is an Alpine root that apk manages, with SchOS installed
# into it as the package schos-base -- see docs/architecture/packages.md and "The
# apk-managed root" below. Both images are made from it: schfs.img, which
# `make qemu` boots, and the ramdisk inside the kernel, which `make iso`
# boots. schos-base is packaged from $(SYSROOT).
# -----------------------------------------------------------------------

# -----------------------------------------------------------------------
# Top-level targets
# -----------------------------------------------------------------------
# usbstick.img is built here rather than on demand because bootcheck -Usb
# cannot start QEMU without it, and a missing test image looks exactly like a
# broken USB driver: QEMU refuses the -drive and the whole run produces nothing.
# OVMF is in this list because it is no longer optional: with the BIOS loader
# gone, nothing in this tree boots without firmware, and `make clean` wipes
# build/ including the copy fetched from the host. Leaving it out meant a clean
# followed by a build produced a tree where every run script threw.
all: esp $(BUILD)/schfs.img $(BUILD)/usbstick.img ovmf

# schos.img is gone with the BIOS loader that gave it its shape. It was a raw
# disk with the boot sector at LBA 0, stage2 next and the kernel at a fixed
# offset -- a layout only a loader that seeks by sector number can use. UEFI
# firmware wants a filesystem, so what boots now is the staged ESP, offered to
# QEMU through its virtual FAT.
#
# That is a development arrangement, not an installable disk. A real GPT image
# with a real FAT partition is the installer's job.

kernel: $(BUILD)/kernel/kernel

# The graphics headers at the end are the ones boot/common/ui.c includes,
# and leaving them out meant a new logo did not rebuild the loader: the splash
# kept drawing whatever mask was compiled in months earlier, `make` reported
# nothing to do, and the only symptom was a boot screen that disagreed with the
# kernel about what the logo is. The kernel half never showed it because those
# objects are built with -MD -MP and pick up header changes on their own.
#
# **The loader is the one thing here that GCC cannot build.** It is a PE/COFF
# binary for the Microsoft ABI, which clang cross-targets and gcc does not, so
# this rule needs clang and lld-link and no other rule does.
#
# That matters more than it reads, because of *where* it sits: `make` stops at
# the first failed rule, and this one runs before the sysroot is staged and the
# filesystem image is built. So on a machine without clang, touching the loader
# does not produce "the loader did not build" -- it produces a new kernel, an
# old userland, and a boot that behaves like a mix of the two, with the real
# cause forty lines up the screen. That happened, and it cost an afternoon of
# looking at the wrong thing.
#
# Hence the check and the message. It is worth the four lines.
$(BUILD)/uefi/BOOTX64.EFI: boot/uefi/main.c boot/uefi/resume.inc include/arch/hibimage.h boot/uefi/efi.h include/arch/schboot.h \
                           boot/common/ui.c boot/common/ui.h \
                           include/gfx/logo.h include/gfx/mark.h include/gfx/theme.h include/gfx/font.h \
                           include/gfx/nvfont.h include/gfx/nvtext.h include/gfx/splash.h
	@mkdir -p $(BUILD)/uefi
	@command -v $(TARGET_CLANG) >/dev/null 2>&1 || { \
	  echo ""; \
	  echo "  The UEFI loader needs clang and lld-link, and nothing else here does."; \
	  echo "  It is the only PE/COFF binary in the tree -- gcc cannot target it."; \
	  echo ""; \
	  echo "  On NixOS:   nix-shell --run 'NIX_HARDENING_ENABLE=\"\" make'"; \
	  echo "  Elsewhere:  install clang and lld, then make again"; \
	  echo ""; \
	  test -f $@ && { \
	    echo "  There is an existing loader at $@."; \
	    echo "  To keep it and build everything else:  make UEFI_KEEP=1"; \
	    echo ""; }; \
	  exit 1; }
	$(TARGET_CLANG) $(UEFI_CFLAGS) -c boot/uefi/main.c -o $(BUILD)/uefi/main.obj
	$(TARGET_CLANG) $(UEFI_CFLAGS) -c boot/common/ui.c -o $(BUILD)/uefi/ui.obj
	lld-link -subsystem:efi_application -entry:EfiMain -nodefaultlib 	    $(BUILD)/uefi/main.obj $(BUILD)/uefi/ui.obj -out:$@

# Keep the loader that is already built and carry on with the rest.
#
# For the case the message above describes: a machine with no clang, where the
# loader has not meaningfully changed and the thing being worked on is the
# kernel or the userland. It is opt-in and prints what it is doing, because a
# build that quietly ships a stale bootloader is how you spend an evening
# debugging code that is not running.
ifeq ($(UEFI_KEEP),1)
$(BUILD)/uefi/BOOTX64.EFI:
	@test -f $@ || { echo "make UEFI_KEEP=1: there is no loader to keep"; exit 1; }
	@echo "uefi: keeping the existing loader (UEFI_KEEP=1) -- it may be out of date"
endif

uefi: $(BUILD)/uefi/BOOTX64.EFI

# The EFI System Partition, as a directory. QEMU serves a directory as FAT
# with `-drive file=fat:rw:`, which is enough to boot and test without any
# image-building tools -- mtools is not present on every supported host.
# A real ESP image for `make iso` is still to come.
$(BUILD)/esp/EFI/BOOT/BOOTX64.EFI: $(BUILD)/uefi/BOOTX64.EFI $(BUILD)/kernel/kernel
	@mkdir -p $(BUILD)/esp/EFI/BOOT $(BUILD)/esp/schos
	@cp $(BUILD)/uefi/BOOTX64.EFI $(BUILD)/esp/EFI/BOOT/BOOTX64.EFI
	@cp $(BUILD)/kernel/kernel $(BUILD)/esp/schos/kernel
	@cp boot/uefi/startup.nsh $(BUILD)/esp/startup.nsh
	@echo "ESP staged in $(BUILD)/esp"

esp: $(BUILD)/esp/EFI/BOOT/BOOTX64.EFI

$(OVMF_CODE):
	@mkdir -p $(BUILD)
	@test -n "$(OVMF_CODE_SRC)" || { 	  echo "no OVMF firmware found. Install it:"; 	  echo "  Fedora  sudo dnf install edk2-ovmf"; 	  echo "  Debian  sudo apt install ovmf"; 	  echo "  Arch    sudo pacman -S edk2-ovmf"; 	  exit 1; }
	cp "$(OVMF_CODE_SRC)" $@
	chmod u+w $@

$(OVMF_VARS):
	@mkdir -p $(BUILD)
	@test -n "$(OVMF_VARS_SRC)" || { 	  echo "no OVMF varstore found -- install the OVMF package (see above)"; 	  exit 1; }
	cp "$(OVMF_VARS_SRC)" $@
	chmod u+w $@

ovmf: $(OVMF_CODE) $(OVMF_VARS)

qemu-uefi: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -machine pc-i440fx-9.2 	    -drive if=pflash,format=raw,unit=0,readonly=on,file=$(OVMF_CODE) 	    -drive if=pflash,format=raw,unit=1,file=$(OVMF_VARS) 	    -drive file=fat:rw:$(BUILD)/esp,index=0,media=disk,format=raw 	    -drive file=$(BUILD)/schfs.img,format=raw,index=1,media=disk 	    -m 1G -smp 1 $(QEMU_ACCEL) -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_INPUT) $(QEMU_NET) $(QEMU_AUDIO)

# Build the ramdisk-root variant. This is a target rather than just
# "make RAMROOT=1" because toggling RAMROOT changes CFLAGS (-DRAMDISK_ROOT),
# and make has no way to notice that: objects compiled for one setting would be
# silently reused for the other, leaving ROOTDEV pointing at the wrong device.
# Dropping the compiled objects first makes the switch always correct.
ramroot:
	$(MAKE) RAMROOT=1

cmd: $(CMDBINS)

ports:
	$(MAKE) -C ports SYSROOT="$(abspath $(SYSROOT))"

# projects/ -- things that run *on* SchOS rather than things that *are* SchOS.
#
# Deliberately not a dependency of anything above: `make` never descends here,
# and the kernel build does not know these exist. They are ordinary programs
# built against the sysroot's libc, exactly as toybox is, and the boundary
# between them and the OS is syscalls and protocols rather than a shared header
# nobody meant to share. See projects/README.md.
#
# Staged into $(SYSROOT) so the next image build picks them up; run
# `make projects && make` to get them onto a disk.

projects:
	@test -d $(MUSLPREFIX)/include || { \
	  echo "projects: no musl in $(MUSLPREFIX) -- run 'make ports' first" >&2; \
	  exit 1; }
	@for p in $(PROJECTS); do \
	  echo "==> projects/$$p"; \
	  $(MAKE) -C projects/$$p \
	      CC='$(PORTCC)' \
	      CFLAGS='-O2 -static -D__SCHOS__ -I$(MUSLPREFIX)/include -fno-stack-protector' \
	      LDFLAGS='-static -L$(MUSLPREFIX)/lib' \
	      DESTDIR='$(abspath $(SYSROOT))' install || exit 1; \
	done

# -----------------------------------------------------------------------
# Bootable ISO
#
# Always a ramdisk-root build. An ISO that needed a second disk to find its
# root filesystem would not be an install medium, it would be a puzzle -- and
# read-only media cannot host a writable root anyway. Same object-wiping
# preamble as the `ramroot` target, for the same reason: RAMROOT changes
# CFLAGS and make cannot see that.
# -----------------------------------------------------------------------
iso:
	@$(MAKE) --no-print-directory ldls-r8169-if-present
	$(MAKE) --no-print-directory $(DISK_KERNEL)
	$(MAKE) RAMROOT=1 schos.iso

# Package the bootable ISO as a compressed download.
.PHONY: iso-zst
iso-zst: iso
	@set -e; tmp=$$(mktemp .schos.iso.zst.XXXXXX); \
	  trap 'rm -f "$$tmp"' 0; trap 'exit 1' HUP INT TERM; \
	  zstd -q -f -3 -T1 schos.iso -o "$$tmp"; \
	  zstd -q -t "$$tmp"; \
	  mv -f "$$tmp" schos.iso.zst; \
	  ls -lh schos.iso.zst

# One El Torito entry, pointing at a FAT image holding the loader and kernel.
# The root is in the kernel as its SCFF ramdisk.
schos.iso: $(BUILD)/kernel/kernel $(BUILD)/uefi/BOOTX64.EFI tools/posix/mkiso.sh tools/python/iso_kernel_extent.py $(ROOT_STAMP)
	PYTHON="$(PYTHON)" sh tools/posix/mkiso.sh $@

# The compact ISO's El Torito, raw USB and chainloader file layouts.
.PHONY: iso-layout-check
iso-layout-check: $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "iso-layout-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/iso_layout_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/iso-layout-check

# A live USB image with a single EFI system partition, for firmware that
# does not enumerate the hybrid ISO when it is written to a USB disk.
usb:
	@$(MAKE) --no-print-directory ldls-r8169-if-present
	$(MAKE) --no-print-directory $(DISK_KERNEL)
	$(MAKE) RAMROOT=1 $(BUILD)/schos-usb.img

# The kernel an installed system boots: the ordinary one, which finds its root
# on a disk. The installation image carries it in /usr/lib/schinst, because the
# image's own kernel has the live root inside it and would boot that instead.
# Built in a separate make, before the RAMROOT one: one invocation builds one
# kind of kernel object.
ifdef RAMROOT
$(DISK_KERNEL):
	@test -f $@ || { echo "$@ is missing: make iso (or make usb) builds it before the live kernel" >&2; exit 1; }
else
$(DISK_KERNEL): $(BUILD)/kernel/kernel
	@mkdir -p $(dir $@)
	@cmp -s $< $@ || cp $< $@
endif

ifdef RAMROOT
$(BUILD)/schos-usb.img: $(BUILD)/uefi/BOOTX64.EFI $(BUILD)/kernel/kernel tools/posix/mkusb.sh
	sh tools/posix/mkusb.sh $(BUILD)/uefi/BOOTX64.EFI $(BUILD)/kernel/kernel $@
endif

# A partitioned disk -- GPT, an ESP and a SchFS partition -- which is what a
# real machine boots from: dd it to a USB stick or a disk. See
# tools/posix/mkdisk.sh. `make qemu-disk` boots it on q35 as the only disk.
disk: $(BUILD)/disk.img
$(BUILD)/disk.img: esp $(BUILD)/schfs.img tools/posix/mkdisk.sh
	sh tools/posix/mkdisk.sh $(BUILD)/esp $(BUILD)/schfs.img $@

# Boot the ISO the way a machine booting off a disc would: no hard disk at
# all, so a kernel that still secretly depends on one fails here rather than
# in someone's optical drive. OVMF's legacy IDE path reads the large live
# kernel very slowly, so attach the optical drive to an AHCI controller.
qemu-iso: $(QEMU_ISO) $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_ACCEL) $(QEMU_NET) \
	    -drive if=pflash,format=raw,unit=0,readonly=on,file=$(OVMF_CODE) \
	    -drive if=pflash,format=raw,unit=1,snapshot=on,file=$(OVMF_VARS) \
	    -device ich9-ahci,id=isoahci \
	    -drive if=none,format=raw,media=cdrom,id=isocd,file="$(QEMU_ISO)" \
	    -device ide-cd,drive=isocd,bus=isoahci.0,bootindex=1 \
	    -m 1G -smp $(SMP) -machine pc-i440fx-9.2

# -----------------------------------------------------------------------
# Kernel binary
# -----------------------------------------------------------------------
# The kernel is linked twice, and the second pass is the one that ships.
#
# Pass one exists to be read: tools/ksyms.pl turns its symbol table into a C
# file, which pass two compiles in, so the kernel can name its own addresses
# (docs/architecture/debugging.md, D0). kernel.ld places .ksym after .text and .rodata
# precisely so that carrying the table cannot move anything the table records
# -- which is what makes two passes sufficient instead of the three Linux needs.
#
# That property is checked, not assumed. If the two passes ever disagree about
# where a function is, the table is silently wrong for every address, and a
# debugger that lies is worse than one that says nothing -- so the build stops.
KERN_LINK = $(BUILD)/kernel/arch/x86_64/entry.o $(KERN_NOENTRY) \
	    $(BUILD)/kernel/initcode_obj $(BUILD)/kernel/entryother_obj \
	    $(BUILD)/kernel/consfont_obj $(RAMDISK_OBJ)

$(BUILD)/kernel/kernel.pass1: $(KERNOBJS) $(BUILD)/kernel/initcode_obj $(BUILD)/kernel/entryother_obj $(BUILD)/kernel/consfont_obj $(RAMDISK_OBJ) kernel/kernel.ld
	@mkdir -p $(BUILD)/kernel
	$(LD) $(LDFLAGS) --build-id=sha1 -T kernel/kernel.ld -o $@ $(KERN_LINK)

$(BUILD)/kernel/ksym.c: $(BUILD)/kernel/kernel.pass1 tools/ksyms.pl
	$(NM) -n $< | perl tools/ksyms.pl > $@

$(BUILD)/kernel/ksym.o: $(BUILD)/kernel/ksym.c
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/kernel/kernel: $(BUILD)/kernel/kernel.pass1 $(BUILD)/kernel/ksym.o
	$(LD) $(LDFLAGS) --build-id=sha1 -T kernel/kernel.ld -o $@ $(KERN_LINK) $(BUILD)/kernel/ksym.o
	@$(NM) -n $(BUILD)/kernel/kernel.pass1 | perl tools/ksyms.pl --list > $(BUILD)/kernel/ksym.pass1.txt
	@$(NM) -n $@ | perl tools/ksyms.pl --list > $(BUILD)/kernel/ksym.pass2.txt
	@cmp -s $(BUILD)/kernel/ksym.pass1.txt $(BUILD)/kernel/ksym.pass2.txt || \
	    { echo "ksyms: the two link passes disagree about where the code is;"; \
	      echo "ksyms: the symbol table would name every address wrongly."; \
	      diff -u $(BUILD)/kernel/ksym.pass1.txt $(BUILD)/kernel/ksym.pass2.txt | head -20; \
	      exit 1; }
	$(OBJDUMP) -S $@ > $(BUILD)/kernel/kernel.asm

# The ramdisk root image, and the object wrapping it for the linker. Built from
# the same staged sysroot as the main image, sized to fit (see RAMDISK_SLACK) --
# mkfs's content dedup means the whole userland still fits in a few MB.
# Built with mkschfs, not mkfs.
#
# SchFS is the only root the kernel will mount -- it panics in forkret() when
# handed anything else -- so a v1 image here produced "schfs root: no SchFS
# volume on the root device" and made `make iso` and `make ramroot` unbootable.
# RAMDISK_NINODES is gone with it: SchFS has no preallocated inode table, which
# is what that knob existed to size.
# Rebuilt when ISO_SIP changes, which make cannot otherwise see.
$(ISO_SIP_STAMP): FORCE
	@mkdir -p $(BUILD)
	@[ "$$(cat $@ 2>/dev/null)" = "$(ISO_SIP)" ] || printf '%s' '$(ISO_SIP)' > $@

$(BUILD)/fs-ram.img: $(MKSCHFS) $(ROOT_STAMP) $(RAMDISK_SIP) $(ISO_SIP_STAMP)
	@mkdir -p $(BUILD)
	@rm -f $@
	@used=$$($(MKSCHFS) $@ --size 262144 --label schos --owners $(AROOT_DIR)/owners \
	    $(RAMDISK_EXCLUDE_ARGS) --sysroot $(ROOT_TREE) $(RAMDISK_ADD) | \
	    sed -n 's/^ *\([0-9][0-9]*\) of [0-9][0-9]* blocks used.*/\1/p'); \
	test -n "$$used" || { echo "fs-ram.img: mkschfs did not say how much it used" >&2; exit 1; }; \
	rm -f $@; \
	$(MKSCHFS) $@ --size $$((used + used / 8 + $(RAMDISK_SLACK))) --label schos \
	    --owners $(AROOT_DIR)/owners $(RAMDISK_EXCLUDE_ARGS) --sysroot $(ROOT_TREE) $(RAMDISK_ADD)

# The image goes into the kernel as SCFF (include/fs/scff.h): 128 KB chunks,
# each its own zstd frame, unpacked by the kernel the first time a block in it
# is read. -19 is slow to write and costs nothing to read -- zstd decodes at
# the same speed whatever level made the frame -- and mkscff uses every core.
$(BUILD)/fs-ram.scff: $(BUILD)/fs-ram.img $(MKSCFF)
	$(MKSCFF) $< $@ --level $(SCFF_LEVEL) --chunk $(SCFF_CHUNK)

$(BUILD)/kernel/ramdisk_obj: $(BUILD)/fs-ram.scff
	@mkdir -p $(BUILD)/kernel
	$(LD) -r -b binary -m elf_x86_64 -o $@ $<
	$(OBJCOPY) \
	    --redefine-sym _binary_build_fs_ram_scff_start=_binary_ramdisk_start \
	    --redefine-sym _binary_build_fs_ram_scff_end=_binary_ramdisk_end     \
	    --redefine-sym _binary_build_fs_ram_scff_size=_binary_ramdisk_size   \
	    $@

# The console font, linked into the kernel.
#
# In the kernel image rather than loaded from disk, because the console has to
# work before there is a disk: a panic during boot has to be readable, and the
# only alternative is keeping the 8x16 bitmap around for early messages and
# switching later, which means two fonts and a seam where they disagree.
#
# 115 KB of kernel for every glyph in a modern font is a trade this makes
# gladly. The 8x16 bitmap it replaces is CP437 -- 256 glyphs, no Ą, no Ę, no Ś,
# no Ω -- and they did not render as something wrong, they rendered as `?`,
# because a codepoint the grid could not hold was mapped to one.
#
# JetBrains Mono is SIL OFL 1.1, which permits this and requires the name be
# kept; see NOTICE. The regular static weight, not the variable font -- a
# variable font needs `fvar`/`gvar` interpolation, which ttf.c does not do and
# which would render every glyph at the wrong weight without saying so.
CONSFONT = ports/JetBrains_Mono/static/JetBrainsMono-Regular.ttf

$(BUILD)/kernel/consfont_obj: $(CONSFONT)
	@mkdir -p $(BUILD)/kernel
	$(LD) -r -b binary -m elf_x86_64 -o $@ $<
	$(OBJCOPY) \
	    --redefine-sym _binary_$(subst .,_,$(subst /,_,$(subst -,_,$(CONSFONT))))_start=_binary_consfont_start \
	    --redefine-sym _binary_$(subst .,_,$(subst /,_,$(subst -,_,$(CONSFONT))))_end=_binary_consfont_end     \
	    $@

# AP startup blob
$(BUILD)/kernel/entryother: kernel/arch/x86_64/entryother.S
	@mkdir -p $(BUILD)/kernel
	$(CC) $(CFLAGS) -fno-pic -nostdinc -I./include -c $< -o $(BUILD)/kernel/entryother.o
	$(LD) $(LDFLAGS) $(LD_LOWBASE) -e start -Ttext 0x7000 -o $(BUILD)/kernel/entryothertmp.o $(BUILD)/kernel/entryother.o
	$(OBJCOPY) -S -O binary -j .text $(BUILD)/kernel/entryothertmp.o $@

# NOTE: ld -r -b binary derives its symbol names from the *path* of the input
# file, so these --redefine-sym pairs must be kept in sync with the build
# directory layout above. Move the file, and the left-hand names change.
$(BUILD)/kernel/entryother_obj: $(BUILD)/kernel/entryother
	$(LD) -r -b binary -m elf_x86_64 -o $@ $<
	$(OBJCOPY) \
	    --redefine-sym _binary_build_kernel_entryother_start=_binary_entryother_start \
	    --redefine-sym _binary_build_kernel_entryother_end=_binary_entryother_end   \
	    --redefine-sym _binary_build_kernel_entryother_size=_binary_entryother_size  \
	    $@

# Init stub (first user-space code, embedded in the kernel image)
$(BUILD)/lib/initcode: lib/initcode.S
	@mkdir -p $(BUILD)/lib
	$(CC) $(CFLAGS) -fno-pic -nostdinc -I./include -c $< -o $(BUILD)/lib/initcode.o
	$(LD) -m elf_x86_64 -nostdlib $(LD_LOWBASE) -N -e start -Ttext 0 -o $(BUILD)/lib/initcodetmp.o $(BUILD)/lib/initcode.o
	$(OBJCOPY) -S -O binary $(BUILD)/lib/initcodetmp.o $@

$(BUILD)/kernel/initcode_obj: $(BUILD)/lib/initcode
	@mkdir -p $(BUILD)/kernel
	$(LD) -r -b binary -m elf_x86_64 -o $@ $<
	$(OBJCOPY) \
	    --redefine-sym _binary_build_lib_initcode_start=_binary_initcode_start \
	    --redefine-sym _binary_build_lib_initcode_end=_binary_initcode_end     \
	    --redefine-sym _binary_build_lib_initcode_size=_binary_initcode_size   \
	    $@

# -----------------------------------------------------------------------
# vectors.S — generated from perl script
# -----------------------------------------------------------------------
kernel/arch/x86_64/vectors.S: tools/vectors.pl
	perl tools/vectors.pl > $@

# -----------------------------------------------------------------------
# Compile rules for kernel/
# -----------------------------------------------------------------------
$(BUILD)/kernel/arch/x86_64/%.o: kernel/arch/x86_64/%.c
	@mkdir -p $(BUILD)/kernel/arch/x86_64
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/arch/x86_64/%.o: kernel/arch/x86_64/%.S
	@mkdir -p $(BUILD)/kernel/arch/x86_64
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/core/%.o: kernel/core/%.c
	@mkdir -p $(BUILD)/kernel/core
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/dev/%.o: kernel/dev/%.c
	@mkdir -p $(BUILD)/kernel/dev
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/gmmos/%.o: kernel/gmmos/%.c
	@mkdir -p $(BUILD)/kernel/gmmos
	$(CC) $(CFLAGS) -c $< -o $@

# `$(dir $@)` rather than a fixed path: drivers are grouped into one directory
# per device class (gpu/, net/, bus/, usb/), so the output directory varies with
# the target and a hardcoded mkdir only creates the top one.
# -I on the driver's own directory, so a driver can keep its register
# definitions next to its code instead of in include/. include/ is for headers
# the rest of the kernel needs; a chip's register map is not one of those, and
# e1000.h sat there for a year being included by exactly one file.
$(BUILD)/kernel/drivers/%.o: kernel/drivers/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(dir $<) -c $< -o $@

$(BUILD)/kernel/fs/%.o: kernel/fs/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/fs/schfs/%.o: kernel/fs/schfs/%.c
	@mkdir -p $(BUILD)/kernel/fs/schfs
	$(CC) $(CFLAGS) -I./lib/schfs -c $< -o $@

# The SchFS format library, compiled into the kernel with the kernel's flags.
# More specific than $(BUILD)/lib/%.o below, which builds userland glue.
$(BUILD)/lib/schfs/%.o: lib/schfs/%.c
	@mkdir -p $(BUILD)/lib/schfs
	$(CC) $(CFLAGS) -I./lib/schfs -c $< -o $@

# kernel/net gets lwIP's headers: net.c and inet.c are the two files that talk
# to the stack directly, and unix.c is unaffected by the extra include path.
$(BUILD)/kernel/net/%.o: kernel/net/%.c | $(LWIPDIR)
	@mkdir -p $(BUILD)/kernel/net
	$(CC) $(CFLAGS) $(LWIP_CFLAGS) -c $< -o $@

# Our own lwIP port layer. Ours, so it is held to this tree's warnings.
$(BUILD)/kernel/net/lwip/%.o: kernel/net/lwip/%.c | $(LWIPDIR)
	@mkdir -p $(BUILD)/kernel/net/lwip
	$(CC) $(CFLAGS) $(LWIP_CFLAGS) -c $< -o $@

# lwIP's own sources, compiled from the unpacked tarball.
$(BUILD)/lwip/%.o: $(LWIPDIR)/%.c | $(LWIPDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LWIP_CFLAGS) $(LWIP_QUIET) -c $< -o $@

# Unpack lwIP on demand. Order-only everywhere it is used, because the
# directory's mtime is not a reason to recompile anything.
$(LWIPDIR):
	$(MAKE) -C ports lwip

# And say that unpacking is what makes lwIP's .c files. Without this, a clean
# build fails at once with "no rule to make build/lwip/core/init.o": make
# picks a pattern rule only if every prerequisite exists or can be made, and
# before the unpack init.c is neither -- the order-only $(LWIPDIR) above
# would have created it, but make never gets that far. A second `make`
# worked, because by then the first had unpacked it. PRECIOUS because make
# deletes what it thinks it made along a chain of pattern rules.
$(LWIPDIR)/%.c: | $(LWIPDIR)
	@test -f $@
.PRECIOUS: $(LWIPDIR)/%.c

# uACPI's headers for its own files and for kernel/acpi/, and the same
# configuration for both: a define seen by one side and not the other changes
# the size of structures they pass between them. Builtin string functions,
# because the kernel's memcpy and friends are not declared the way <string.h>
# declares them.
UACPI_CFLAGS = -I$(UACPIDIR)/include -DUACPI_USE_BUILTIN_STRING
# Third-party, warned about differently from this tree; silenced for its files
# only. kernel/acpi/ is ours and is held to the usual warnings.
UACPI_QUIET  = -Wno-unused-parameter -Wno-sign-compare -Wno-unused-function

$(BUILD)/kernel/acpi/%.o: kernel/acpi/%.c | $(UACPIDIR)
	@mkdir -p $(BUILD)/kernel/acpi
	$(CC) $(CFLAGS) $(UACPI_CFLAGS) -c $< -o $@

$(BUILD)/uacpi/%.o: $(UACPIDIR)/source/%.c | $(UACPIDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(UACPI_CFLAGS) $(UACPI_QUIET) -c $< -o $@

$(UACPIDIR):
	$(MAKE) -C ports uacpi

# The sources exist once the tarball is unpacked. Saying so is what lets the
# pattern rule above apply on a fresh tree, where make would otherwise look
# for $(UACPIDIR)/source/foo.c, find nothing, and report no rule for foo.o.
$(patsubst $(BUILD)/uacpi/%.o,$(UACPIDIR)/source/%.c,$(filter $(BUILD)/uacpi/%,$(KERN_ACPI))): | $(UACPIDIR)
	@:

# zstd at -O2 whatever OPT says: the decoder runs on every first read of a
# root block, and at -O0 it is several times slower. No assembly, no BMI2
# dispatch, no legacy formats, no tracing hooks -- the kernel has none of
# what those need. compat/ stands in for the libc headers it includes.
ZSTD_CFLAGS = -Ikernel/scff/compat -I$(ZSTDDIR) -I$(ZSTDDIR)/common -O2 \
              -DZSTD_DISABLE_ASM -DDYNAMIC_BMI2=0 -DZSTD_LEGACY_SUPPORT=0 \
              -DZSTD_TRACE=0 -DDEBUGLEVEL=0 -DZSTD_STRIP_ERROR_STRINGS \
              -DXXH_NAMESPACE=ZSTD_
ZSTD_CC = $(CC) $(filter-out -I./include,$(CFLAGS)) $(ZSTD_CFLAGS)

$(BUILD)/zstd/%.o: $(ZSTDDIR)/%.c | $(ZSTDDIR)
	@mkdir -p $(dir $@)
	$(ZSTD_CC) -Wno-unused-function -c $< -o $@

$(BUILD)/kernel/scff/%.o: kernel/scff/%.c | $(ZSTDDIR)
	@mkdir -p $(dir $@)
	$(ZSTD_CC) -c $< -o $@

$(ZSTDDIR):
	$(MAKE) -C ports zstd

$(patsubst $(BUILD)/zstd/%.o,$(ZSTDDIR)/%.c,$(filter $(BUILD)/zstd/%,$(KERN_ZSTD))): | $(ZSTDDIR)
	@:

$(BUILD)/kernel/proc/%.o: kernel/proc/%.c
	@mkdir -p $(BUILD)/kernel/proc
	$(CC) $(CFLAGS) -c $< -o $@

# sys/ gets an extra -I so syscall.c can do #include "table.inc"
$(BUILD)/kernel/sys/%.o: kernel/sys/%.c
	@mkdir -p $(BUILD)/kernel/sys
	$(CC) $(CFLAGS_SYS) -c $< -o $@

# -----------------------------------------------------------------------
# First-party userland: lib/ + cmd/
# -----------------------------------------------------------------------
$(BUILD)/lib/%.o: lib/%.c
	@mkdir -p $(BUILD)/lib
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/lib/%.o: lib/%.S
	@mkdir -p $(BUILD)/lib
	$(CC) $(CFLAGS) -c $< -o $@

# ldlsd links the LDLS core as well as its own main, so it needs a rule of its
# own -- a specific rule beats the pattern one below. ldls/ko.c, btf.c and
# stub.c are freestanding and build unchanged for either side, which is the
# whole point of having written them that way.
# A Linux module is compiled with an 8-byte-aligned stack and, being kernel
# code, never sets %al for a variadic call -- so it arrives in this code with
# the stack off by eight and %al garbage. Any function here that takes `...`
# then opens with `movaps %xmm0, -0xb0(%rbp)`, which faults on a misaligned
# address: that was the general-protection fault in ldlsd on real hardware, in
# the log function, the moment the first driver message was printed.
# -mstackrealign makes every function re-align its own stack on entry.
LDLS_ALIGN = -mstackrealign
LDLS_GUEST = $(addprefix $(BUILD)/ldls/guest/, ko.o btf.o stub.o) \
             $(addprefix $(BUILD)/ldls/guest/kpi/, kpi.o pci.o io.o net.o skb.o string.o work.o sched.o worker.o thunk.o base.o virtio.o lib.o fence.o)

$(BUILD)/ldls/guest/%.o: ldls/%.c ldls/ko.h ldls/btf.h ldls/stub.h
	@mkdir -p $(BUILD)/ldls/guest
	$(CC) $(CFLAGS) $(LDLS_ALIGN) -c $< -o $@

# The KPI -- the Linux symbols, implemented. Guest-only: it reaches /dev/pci
# and /dev/netdev, which exist on SchOS and nowhere else.
$(BUILD)/ldls/guest/kpi/%.o: ldls/kpi/%.c ldls/kpi/kpi.h ldls/kpi/link_modes.inc ldls/btf.h
	@mkdir -p $(BUILD)/ldls/guest/kpi
	$(CC) $(CFLAGS) $(LDLS_ALIGN) -I./ldls -c $< -o $@

$(BUILD)/ldls/guest/kpi/worker.o: ldls/kpi/worker.S
	@mkdir -p $(BUILD)/ldls/guest/kpi
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/cmd/ldlsd: cmd/ldlsd/main.c $(ULIB) $(LDLS_GUEST)
	@mkdir -p $(BUILD)/cmd
	$(CC) $(CFLAGS) $(LDLS_ALIGN) -I./ldls -c $< -o $(BUILD)/cmd/ldlsd.o
	$(LD) $(LDFLAGS) $(LD_LOWBASE) -e _start -Ttext 0x4000 -o $@ \
	    $(BUILD)/cmd/ldlsd.o $(LDLS_GUEST) $(ULIB)
	$(OBJCOPY) -S $@

# dynhello is a musl program, and the only dynamically linked one: the test
# that the kernel loads an interpreter and the interpreter maps libraries.
# Not -static, against libc.so rather than libc.a, with musl's loader named as
# the interpreter, and with a shared library of its own beside it -- see
# cmd/dynhello/main.c.

$(MUSLPREFIX)/lib/libc.so:
	$(MAKE) -C ports musl CC=gcc SYSROOT="$(abspath $(SYSROOT))"

$(FINCH):
	@test -x $(FINCH_SRC)/bootstrap/build.sh || { \
	  echo "finch: no Finch source in $(FINCH_SRC)." >&2; \
	  echo "       Clone https://github.com/Nexoniarz/Finch there, or run" >&2; \
	  echo "       make FINCH_SRC=/path/to/Finch (or FINCH=/path/to/finch)." >&2; \
	  exit 1; }
	cd $(FINCH_SRC) && bootstrap/build.sh

finch: $(FINCH)
	@$(FINCH) version

.SECONDEXPANSION:
$(addprefix $(BUILD)/cmd/, $(FINCH_CMDS)): $(BUILD)/cmd/%: $$(wildcard cmd/$$*/*.fch cmd/$$*/*.h) $(FINCH_LIB) $(FINCH) $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	FINCH_PATH=$(FINCH_PATH) FINCH_CC='$(FINCH_CC)' FINCH_COLOR=never $(FINCH) build cmd/$*/main.fch -o $@ --target $(FINCH_TARGET)
	$(OBJCOPY) -S $@

$(BUILD)/cmd/schinst: $(SIP_SRC)
$(addprefix $(BUILD)/cmd/, $(MUSL_CMDS)): $(BUILD)/cmd/%: cmd/%/main.c include/uapi/schfs.h $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(FINCH_CC) -O2 -Wall -iquote include -o $@ $<
	$(OBJCOPY) -S $@

# mkschfs for SchOS itself: the installer runs it to make the installed
# system's volume (cmd/schinst). The same source as the build's host tool.
$(BUILD)/cmd/mkschfs: tools/mkschfs.c $(SCHFS_SRC) $(SIP_SRC) $(MUSLPREFIX)/lib/libc.so | $(ZSTDDIR)
	@mkdir -p $(BUILD)/cmd
	$(FINCH_CC) -O2 -Wall -Wno-unused-function -iquote include $(ZSTD_FLAGS) -o $@ tools/mkschfs.c $(ZSTD_DEC_SRC)
	$(OBJCOPY) -S $@

# sip on SchOS: info, list, verify, extract -- and create, which captures a
# running system into a package.
$(BUILD)/cmd/sip: tools/sip.c $(SIP_SRC) $(MUSLPREFIX)/lib/libc.so | $(ZSTDDIR)
	@mkdir -p $(BUILD)/cmd
	$(FINCH_CC) -O2 -Wall -iquote include $(ZSTD_FLAGS) -DZSTD_MULTITHREAD -pthread -o $@ \
	    tools/sip.c lib/sip/sip.c lib/sip/sha256.c $(ZSTD_ALL_SRC)
	$(OBJCOPY) -S $@

# Each Finch program's  test "..." { }  blocks, run on the build machine. They
# test the logic (httpd's path check, for one), not the system calls, so they
# build for the host rather than for SchOS.
finch-test: $(FINCH)
	@for p in $(FINCH_CMDS); do \
	  echo "==> cmd/$$p"; \
	  FINCH_PATH=$(FINCH_PATH) FINCH_COLOR=never $(FINCH) test cmd/$$p/main.fch || exit 1; \
	done

# <linux/*.h>, for programs that spell ioctls the way Linux does. See
# ports/linux-headers/Makefile.
LINUXHDR = $(MUSLPREFIX)/include/linux/input.h
$(LINUXHDR): $(MUSLPREFIX)/lib/libc.so
	$(MAKE) -C ports linux-headers

# xready: the kernel calls Xorg makes before drawing, checked. Musl and
# dynamic, like evtest.
$(BUILD)/cmd/xready: cmd/xready/main.c $(MUSLPREFIX)/lib/libc.so $(LINUXHDR)
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/xready.o
	$(DYNCC) -no-pie -nostdlib $(DYNLD) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/xready.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

# su and passwd: musl, for getpwnam and crypt, and static -- they run setuid root,
# so there is no loader or library path to be led astray.
$(BUILD)/cmd/su: cmd/su/main.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/su.o
	$(DYNCC) -static -no-pie -nostdlib -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/su.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

$(BUILD)/cmd/passwd: cmd/passwd/main.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/passwd.o
	$(DYNCC) -static -no-pie -nostdlib -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/passwd.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

$(BUILD)/cmd/locktest: cmd/locktest/main.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/locktest.o
	$(DYNCC) -no-pie -nostdlib $(DYNLD) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/locktest.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

$(BUILD)/cmd/libdynhello.so: cmd/dynhello/lib.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fPIC -c $< -o $(BUILD)/cmd/libdynhello.o
	$(DYNCC) -shared -nostdlib -Wl,-soname,libdynhello.so -o $@ \
	    $(BUILD)/cmd/libdynhello.o -L$(MUSLPREFIX)/lib -lc

$(BUILD)/cmd/dynhello: cmd/dynhello/main.c $(BUILD)/cmd/libdynhello.so
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/dynhello.o
	$(DYNCC) -no-pie -nostdlib $(DYNLD) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/dynhello.o \
	    -L$(BUILD)/cmd -ldynhello -L$(MUSLPREFIX)/lib -lc $(PORTEND)

# evtest: eventfd, timerfd, signalfd and epoll through musl's wrappers. A
# musl program for the same reason as dynhello, and dynamic because it may as
# well be.
$(BUILD)/cmd/evtest: cmd/evtest/main.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/evtest.o
	$(DYNCC) -no-pie -nostdlib $(DYNLD) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/evtest.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

# abitest: Linux system calls checked through musl as a program reaches them --
# preadv/pwritev, fallocate, shmctl, clock_settime, uname. Musl and dynamic,
# like evtest.
$(BUILD)/cmd/abitest: cmd/abitest/main.c $(MUSLPREFIX)/lib/libc.so config/version.h
	@mkdir -p $(BUILD)/cmd
	$(DYNCC) -fno-pic -c $< -o $(BUILD)/cmd/abitest.o
	$(DYNCC) -no-pie -nostdlib $(DYNLD) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/abitest.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

$(SYSROOT)/lib/libdynhello.so: $(BUILD)/cmd/libdynhello.so
	@mkdir -p $(SYSROOT)/lib
	cp $< $@

$(BUILD)/cmd/%: cmd/%/main.c $(ULIB)
	@mkdir -p $(BUILD)/cmd
	$(CC) $(CFLAGS) -c $< -o $(BUILD)/cmd/$*.o
	$(LD) $(LDFLAGS) $(LD_LOWBASE) -e _start -Ttext 0x4000 -o $@ $(BUILD)/cmd/$*.o $(ULIB)
	$(OBJCOPY) -S $@

# rm before cp, and it is not tidiness.
#
# toybox installs its 236 applets as hard links to one multicall binary, and
# some of those names collide with first-party programs here -- /bin/ping is
# both. `cp` onto an existing hard link writes *through* it, so copying this
# program over the applet of the same name replaced the contents of the shared
# inode, and every one of the 236 links became this program. `cat` ran ping.
#
# It was invisible until the applets became links: while they were separate
# copies, overwriting one affected exactly one.
$(SYSROOT)/bin/%: $(BUILD)/cmd/% | $(SYSROOT)/bin
	rm -f $@
	cp $< $@
	chmod 755 $@

$(SYSROOT)/bin:
	mkdir -p $@

# -----------------------------------------------------------------------
# Filesystem image
# -----------------------------------------------------------------------
# -----------------------------------------------------------------------
# SchFS B-tree torture test (host program).
#
# The B-tree underpins every record type in SchFS, so it is developed and
# tested here -- against a reference model, with simulated crashes -- before
# it is linked into the kernel. Run it after any change to
# lib/schfs/btree.c.
# -----------------------------------------------------------------------
schfs-test: $(SCHFS_TEST)
	$(SCHFS_TEST)

# Use ASan/UBSan when the runtime libraries are actually installed; they catch
# exactly the pointer-arithmetic mistakes this code is most exposed to, but not
# every machine has libasan, so fall back rather than failing the build.
SAN := $(shell echo 'int main(void){return 0;}' > /tmp/.santest.c 2>/dev/null && \
         gcc -fsanitize=address,undefined -o /tmp/.santest /tmp/.santest.c \
         >/dev/null 2>&1 && echo -fsanitize=address,undefined)

SCHFS_SRC = lib/schfs/btree.c lib/schfs/btree.h \
            lib/schfs/space.c lib/schfs/vol.c \
            lib/schfs/obj.c lib/schfs/objw.c \
            lib/schfs/attr.c lib/schfs/maint.c \
            include/uapi/schfs.h \
            lib/schfs/schfs_int.h include/fs/schfs.h

# -iquote, not -I: include/ has its own errno.h, stat.h, fcntl.h and types.h,
# and -I would put them ahead of the system ones for a host program that needs
# the real thing. -iquote applies only to "quoted" includes, so btree.h still
# finds schfs.h while <errno.h> still means the C library's.
HOSTCFLAGS = -Wall -Wextra -O1 -g $(SAN) -iquote ./include

$(SCHFS_TEST): tools/schfs_test.c $(SCHFS_SRC)
	@mkdir -p $(BUILD)/tools
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/schfs_test.c

# The object layer -- files, directories, and whether deleting things gives the
# space back. Runs against a memory-backed volume, so a full create/write/
# delete/remount cycle takes milliseconds instead of a rebuild and a boot.
$(SCHFS_OBJT): tools/schfs_objtest.c $(SCHFS_SRC)
	@mkdir -p $(BUILD)/tools
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/schfs_objtest.c

schfs-objtest: $(SCHFS_OBJT)
	$(SCHFS_OBJT)

# The slab allocator, on the host. Same argument as schfs-objtest above:
# kernel/core/kmem.c is written to compile on the build machine, so its
# bookkeeping -- slab lists, the free list threaded through free objects, the
# page-to-cache lookup, and whether pages actually come back -- is asserted in
# a second rather than in a boot.
KMEMTEST = $(BUILD)/tools/kmemtest$(EXE)
$(KMEMTEST): tools/kmemtest.c kernel/core/kmem.c include/core/kmem.h
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTCFLAGS) -I include -o $@ tools/kmemtest.c

kmem-test: $(KMEMTEST)
	$(KMEMTEST)

# The image writer and checker. Both #include the real filesystem sources, so
# there is exactly one implementation of the on-disk format: a host tool and the
# kernel cannot drift apart because there is nothing to drift from.
# --sip (a .sip package as the source) needs zstd's decoder, from the same
# release as everything else's. Not on a Windows host, where mkschfs is built
# without --sip (see the top of tools/mkschfs.c).
SIP_SRC = include/schos/sip.h lib/sip/sip.h lib/sip/sip.c lib/sip/sha256.c
ZSTD_DEC_SRC = $(ZSTDDIR)/common/*.c $(ZSTDDIR)/decompress/*.c
ZSTD_ALL_SRC = $(ZSTD_DEC_SRC) $(ZSTDDIR)/compress/*.c
ZSTD_FLAGS   = -I$(ZSTDDIR) -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0
$(MKSCHFS): tools/mkschfs.c $(SCHFS_SRC) $(SIP_SRC) | $(if $(WINHOST),,$(ZSTDDIR))
	@mkdir -p $(BUILD)/tools
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) $(if $(WINHOST),,$(ZSTD_FLAGS)) -o $@ tools/mkschfs.c $(if $(WINHOST),,$(ZSTD_DEC_SRC))

# sip: make and read .sip installation packages (docs/architecture/sip.md).
# zstd with its own worker threads, so one large file does not hold up the rest.
SIP_TOOL = $(BUILD)/tools/sip$(EXE)
$(SIP_TOOL): tools/sip.c $(SIP_SRC) | $(ZSTDDIR)
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) -O2 -Wall -pthread -iquote ./include $(ZSTD_FLAGS) -DZSTD_MULTITHREAD \
	    -o $@ tools/sip.c lib/sip/sip.c lib/sip/sha256.c $(ZSTD_ALL_SRC)

sip-tool: $(SIP_TOOL)

# .sip round trip: package, verify, extract, apply with mkschfs, damage.
sip-check: $(SIP_TOOL) $(MKSCHFS) $(SCHFS_FSCK)
	sh tools/posix/sip_test.sh $(SIP_TOOL) $(MKSCHFS) $(SCHFS_FSCK)

# The installation package: the root the live system runs, as files, for
# the installer to apply (cmd/schinst). The live image carries it -- see
# fs-ram.img -- and installs from it rather than from the running system.
$(BUILD)/schos.sip: $(SIP_TOOL) $(ROOT_STAMP) config/version.h
	$(SIP_TOOL) create $@.new --image SchOS $(ROOT_TREE) --owners $(AROOT_DIR)/owners \
	    --version "$(SCHOS_RELEASE)" --description "SchOS, as the live system starts" \
	    $(foreach p,$(RAMDISK_EXCLUDE),--exclude $(p))
	mv -f $@.new $@

sip: $(BUILD)/schos.sip

.PHONY: sip sip-tool sip-check

$(SCHFS_FSCK): tools/schfs_fsck.c tools/schfs_repair.c $(SCHFS_SRC)
	@mkdir -p $(BUILD)/tools
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/schfs_fsck.c

mkschfs: $(MKSCHFS)

# The SCFF writer, built from the same zstd release as the kernel's decoder.
MKSCFF_ZSTD = $(wildcard $(ZSTDDIR)/common/*.c $(ZSTDDIR)/compress/*.c $(ZSTDDIR)/decompress/*.c)
$(MKSCFF): tools/mkscff.c include/fs/scff.h | $(ZSTDDIR)
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) -O2 -pthread -iquote ./include -I$(ZSTDDIR) -DZSTD_DISABLE_ASM \
	    -DZSTD_LEGACY_SUPPORT=0 -o $@ tools/mkscff.c \
	    $(ZSTDDIR)/common/*.c $(ZSTDDIR)/compress/*.c $(ZSTDDIR)/decompress/*.c
schfs-fsck: $(SCHFS_FSCK)

# End-to-end filesystem test: build an image from a directory tree, read it
# back with schfs_fsck, and diff the result against the original.
#
# The oracle here is the host's own filesystem, which knows nothing about SchFS.
# schfs-test proves the B-tree matches a model written alongside it; this proves
# the *filesystem* matches a tree that exists independently of it, so a writer
# and reader that agree on something wrong are still caught.
schfs-image-test: $(MKSCHFS) $(SCHFS_FSCK)
	@sh tools/posix/schfs_roundtrip.sh $(MKSCHFS) $(SCHFS_FSCK)

# Damage an image in one precise way at a time, repair it, check it.
SCHFS_DAMAGE = $(BUILD)/tools/schfs_damage
$(SCHFS_DAMAGE): tools/schfs_damage.c $(SCHFS_SRC)
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/schfs_damage.c

schfs-repair-test: $(MKSCHFS) $(SCHFS_FSCK) $(SCHFS_DAMAGE)
	@sh tools/posix/schfs_repair_test.sh $(MKSCHFS) $(SCHFS_FSCK) $(SCHFS_DAMAGE)

# Damaged images fed to the mount and everything after it, under the
# sanitizers. FUZZ_ITER=5000 for a longer run; a failure prints the seed.
SCHFS_FUZZ = $(BUILD)/tools/schfs_fuzz
FUZZ_ITER ?= 400
$(SCHFS_FUZZ): tools/schfs_fuzz.c $(SCHFS_SRC)
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tools/schfs_fuzz.c

schfs-fuzz: $(SCHFS_FUZZ) $(MKSCHFS) $(SCHFS_FSCK)
	@sh tools/posix/schfs_fuzz.sh $(MKSCHFS) $(SCHFS_FSCK) $(SCHFS_FUZZ) $(FUZZ_ITER)

# Every SchFS suite. Run this after touching anything under lib/schfs or kernel/fs/schfs.
schfs-check: schfs-test schfs-objtest schfs-image-test schfs-repair-test sip-check

# Crash the kernel on purpose and photograph the result.
#
# The crash screen is the one part of the system you cannot look at by using
# the system, which is exactly why it rots. This makes "does it still render"
# a question with a thirty-second answer. Needs a ramroot build first.
crashshot:
	pwsh -File tools/windows/crashshot.ps1

# Read the QR code back off a captured crash screen. End-to-end on purpose: it
# reads the pixels that were painted, so payload construction in panic context,
# the encoder, the module scaling and the quiet zone are all covered by whether
# text comes back. Run `make crashshot` first. Needs the same Python packages
# as `qrcheck`.
crashqr:
	$(PYTHON) tools/python/crashqr.py

# -----------------------------------------------------------------------
# LDLS -- the Linux Driver Layer. docs/architecture/ldls.md.
#
# ldls/ko.c is freestanding and builds on both sides: here as part of a host
# tool, and later as part of the SchOS-side host. Same discipline as SchFS,
# and for the same reason -- the failures at this layer are format failures,
# and one found on the host costs a second instead of a boot.
# -----------------------------------------------------------------------
LDLS_INSPECT = $(BUILD)/tools/ldls-inspect$(EXE)
LDLS_RUN     = $(BUILD)/tools/ldls-run$(EXE)
LDLS_TYPES   = $(BUILD)/tools/ldls-types$(EXE)
LDLS_REFMOD  = $(BUILD)/ldls/refmod.o

$(LDLS_INSPECT): ldls/host/inspect.c ldls/ko.c ldls/ko.h
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTWARN) -O1 -o $@ ldls/host/inspect.c ldls/ko.c

# L1. Calls a module's init with every symbol stubbed, to read off the call
# order. -fno-strict-aliasing because this deliberately treats loaded bytes as
# code, and no optimiser assumption about that is one we want.
$(LDLS_RUN): ldls/host/run.c ldls/ko.c ldls/stub.c ldls/btf.c \
             ldls/ko.h ldls/stub.h ldls/btf.h
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTWARN) -O1 -fno-strict-aliasing -o $@ \
	    ldls/host/run.c ldls/ko.c ldls/stub.c ldls/btf.c

# The test object, compiled and never linked. Ours, because docs/architecture/ldls.md
# rule 1 means no .ko is committed here -- see the header of refmod.c.
#
# -fno-pic matters: a PIC object routes its data through the GOT, and a GOT is
# a thing the loader would have to build. A module is built -fno-pic for the
# same reason, so this matches what the real input looks like.
$(LDLS_REFMOD): ldls/test/refmod.c
	@mkdir -p $(BUILD)/ldls
	$(HOSTCC) -c -O1 -fno-pic -fno-asynchronous-unwind-tables -o $@ $<

# L2. Reads struct layouts out of a kernel's own BTF, so they are never in our
# source. See ldls/btf.h.
$(LDLS_TYPES): ldls/host/types.c ldls/btf.c ldls/btf.h
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTWARN) -O1 -o $@ ldls/host/types.c ldls/btf.c

ldls: $(LDLS_INSPECT) $(LDLS_RUN) $(LDLS_TYPES)

# Stage the matching DRM modules and BTF for a GPU bring-up test. This target
# writes to the build tree so an experimental driver never starts at boot.

.PHONY: ldls-stage-gpu
ldls-stage-gpu:
	sh tools/posix/ldls-stage-gpu.sh "$(BUILD)/ldls/gpu" "$(LDLS_LINUX_ROOT)" \
	    "$(LDLS_LINUX_RELEASE)" "$(LDLS_LINUX_BTF)" "$(LDLS_GPU)"

# Put a module and its kernel's BTF into the *local* sysroot, for testing ldlsd
# in QEMU.
#
#     make ldls-stage KO=/path/to/8139too.ko BTF=/sys/kernel/btf/vmlinux
#
# For trying any module, not just the one that ships. Deliberately **not** a
# dependency of `all`, so an ordinary build never picks it up, and `.gitignore`
# refuses `*.ko` so a binary cannot be committed by accident. An image with a
# module in it is a distribution of that module's code, under its own licence
# (docs/licensing.md §6) -- fine for the ones SchOS ships (r8169, below), and
# a thing to check for any other.
ldls-stage:
	@test -n "$(KO)" || { 	  echo "usage: make ldls-stage KO=<module.ko> [BTF=<vmlinux-btf>]"; exit 1; }
	@mkdir -p $(SYSROOT)/lib/modules
	cp "$(KO)" $(SYSROOT)/lib/modules/
	@test -z "$(BTF)" || cp "$(BTF)" $(SYSROOT)/lib/modules/btf
	@echo "staged into $(SYSROOT)/lib/modules -- this image is now yours alone"

# Linux's r8169 and what it needs, from the kernel this machine runs, for
# the ldls-r8169 boot job. The module set is r8169's dependency closure less
# what LDLS answers itself (led-class, of_mdio, fwnode_mdio, fixed_phy), in load
# order; the firmware is the RTL8168/8111 and RTL8125 PHY patches -- the laptop's
# NIC is an RTL8125B (10ec:8125, XID 641), which loads rtl8125b-2.fw, and
# staging only rtl8168* left it without. These are the modules and
# firmware SchOS ships in its ISO (docs/licensing.md §6, NOTICE): run this before
# `make iso` for an image that has the laptop's network.
# Every file is replaced only if its contents differ. sysroot.stamp records the
# mtime of each staged file, `make iso` runs this every time, and rewriting the
# same bytes moved every mtime -- which rebuilt the root image and compressed it
# at zstd -19 (a minute) after a one-line kernel change.

ldls-r8169:
	@mkdir -p $(SYSROOT)/lib/modules $(SYSROOT)/lib/firmware/rtl_nic
	@set -e; list=; for m in $(LDLS_R8169); do \
	    f=$$(ls $(LDLS_KDIR)/$$m.ko* | head -1); n=$$(basename $$m).ko; \
	    t=$(SYSROOT)/lib/modules/$$n; \
	    case $$f in *.xz) xz -dc $$f;; *.zst) zstd -qdc $$f;; *) cat $$f;; esac > $$t.new; \
	    if cmp -s $$t.new $$t; then rm -f $$t.new; else mv -f $$t.new $$t; fi; \
	    list=$$list$${list:+,}/lib/modules/$$n; done; \
	  if ! cmp -s /sys/kernel/btf/vmlinux $(SYSROOT)/lib/modules/btf; then \
	      cp /sys/kernel/btf/vmlinux $(SYSROOT)/lib/modules/btf; fi; \
	  printf '#!/bin/sh\nmkdir -p /var/log /run\necho $$$$ > /run/ldls-r8169.pid\nexec /bin/ldlsd %s /lib/modules/btf > /var/log/ldls-r8169.log 2>&1\n' \
	      "$$list" > $(SYSROOT)/lib/modules/ldls-r8169.sh.new; \
	  if cmp -s $(SYSROOT)/lib/modules/ldls-r8169.sh.new $(SYSROOT)/lib/modules/ldls-r8169.sh; then \
	      rm -f $(SYSROOT)/lib/modules/ldls-r8169.sh.new; \
	  else mv -f $(SYSROOT)/lib/modules/ldls-r8169.sh.new $(SYSROOT)/lib/modules/ldls-r8169.sh; fi
	@for f in $(LDLS_FWDIR)/rtl_nic/rtl8168*.fw* $(LDLS_FWDIR)/rtl_nic/rtl8125*.fw*; do \
	    [ -e "$$f" ] || continue; \
	    n=$$(basename $$f); case $$n in \
	    *.zst) out=$${n%.zst}; zstd -qdc $$f > $(SYSROOT)/lib/firmware/rtl_nic/$$out.new;; \
	    *.xz)  out=$${n%.xz};  xz -dc $$f   > $(SYSROOT)/lib/firmware/rtl_nic/$$out.new;; \
	    *)     out=$$n; cp $$f $(SYSROOT)/lib/firmware/rtl_nic/$$out.new;; esac; \
	    d=$(SYSROOT)/lib/firmware/rtl_nic/$$out; \
	    if cmp -s $$d.new $$d; then rm -f $$d.new; else mv -f $$d.new $$d; fi; done
	@echo "staged Linux r8169 ($(shell uname -r)) into $(SYSROOT)"

# `make iso` runs this first: the ISO ships Linux's r8169 set (NOTICE), so stage it whenever
# this machine has the modules and the BTF to stage it from, and say so when it does not.
ldls-r8169-if-present:
	@if ls $(LDLS_KDIR)/drivers/net/ethernet/realtek/r8169.ko* >/dev/null 2>&1 && [ -r /sys/kernel/btf/vmlinux ]; then \
	    $(MAKE) --no-print-directory ldls-r8169; \
	else \
	    echo "iso: no Linux r8169 modules or BTF on this machine ($(LDLS_KDIR)) -- this ISO will not carry them"; \
	fi

ldls-unstage:
	rm -rf $(SYSROOT)/lib/modules
	@echo "removed"

# Load our own object and check the loader got it right. No network, no QEMU,
# no module from anywhere.
# Linux's virtio-gpu stack under LDLS, in QEMU: the ISO, a FAT disk with ldlsd
# and the module set, a virtio-gpu beside the console's display. Draws colour
# bars through the driver's fbdev and screendumps the virtio-gpu to
# $(BUILD)/ldls-gpu/virtio-gpu.ppm. Needs `make iso` and a staged set
# (`make ldls-stage-gpu LDLS_GPU=virtio_gpu ...`, with LDLS_GPU_SET naming it).
LDLS_GPU_SET ?= $(firstword $(wildcard $(BUILD)/ldls/gpu/*-virtio_gpu))
ldls-gpu-run: $(BUILD)/cmd/ldlsd
	@test -f schos.iso || { echo "ldls-gpu-run: make iso first" >&2; exit 1; }
	@test -n "$(LDLS_GPU_SET)" || { echo "ldls-gpu-run: no staged virtio_gpu set" >&2; exit 1; }
	$(PYTHON) tools/python/ldls_gpu_run.py schos.iso $(OVMF_CODE) $(OVMF_VARS) \
	    $(BUILD)/cmd/ldlsd "$(LDLS_GPU_SET)" $(BUILD)/ldls-gpu

# The same driver set in two processes, each driving one virtio GPU.
ldls-gpu-multi-check: $(BUILD)/cmd/ldlsd
	@test -f schos.iso || { echo "ldls-gpu-multi-check: make iso first" >&2; exit 1; }
	@test -n "$(LDLS_GPU_SET)" || { echo "ldls-gpu-multi-check: no staged virtio_gpu set" >&2; exit 1; }
	$(PYTHON) tools/python/ldls_gpu_run.py schos.iso $(OVMF_CODE) $(OVMF_VARS) \
	    $(BUILD)/cmd/ldlsd "$(LDLS_GPU_SET)" $(BUILD)/ldls-gpu-multi --dual

# Run the graphics stack's init before a physical Radeon is available. The
# absence of a matching PCI device is the expected result.
LDLS_AMDGPU_SET ?= $(firstword $(wildcard $(BUILD)/ldls/gpu/*-amdgpu))
ldls-amdgpu-init-check: $(BUILD)/cmd/ldlsd $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "ldls-amdgpu-init-check: make iso first" >&2; exit 1; }
	@test -n "$(LDLS_AMDGPU_SET)" || { echo "ldls-amdgpu-init-check: no staged amdgpu set" >&2; exit 1; }
	$(PYTHON) tools/python/ldls_gpu_run.py schos.iso $(OVMF_CODE) $(OVMF_VARS) \
	    $(BUILD)/cmd/ldlsd "$(LDLS_AMDGPU_SET)" $(BUILD)/ldls-amdgpu-init --amdgpu-init

$(BUILD)/tools/boot-display-test: tools/boot_display_test.c $(ULIB) include/dev/pciuser.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@.o
	$(LD) $(LDFLAGS) $(LD_LOWBASE) -e _start -Ttext 0x4000 -o $@ $@.o $(ULIB)

ldls-boot-display-check: $(BUILD)/tools/boot-display-test $(BUILD)/cmd/ldlsd $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "ldls-boot-display-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/ldls_gpu_run.py schos.iso $(OVMF_CODE) $(OVMF_VARS) \
	    $(BUILD)/cmd/ldlsd $(BUILD)/tools $(BUILD)/ldls-boot-display-check --boot-display-check

.PHONY: ldls-gpu-run ldls-gpu-multi-check ldls-amdgpu-init-check ldls-boot-display-check

# A Linux driver under LDLS across a hibernation, in QEMU: this machine's
# 8139too.ko on QEMU's RTL8139, its own .freeze and .restore called by the
# system-sleep hook (tools/python/ldls_pm_check.py). Needs `make iso`, the
# module and the BTF of the running kernel; LDLS_HZ is that kernel's HZ.
LDLS_HZ ?= $(shell zcat /proc/config.gz 2>/dev/null | sed -n 's/^CONFIG_HZ=//p')
ldls-pm-check: $(BUILD)/cmd/ldlsd
	@test -f schos.iso || { echo "ldls-pm-check: make iso first" >&2; exit 1; }
	@mkdir -p $(BUILD)/ldls-pm
	@f=$$(ls $(LDLS_KDIR)/drivers/net/ethernet/realtek/8139too.ko* | head -1); \
	  case $$f in *.xz) xz -dc $$f;; *.zst) zstd -qdc $$f;; *) cat $$f;; esac > $(BUILD)/ldls-pm/8139too.ko
	@install -m 644 /sys/kernel/btf/vmlinux $(BUILD)/ldls-pm/btf
	$(PYTHON) tools/python/ldls_pm_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) \
	    $(BUILD)/cmd/ldlsd $(BUILD)/ldls-pm/8139too.ko $(BUILD)/ldls-pm/btf $(or $(LDLS_HZ),250) $(BUILD)/ldls-pm
.PHONY: ldls-pm-check

# The KMS device and Wayland, in QEMU: modetest on /dev/dri/card0, then sway
# with foot, typed into through QEMU's keyboard. Screendumps land in
# $(BUILD)/kms-check/*.ppm. Needs `make iso`. docs/architecture/drm.md.
kms-check:
	@test -f schos.iso || { echo "kms-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/kms_run.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/kms-check

.PHONY: kms-check

# XPrism VT handoff and suspend, plus SchWM through the standard X session.
.PHONY: xprism-check
xprism-check:
	@test -f schos.iso || { echo "xprism-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/xprism_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/xprism-check

# The system end to end: every self-testing program, pipes, ptys, /dev/shm,
# the DRM node (tools/python/smoke_check.py).
smoke-check:
	@test -f schos.iso || { echo "smoke-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/smoke_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/smoke-check

# Sleep, the wake alarm, the power button through powerd, and suspend-then-
# hibernate (tools/python/power_check.py, docs/architecture/power.md).
power-check:
	@test -f schos.iso || { echo "power-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/power_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/power-check

# Hibernation: swap on an NVMe disk, the machine off, a cold start, the
# session back (tools/python/hibernate_check.py, docs/architecture/power.md).
hibernate-check:
	@test -f schos.iso || { echo "hibernate-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/hibernate_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/hibernate-check

.PHONY: smoke-check power-check hibernate-check

# Page contents and slot accounting under explicit pageout, memory pressure,
# swapoff, and a cold hibernation resume. The probe runs only in the test VM.
$(BUILD)/tools/swap-test: tools/swap_test.c $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(dir $@)
	$(DYNCC) -fno-pic -pthread -c $< -o $@.o
	$(DYNCC) -static -no-pie -nostdlib -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $@.o \
	    -L$(MUSLPREFIX)/lib -lc $(PORTEND)

.PHONY: swap-check
swap-check: $(BUILD)/tools/swap-test $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "swap-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/swap_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/tools/swap-test $(BUILD)/swap-check

# The LZ4 block codec hibernation's image is compressed with
# (include/core/lz4.h), on the build machine: round trips of every kind of
# page, and corrupted or truncated blocks refused without overrunning.
$(BUILD)/lz4-test: tools/lz4_test.c include/core/lz4.h
	@mkdir -p $(BUILD)
	$(HOSTCC) $(HOSTCFLAGS) -O2 -o $@ tools/lz4_test.c
lz4-check: $(BUILD)/lz4-test
	$(BUILD)/lz4-test
.PHONY: lz4-check

ldls-check: $(LDLS_INSPECT) $(LDLS_RUN) $(LDLS_TYPES) $(LDLS_REFMOD)
	$(PYTHON) tools/python/ldls_check.py $(LDLS_INSPECT) $(LDLS_REFMOD) $(LDLS_RUN)

# Stage everything a running system needs into $(SYSROOT), then image it.
#
# ports/ is built via its own Makefile rather than per-port from here, because
# that is where the inter-port ordering lives (mksh and toybox both link
# against musl, whose install prefix is under build/ — so `make clean` wipes it
# and musl must be rebuildable as part of the normal chain, not out-of-band).
#
# On Windows the ports are NOT rebuilt. musl, mksh and toybox are Linux
# userland built by configure scripts and kconfig, and getting those to run
# under Git Bash against a clang cross-target is a separate project from
# building the OS. Their outputs are already staged in $(SYSROOT) and change
# perhaps twice a year, so the cost of not rebuilding them here is close to
# zero -- and it is stated out loud rather than silently skipped, because a
# port that quietly does not rebuild is exactly the kind of thing that wastes
# an afternoon later.
# Build-only headers from Alpine (ports/alpine/dev.lock), unpacked with the
# runtime libraries they describe into build/xdev: what Files compiles and links
# against. Nothing here goes into the image -- libX11 there is world.lock's.
$(XDEV_STAMP): ports/alpine/dev.lock ports/alpine/world.lock | alpine-port
	@mkdir -p dist/alpine-dev $(XDEV)
	@grep -v '^#' ports/alpine/dev.lock | while read -r f sum repo; do \
	    [ -f dist/alpine-dev/$$f ] || curl -fsSL -o dist/alpine-dev/$$f \
	        https://dl-cdn.alpinelinux.org/alpine/v3.24/$$repo/x86_64/$$f || exit 1; \
	    sh tools/posix/sha256check.sh "$$sum" dist/alpine-dev/$$f >/dev/null || exit 1; \
	    tar -xzf dist/alpine-dev/$$f -C $(XDEV) usr 2>/dev/null; true; \
	done
	@for f in $$(grep -E '^(libx11|libxcb|libxau|libxdmcp|libxext)-[0-9]' ports/alpine/world.lock | cut -d' ' -f1); do \
	    tar -xzf dist/alpine/$$f -C $(XDEV) usr 2>/dev/null; true; \
	done
	@test -f $(XDEV)/usr/include/X11/Xlib.h && test -e $(XDEV)/usr/lib/libX11.so
	touch $@

# The applications that come with SchOS: app/<Name>, one folder per bundle.
include app/app.mk
include projects/schwm/schwm.mk

# BundleDemo.app: the C bundle API (include/schos/bundle.h) and a bundle's
# private library in Contents/Frameworks, found through $ORIGIN. A test, so it
# goes to /usr/lib/schos/tests rather than into a domain.
$(BUNDLEDEMO)/MacOS/BundleDemo: cmd/bundledemo/main.c cmd/bundledemo/greet.c cmd/bundledemo/Info.plist include/schos/bundle.h $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(BUNDLEDEMO)/MacOS $(BUNDLEDEMO)/Frameworks $(BUNDLEDEMO)/Resources
	$(DYNCC) -fPIC -c cmd/bundledemo/greet.c -o $(BUILD)/cmd/bundledemo-greet.o
	$(DYNCC) -shared -nostdlib -Wl,-soname,libgreet.so -o $(BUNDLEDEMO)/Frameworks/libgreet.so \
	    $(BUILD)/cmd/bundledemo-greet.o -L$(MUSLPREFIX)/lib -lc
	$(DYNCC) -Iinclude -fno-pic -c cmd/bundledemo/main.c -o $(BUILD)/cmd/bundledemo.o
	$(DYNCC) -no-pie -nostdlib -Wl,-dynamic-linker,/lib/ld-musl-x86_64.so.1 \
	    -Wl,-rpath,'$$ORIGIN/../Frameworks' -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(BUILD)/cmd/bundledemo.o \
	    -L$(BUNDLEDEMO)/Frameworks -lgreet -L$(MUSLPREFIX)/lib -lc $(PORTEND)
	cp cmd/bundledemo/Info.plist $(BUNDLEDEMO)/Info.plist
	echo "a resource" > $(BUNDLEDEMO)/Resources/hello.txt

include packaging/install.mk

# A small block device for the USB test to read.
#
# bootcheck -Usb attaches this as a usb-storage device and has the driver read
# block 1 off it, which is the only check that separates "a device answered
# INQUIRY" from "the driver can actually transfer data".
#
# 16 MB of zeros with a line of text at block 1 -- no filesystem. What is in it
# was never the point, and it used to be a v1 image made by tools/mkfs, which
# went with v1. The size is load-bearing: tools/windows/bootcheck.ps1 asserts
# on READ CAPACITY returning 32768 sectors of 512 bytes. The text is what
# usb_storage_dump() prints, and a block of zeros could not show that a
# transfer happened.
#
# Its own image, not the root volume: attaching the root volume twice (once
# as hdb, once over USB) broke the xHCI interrupt check as well as the storage
# ones.
USBSTICK = $(BUILD)/usbstick.img
$(USBSTICK):
	@mkdir -p $(BUILD)
	@rm -f $@
	dd if=/dev/zero of=$@ bs=4096 count=4096 2>/dev/null
	printf 'SCHOS-USB-TEST-BLOCK-1' | dd of=$@ bs=4096 seek=1 conv=notrunc 2>/dev/null

usbstick: $(USBSTICK)

# -----------------------------------------------------------------------
# QEMU
# -----------------------------------------------------------------------
# The same thing with hardware virtualisation. Opt-in, never the default: the
# test suite's timings were established under TCG and changing the execution
# engine underneath them is a variable to introduce on purpose.
#
# Worth knowing what it does and does not buy. Measured with the guest timing
# itself, `ls /bin | wc -l` goes from 2.9s to 1.1s. Boot does *not* improve --
# it gets worse -- because stage2 loads the kernel by PIO one sector at a time,
# and under KVM every one of those port accesses is a VM exit, where under TCG
# it is cheap.
# Kept as an explicit spelling, but `make qemu` now picks KVM up on its own
# whenever /dev/kvm exists -- see QEMU_ACCEL. This target differs only in
# insisting on it, which is what you want when the point is to find out why the
# host has no /dev/kvm rather than to quietly get a slow machine.
# Source-level debugging, which the tree had no way to do.
#
# QEMU carries a gdb stub and it costs nothing to expose: -S holds the machine
# before its first instruction, -gdb waits for a connection. Attach and you get
# breakpoints, single-stepping and symbols in kernel code -- including the
# early boot the crash screen cannot reach and the serial console has not
# started for.
#
#   terminal 1:  make qemu-gdb
#   terminal 2:  gdb build/kernel/kernel
#                (gdb) target remote :26000
#                (gdb) break kmain
#                (gdb) continue
#
# .gdbinit in the repo root does the connecting, so `gdb` alone is enough if
# gdb is allowed to load it -- see the file for the one line that needs.

qemu-gdb: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	@echo "waiting for gdb on port $(GDBPORT) -- attach, then 'continue'"
	$(QEMU) -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_INPUT) $(QEMU_ACCEL) $(QEMU_NET) \
	    $(OVMF_DRIVES) -m 1G -smp 1 -machine pc-i440fx-9.2 \
	    -S -gdb tcp::$(GDBPORT)

qemu-kvm: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -enable-kvm -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_INPUT) $(QEMU_NET) $(QEMU_AUDIO) -cpu host \
	    $(OVMF_DRIVES) -m 1G -smp $(SMP) -machine pc-i440fx-9.2

qemu: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_INPUT) $(QEMU_ACCEL) $(QEMU_NET) \
	    $(OVMF_DRIVES) -m 1G -smp $(SMP) -machine pc-i440fx-9.2

# The same machine with one screen, which is the console. See QEMU_DISPLAY.
qemu-console: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -serial mon:stdio $(QEMU_DISPLAY_1) $(QEMU_INPUT) $(QEMU_ACCEL) $(QEMU_NET) \
	    $(OVMF_DRIVES) -m 1G -smp $(SMP) -machine pc-i440fx-9.2

# The root filesystem. Built from the staged sysroot; the kernel mounts it as
# / in forkret().
#
# 25600 blocks of 4 KB is 100 MB. It was 8000 (32 MB), which was comfortable
# when the whole userland was one multicall binary and stopped being so once
# there was more than one thing in it -- and mkschfs's answer to a full image
# is "try a larger --size", which is a worse thing to read than a number here
# is to change. A raw disk image is sparse on any filesystem worth the name,
# so the unused part costs nothing until it is used.
#
# 262144 blocks, 1 GB, since the root became one apk installs into: Xorg alone
# is 270 MB. Sparse, so the empty part costs nothing on the host.

$(BUILD)/schfs.img: $(MKSCHFS) $(ROOT_STAMP)
	@mkdir -p $(BUILD)
	@rm -f $@
	./$(MKSCHFS) $@ --size $(SCHFS_BLOCKS) --label schos --owners $(AROOT_DIR)/owners --sysroot $(ROOT_TREE)

# --- The apk-managed root ------------------------------------------------------
#
# Alpine's minirootfs, the packages ports/alpine/world names, and SchOS as the
# apk package schos-base -- a root that `apk add` and `apk upgrade` manage.
# See tools/posix/mkaroot.sh for what goes where and why.
#
#   make aroot          the tree and build/schfs.img; `make qemu` boots it
#   make alpine-lock    re-resolve ports/alpine/world against Alpine's mirror;
#                       the one step that looks for newer packages
#
# The build itself is offline once dist/ has the files world.lock names.

alpine-port: $(APK_STATIC) $(ALPINE_MINI)
	$(MAKE) -C ports/alpine world

alpine-lock:
	$(MAKE) -C ports/alpine lock

xprism-lock:
	$(MAKE) -C ports/alpine xprism-lock

$(BUILD)/ports/xprism/payload.tar.gz: $(XPRISM_PORT)/sources.lock $(XPRISM_PORT)/build-deps.lock \
                                    $(ALPINE_MINI) config/images.mk tools/posix/build-xprism.sh tools/posix/sha256check.sh | $(APK_STATIC)
	$(MAKE) -C ports/alpine world PACKAGE_LOCK=../xprism/build-deps.lock PACKAGE_DIST=$(abspath dist/xprism-alpine)
	sh tools/posix/build-xprism.sh "$(APK_STATIC)" "$(ALPINE_MINI)" "$(XPRISM_PORT)/sources.lock" \
	    "$(XPRISM_PORT)/build-deps.lock" dist/xprism-alpine "$@" "$(XPRISM_JOBS)"

$(APK_STATIC) $(ALPINE_MINI):
	$(MAKE) -C ports/alpine "$(abspath $@)"

xprism: $(XPRISM_PAYLOAD)

$(AROOT_DIR)/stamp: $(BUILD)/sysroot.stamp ports/alpine/world ports/alpine/world.lock \
                   $(XPRISM_PORT)/runtime $(XPRISM_PAYLOAD) config/images.mk tools/posix/mkaroot.sh | alpine-port
	sh tools/posix/mkaroot.sh $(SYSROOT) $(AROOT_DIR) $(APK_STATIC) $(ALPINE_MINI) \
	    $(AROOT_KEYS) $(SCHOS_PKGVER) ports/alpine/world.lock dist/alpine \
	    "$(XPRISM_PAYLOAD)" "$(XPRISM_PKGVER)" "$(XPRISM_PORT)/runtime"
	touch $@

aroot: $(BUILD)/schfs.img

.PHONY: alpine-port alpine-lock xprism xprism-lock aroot

# Boot with a SchFS volume attached as the second disk.
#
# Needs the ramdisk-root kernel ("make ramroot" first): with RAMROOT the root
# filesystem comes out of memory and device 1 is free, which is exactly the
# arrangement docs/architecture/schfs.md asks for -- a new-format disk that
# fails to mount cannot stop the system booting. Without RAMROOT, device 1 is
# the live v1 root and the SchFS probe correctly finds nothing there.
#
# Once up:  cat /proc/schfs
qemu-schfs: esp $(BUILD)/schfs.img $(OVMF_CODE) $(OVMF_VARS)
	$(QEMU) -serial mon:stdio $(QEMU_DISPLAY) $(QEMU_ACCEL) $(QEMU_NET) \
	    $(OVMF_DRIVES) -m 1G -smp $(SMP) -machine pc-i440fx-9.2

# -----------------------------------------------------------------------
# Misc
# -----------------------------------------------------------------------
# Nothing that is a real file with real prerequisites belongs here. schos.img
# used to be listed, and being phony made make skip the timestamp check and
# re-run its four dd commands -- including zeroing five megabytes -- on every
# single invocation, including ones where nothing had changed. The file is gone
# with the BIOS loader, but the rule it taught applies to whatever replaces it.
# include/gfx/logo.h is generated but committed, exactly as include/gfx/font.h is: it
# derives from art that changes about never, and making it a build dependency
# would put Python on the critical path of every clean build for no benefit.
# Run this by hand after changing the art.
# The mark (Block S), not the wordmark: its flat silhouette,
# docs/branding/schos-mark-mask.svg, rendered
# to PNG, see docs/branding/README.md.

logo:
	$(PYTHON) tools/python/mklogo.py "$(LOGO_SRC)" include/gfx/logo.h $(LOGO_PX)

# include/gfx/nvfont.h: the boot manager's typeface (Instrument Sans, from
# docs/Website/icyus/fonts), rasterised once and committed, same arrangement as
# logo.h. Needs Pillow, so it is run by hand: nix-shell -p 'python3.withPackages
# (p: [p.pillow])' --run "make nvfont"
nvfont:
	$(PYTHON) tools/python/mknvfont.py docs/Website/icyus/fonts/static include/gfx/nvfont.h

# include/gfx/uifont.h: the same face at Files.app's sizes, Latin as well as
# ASCII. Same arrangement, same Pillow: make uifont.
uifont:
	$(PYTHON) tools/python/mknvfont.py docs/Website/icyus/fonts/static include/gfx/uifont.h files

# The USB vendor/product name database, from linux-usb.org.
#
# Dual-licensed GPL-2.0-or-later **or** 3-clause BSD; SchOS takes the BSD
# option, which is what makes it usable at all. See NOTICE.
#
# Cached in dist/ and refreshed only when you ask, NOT on every build. That was
# the request, and it is the one thing here worth pushing back on: fetching on
# every compilation makes an offline build fail, makes the same source produce
# different images on different days, and puts a third-party web server on the
# critical path of `make`. dist/ exists precisely so a rebuild never needs the
# network -- see docs/layout.md. `make usb-ids` is a deliberate act; the file it
# writes is committed and dated, so what shipped is always knowable.
#
# pci.ids is the same arrangement for PCI, from the PCI ID Repository, under
# the same two licences. `make hwdata` refreshes both.
USB_IDS_URL = http://www.linux-usb.org/usb.ids
PCI_IDS_URL = https://pci-ids.ucw.cz/v2.2/pci.ids

usb-ids pci-ids:
	@url="$(if $(filter usb-ids,$@),$(USB_IDS_URL),$(PCI_IDS_URL))"; \
	 f=$(subst -,.,$@); \
	 echo "==> fetching $$url"; \
	 curl -sfL --max-time 120 -o dist/$$f.new "$$url" || \
	   { echo "   fetch failed; keeping the cached copy"; rm -f dist/$$f.new; exit 1; }; \
	 grep -q "^#.*Version:" dist/$$f.new || \
	   { echo "   that is not a $$f file; keeping the cached copy"; \
	     rm -f dist/$$f.new; exit 1; }; \
	 mv dist/$$f.new dist/$$f; \
	 mkdir -p $(SYSROOT)/usr/share/hwdata; cp dist/$$f $(SYSROOT)/usr/share/hwdata/; \
	 grep -m1 "^#.*Version:" dist/$$f
	@# A truncated or error-page download would otherwise silently replace a
	@# good database with rubbish, which is what the Version check is for.

hwdata: usb-ids pci-ids

# Build the kernel's QR encoder on the host and check it.
#
# A QR symbol with a mistyped table entry still looks like a perfectly plausible
# grid of black squares, so the self-checks in qrtest.c cover what can be
# verified mechanically and the PNG covers the rest: point a phone at it.
QRTEST = $(BUILD)/tools/qrtest$(EXE)

$(QRTEST): tools/qrtest.c kernel/core/qr.c include/gfx/qr.h
	@mkdir -p $(BUILD)/tools
	$(HOSTCC) $(HOSTWARN) -I./include -o $@ tools/qrtest.c

qrtest: $(QRTEST)
	@mkdir -p $(BUILD)
	./$(QRTEST) $(BUILD)/qr.png

# The check that actually decides whether the encoder works: build a symbol and
# read it back with a real decoder, plus a module-for-module comparison against
# a second encoder. Needs Python packages that are not part of the build, so it
# is not wired into `make` -- install them wherever you like and point
# PYTHONPATH at it:
#
#   pip install --target build/pylibs opencv-python-headless numpy segno
#   PYTHONPATH=build/pylibs make qrcheck
# The installer, end to end: boot the ISO with a blank disk, install with
# `schinst --auto`, then boot the disk alone and log in as the account it made.
# About two minutes with KVM. Needs `make iso` first (docs/guides/installing.md).
install-check: $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "install-check: no schos.iso -- make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/install_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)

.PHONY: sip-install-check
sip-install-check: $(BUILD)/schos.sip $(OVMF_CODE) $(OVMF_VARS)
	@test -f schos.iso || { echo "sip-install-check: make iso first" >&2; exit 1; }
	$(PYTHON) tools/python/install_check.py schos.iso $(OVMF_CODE) $(OVMF_VARS) $(BUILD)/sip-install-check $(BUILD)/schos.sip

.PHONY: install-check

qrcheck: $(QRTEST)
	$(PYTHON) tools/python/qrcheck.py

.PHONY: disk all kernel ramroot cmd ports projects finch finch-test sysroot-install apps-install qemu qemu-console qemu-kvm \
        schfs-test schfs-objtest schfs-image-test schfs-check kmem-test mkschfs \
        schfs-fsck crashshot qemu-schfs iso usb qemu-iso clean distclean \
        logo nvfont qrtest qrcheck crashqr usb-ids pci-ids hwdata ovmf esp uefi
.PRECIOUS: $(BUILD)/%.o

# 'clean' removes generated output only. dist/ (upstream tarballs) survives,
# so a rebuild never needs the network.
clean:
	rm -rf $(BUILD) schos.iso kernel/arch/x86_64/vectors.S

distclean: clean
	rm -rf dist

# Header dependencies, from gcc -MD.
#
# This used to be a set of globs including `$(BUILD)/kernel/**/*.d`. make's
# wildcard has no recursive `**`: it behaved as a single `*` and matched
# exactly one level, so build/kernel/core/*.d was picked up while
# build/kernel/arch/x86_64/*.d and build/kernel/fs/schfs/*.d were not.
# Everything under arch/ and schfs/ therefore had NO header dependency
# tracking at all -- editing include/fs/schfs.h or include/arch/mmu.h left stale
# objects that linked without complaint. find actually recurses.
# Files only, and not under the trees that are root filesystems rather than
# build output: Alpine's usr/lib/sysctl.d is a directory, and including it
# stopped every make with "Is a directory".
-include $(shell find $(BUILD) \( -path $(BUILD)/aroot -o -path $(BUILD)/iso -o -path $(BUILD)/ports \) -prune -o -type f -name '*.d' -print 2>/dev/null)

FORCE:
.PHONY: FORCE ldls-r8169-if-present
