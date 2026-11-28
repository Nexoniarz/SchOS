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

`make iso` packages the live kernel and loader in a single FAT image. El Torito
and the GPT EFI partition refer to the same image. A loader launched from
the ISO file tree reads the kernel through `/boot/kernel.extent`.
`make usb` builds a raw MBR image with a FAT32 EFI partition.

## The boot manager

`F8` (or `o` on a serial line) opens a Icyus-styled boot manager, drawn by
`../common/ui.c` in Instrument Sans (`include/gfx/nvfont.h`, regenerate with
`make nvfont`). It takes keyboard and pointer, lists other systems it finds on
the disks and can chain-load them, and has working Firmware Setup, Restart and
Shut Down. See [docs/architecture/boot.md](../../docs/architecture/boot.md#the-boot-manager).
