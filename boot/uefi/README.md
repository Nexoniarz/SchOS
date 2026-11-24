<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# UEFI loader

The loader. This directory once existed only so the BIOS path could be moved
into `boot/bios/` without pretending the split was hypothetical; it is now the
only path there is.

See `../README.md` for the hand-off contract a loader has to satisfy. The
short version: the kernel wants long mode with paging on, its ELF segments
placed, a 24-byte-entry E820-shaped memory map, and framebuffer geometry — and
it does not care which firmware produced them.

The build compiles the loader as x86-64 PE/COFF with clang and lld-link.
It loads the ELF kernel, selects a GOP framebuffer, records the memory
map and calls `ExitBootServices` before handing off to the kernel.
See [the boot contract](../README.md) and [boot architecture](../../docs/architecture/boot.md).

`make iso` packages the loader in an EFI El Torito image. `make usb` puts
`EFI/BOOT/BOOTX64.EFI` on a raw FAT32 EFI system partition for removable boot.

## The boot manager

`F8` (or `o` on a serial line) opens a Niveus-styled boot manager, drawn by
`../common/ui.c` in Instrument Sans (`include/gfx/nvfont.h`, regenerate with
`make nvfont`). It takes keyboard and pointer, lists other systems it finds on
the disks and can chain-load them, and has working Firmware Setup, Restart and
Shut Down. See [docs/architecture/boot.md](../../docs/architecture/boot.md#the-boot-manager).
