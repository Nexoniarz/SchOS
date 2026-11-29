# Linux's drivers, in a process

SchOS cannot write a driver for every device that exists. No project can. The
route to the hardware support an established system has is to run Linux's own
drivers, and SchOS does it with [LKL](https://github.com/lkl/linux): Linux
itself, built as a library, inside an ordinary SchOS process. The drivers are
compiled from source into that Linux, so the API they program against is
Linux's own and not an imitation of it. What SchOS maintains is the host side
of LKL and the kernel interfaces below it.

The plan and its state are in [../plan/gpu.md](../plan/gpu.md#lkl-linuxs-drivers-built-from-source).
Today LKL (Linux 6.12) builds for SchOS (`make -C ports/lkl`) and drives PCI
devices from a process: Ethernet cards SchOS has no driver for come up at
boot as SchOS interfaces, and amdgpu is built in, waiting for its first run on
the laptop.

## The rules

### 1. Linux's code may ship in the image

SchOS is GPL-2.0-or-later, and GPL-2.0-only code combines with it, so there is
no licensing reason to keep Linux's drivers out of an image. When an LKL build
ships, its licence and corresponding source are recorded in `NOTICE`
([../licensing.md](../licensing.md) §6).

### 2. It runs in a process, never in the kernel

This is foreign code: a driver we did not write, cannot fully audit and did
not choose the quality of should not be able to take the machine down. A
process that crashes is restarted; the kernel gives the device back first (see
*It can be killed*).

### 3. Facts, not expression, in SchOS's own drivers

SchOS's native drivers (e1000, the RTL8168, AHCI, NVMe, ...) take *facts* from
Linux and other systems — register layouts, magic sequences, device IDs — and
never its expression: comments, macro bodies and implementations are not
carried over. The Linux code LKL builds is Linux's, under its own licence, and
is kept apart from SchOS's tree in `build/ports/lkl`.

## The kernel interfaces it runs on

These were built for SchOS's own userspace drivers (`vgpud`), and they are
what LKL's host side uses. None of them knows what a Linux
driver is.

### `/dev/pci`

A process claims a PCI device and gets its BARs mapped, DMA memory with bus
addresses, and its interrupt (MSI or an unshared INTx line) as something to
wait on. The interface is about *PCI devices*, not about a driver model, so
Linux's `pci_iomap`, `dma_alloc_coherent` and `request_irq` map onto it
directly. See [../../include/dev/pciuser.h](../../include/dev/pciuser.h).

Config-space writes (`PCIIOC_CFG_WRITE`) are limited to the registers a
driver legitimately owns: the owner only, below 0x100, never the BARs, the
expansion ROM or the MSI and MSI-X capabilities — a BAR write is how a device
gets moved out from under the kernel, and the kernel programs MSI itself.
LKL's host (`ports/lkl/host/schos_pci.c`) answers BAR sizing from what the
kernel already knows, hides MSI from Linux (interrupts are INTx through
`read()`), and serves an emulated expansion ROM: the VBIOS from the ACPI VFCT
table, which amdgpu would otherwise look for through ACPI that LKL lacks.

DMA blocks above 32 MB, up to 1 GB, come from free memory rather than the
64 MB arena; LKL's whole RAM is one of them, so every page Linux owns has a
bus address. A `/dev/pci` mapping can be mapped `MAP_FIXED` — LKL in MMU mode
places its RAM that way — and unmapped in parts.

### Giving a device up — `release`

A driver in the kernel has a `release` hook, and `/dev/pci` calls it before
handing its device to a process. Letting go is three things, and the third was
missed at first:

1. quiesce the hardware — mask interrupts, stop the rings;
2. **mask the interrupt line.** The kernel's handler is gone and the device is
   about to be brought up by a driver in a process, so nothing will acknowledge
   the cause: `irq 11: 449905 interrupts/second -- a device on this line is not
   acknowledging it`. It comes back when the process asks for it with
   `PCIIOC_IRQ`.
3. **take the interface out of the stack.** An interface left behind keeps its
   address and its route, so the stack goes on choosing it, and every frame
   reaches a `transmit` that correctly refuses. Packets stop and nothing
   reports an error.

The boot display is the same handover for a GPU: `PCIIOC_CLAIM_BOOT_DISPLAY`
retires the firmware framebuffer, and is refused (`EBUSY`) while anything still
maps it. `make boot-display-check` tests that in QEMU.

### Ports — the TSS I/O permission bitmap

Some drivers use `in`/`out` instructions directly; e1000's reset path does so
deliberately. A process holding a device gets that device's I/O BARs **and no
other ports**: the per-CPU TSS bitmap, not `IOPL=3`, which would hand over all
65536 including the interrupt controller and the disk. See
[../../include/arch/ioperm.h](../../include/arch/ioperm.h).

### The class bridge — `/dev/netdev`

`/dev/pci` with the arrows reversed: that hands a device *to* a process, this
lets a process *be* a network interface. It supplies a MAC, and
`read()`/`write()` carry the frames; lwIP never learns that the thing behind
`netdev_ops` is not a driver. `cmd/netecho` is a test interface with no
hardware at all. See [devices.md](devices.md) and
[../../include/net/netuser.h](../../include/net/netuser.h).

`lkl-pci -N` is the LKL end of it (`ports/lkl/host/netbridge.c`). Linux's
driver brings the card up as `eth0` with no address, and with IPv6 off
(`ipv6.disable=1`), so Linux's own stack stays quiet on the wire. A raw
`AF_PACKET` socket bound to `eth0` carries the frames to and from
`/dev/netdev`, and the card becomes `lkl0` in SchOS, with the card's MAC.
SchOS's stack asks DHCP for its address like on any other interface.

One Linux can drive several cards, so `/dev/netdev` is eight interfaces:
`/dev/netdev`, `/dev/netdev1` … `/dev/netdev7`. The minor number picks the
interface, and the bridge takes the first one nobody holds. A restarted Linux
gets the same ones back in the same order, so `lkl0` stays the same card.
GRO is turned off on each bridged interface. With it on, Linux merges a TCP
stream into packets of up to 64 KB before the packet socket sees them, and
SchOS takes frames: pings and DHCP passed while every download stalled.

`/dev/pci`'s interrupts belong to the descriptor `PCIIOC_IRQ` was asked on,
not to the process. So one process can wait on several devices' interrupts,
one descriptor each. A process with one binding still gets it on any
descriptor, as before.

## Installing a driver

Installing a driver on SchOS works like on a Linux distribution: install the
firmware package, and the driver is already there. The drivers are built into
LKL. What varies from machine to machine, and is packaged, is the firmware.

- **Firmware is SchOS's `/lib/firmware`, read on demand.** Linux's
  `request_firmware()` asks the host for each path it would try on Linux
  (patch 0006): `/lib/firmware/NAME`, the `updates/` directories, and the
  `.zst` and `.xz` forms. It gets SchOS's file at that path and decompresses
  it itself. `/usr/lib/firmware` is tried too. Any distribution's firmware
  package therefore just works, because they all install to those paths:
  Alpine's `apk add linux-firmware-rtl_nic`, Debian's `firmware-realtek`, or
  Arch's `linux-firmware`. `make lkl-pci-check` loads a plain file and a
  `.zst` file this way.
- **Which device gets which driver** is Linux's own table. Linux 6.12 writes
  no aliases for built-in drivers, so patch 0006 adds
  `/proc/lkl_pci_aliases`. `lkl-pci -A` prints it at build time as
  `/usr/lib/lkl/modules.alias`, in modpost's format. A device's `MODALIAS`
  (from `/dev/pci` and its config space) is matched against it with the
  usual globs.
- **`modprobe.d` counts.** `/etc/modprobe.d`, `/run/modprobe.d`,
  `/usr/local/lib/modprobe.d`, `/lib/modprobe.d` and `/usr/lib/modprobe.d`
  are read like modprobe reads them:
  - `options r8169 aspm=0` becomes `r8169.aspm=0` on Linux's command line;
  - `blacklist igb` and `install igb /bin/false` leave the device alone.

  Because the drivers are built in, a blacklisted driver cannot be stopped
  from binding once LKL runs on the device. So a device that any blacklisted
  driver matches is not started at all.
- **The `lkl-drivers` job** (`lkl-pci -S`) does this at boot:
  - It matches every device no SchOS driver has taken.
  - It starts **one** Linux for all the Ethernet cards it found
    (`lkl-pci -N 00:0c.0,01:00.0`; patch 0007 gives each its own PCI bus).
    That Linux gets 64 MB plus 16 MB per card: 80 MB for one card, 96 MB for
    two. Before, every card was a whole Linux of 160 MB. Its log is
    `/var/log/lkl/linux.log`; the job's own log is
    `/var/log/lkl/drivers.log`.
  - It restarts that Linux if it crashes, up to three times within a minute.
  - On `SIGHUP` it stops that Linux and matches everything again, so a new
    firmware package or a `modprobe.d` edit takes effect without a reboot.
    Its pid is in `/run/lkl-drivers.pid`. With nothing to start, it waits for
    `SIGHUP` instead of exiting.
  - A matched driver that needs firmware and is not in `/etc/schos/drivers`
    gets a hint in the log: `igb needs firmware: schdrv add igb`.
  - Display and Wi-Fi matches are listed, not started, until their bridges
    exist ([../plan/gpu.md](../plan/gpu.md), steps 5 and 6). `gpu-probe` runs
    amdgpu by hand.
- **`lkl-pci -a`** prints the same decisions without starting anything, so
  the effect of a `modprobe.d` edit can be checked.

### `schdrv` and `/etc/schos/drivers`

`/etc/schos/drivers` is the list of drivers this machine has installed, one
Linux driver name per line. It works like apk's `/etc/apk/world`: you say what
you want, and `schdrv sync` makes the machine match.

```
schdrv                  installed drivers, and this machine's devices
schdrv detect [-a]      the drivers this machine's devices match (-a: add them)
schdrv add r8169        add it to the list and download its firmware
schdrv del r8169        take it out, and its firmware with it
schdrv sync             after editing the list by hand
schdrv firmware r8169   the firmware files a driver can ask for
```

The drivers are built into LKL, so installing one means getting its firmware.
Each driver's `MODULE_FIRMWARE` paths come from the build
(`/usr/lib/lkl/modules.firmware`, from Linux's `modules.builtin.modinfo`).
Alpine splits `linux-firmware` by folder, so `rtl_nic/rtl8125b-2.fw` is in
`linux-firmware-rtl_nic`, and loose files are in `linux-firmware-other`.
`schdrv` installs every listed driver's packages with
`apk add --virtual .schos-drivers …`, so the firmware is tracked as one
virtual package: removing the last driver that needs a package removes the
package. Afterwards it sends the `lkl-drivers` job `SIGHUP`.

Another distribution's firmware package works just as well when installed by
hand (see above); `schdrv` is the Alpine way of choosing it by driver.

`make lkl-auto-check` boots QEMU with two `igb` cards, which SchOS has no
driver for, and checks the whole chain:
- the job starts one Linux of 96 MB for both cards;
- SchOS gets a lease on each and pings through them;
- `schdrv add r8169` downloads `linux-firmware-rtl_nic` from Alpine through
  that network, `schdrv del` removes it, and the job rescans each time;
- `options` and `blacklist` lines change what `-a` says.

A distribution's *kernel-module* packages (`.ko` files, such as Alpine's
`linux-lts`) are a different matter. They are built for an x86 Linux kernel of
one exact version and configuration. LKL is a different architecture, so they
cannot load (see the last section). A driver Linux has but
this LKL lacks is a `ports/lkl/schos.config` line, not a package.

What is built in is listed in `ports/lkl/schos.config`:
- Ethernet: e1000e, igb, igc, r8169 (every RTL8168/8111 and RTL8125),
  8139too, alx, atl1c, tg3;
- amdgpu;
- nvme, from LKL's defconfig. SchOS's own NVMe driver takes those devices
  first.

e1000 is SchOS's own driver; Linux's needs port I/O, which LKL lacks.
Function 0 of a device is the only one LKL's PCI host can reach.

## It can be killed

A process holding a device is one that may crash, so `exit()` gives back
everything it held: `pciuser_release_all()` clears bus mastering, frees its
DMA and masks its interrupt, and `netuser_release_all()` takes its interface
down. A second run of the driver gets the same device, cleanly.

## It is not a security boundary

There is no IOMMU, so a driver in a process can point its device at any
physical address. For SchOS's own drivers that isolates bugs, not intent; for
foreign drivers it is the strongest argument for an IOMMU the project has.

## Why from source, and not compiled modules

Until 2026-11 SchOS loaded compiled `.ko` files instead, and implemented the
kernel functions they import itself. It worked for small drivers in QEMU, and
was dropped for two reasons:

- **The surface.** Every function a module imports has to be written again.
  amdgpu imports thousands; 683 were still missing, and a stub that returns
  zero is a specific wrong answer, not an absent one.
- **The layouts.** A compiled module bakes in every structure offset of the
  kernel it was built for, and each one has to match exactly.

Built from source in LKL, both problems are Linux's own and already solved.
The code is in git history before 2026-11-29; the kernel interfaces above
outlived it.
