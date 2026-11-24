<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/branding/schos-wordmark-white.svg">
  <img src="docs/branding/schos-wordmark.svg" alt="SchOS" width="320">
</picture>

# SchOS

**An x86-64 operating system with its own kernel, a Linux-compatible userland and a NeXT-inspired desktop.**

SMP kernel · copy-on-write filesystem · Linux syscall ABI · Alpine packages · Xorg · Linux's own drivers

</div>

---

SchOS is a hobby operating system built by one person. It began as
[xv6](https://github.com/mit-pdos/xv6-public) and almost nothing of that is left:
the scheduler, the memory manager, the trap path and every driver have been
rewritten for x86-64 and for more than one processor, and the filesystem is a
different one. The syscall table speaks Linux's numbering, so **real Linux
programs run on it unmodified** — statically or dynamically linked, straight out
of Alpine's package repositories — and a desktop (Xorg and Window Maker) and a
web browser (NetSurf) come up on the framebuffer.

The live system has booted from USB on three physical machines. QEMU is the
repeatable test environment. See [current limitations](#not-there-yet) for
hardware and desktop features still under development.

## In numbers

<!-- stats:begin -->
| | |
|---|---|
| **First-party code** | 106,338 lines, plus 28,538 lines of comments (21%) in 409 files |
| **Kernel** (`kernel/`, `include/`) | 60,116 lines of code, 17,749 of comments |
| **Syscalls** | 232, of which 216 on Linux numbering |
| **Drivers** | 16 in the kernel |
| **First-party programs** | 41 command source directories, 0 desktop application bundles |
| **Alpine packages** | 210 pinned in `world.lock`, from 50 entries in `world` |
| **History** | 310 commits since 2026-08-09 (107 days) |

<details>
<summary>Lines by language</summary>

| Language | Code | Comments |
|---|--:|--:|
| C | 96,539 | 25,073 |
| Finch | 2,500 | 291 |
| Python | 2,054 | 288 |
| Shell | 1,459 | 718 |
| PowerShell | 1,446 | 686 |
| Assembly | 1,055 | 377 |
| Make | 1,048 | 963 |
| Perl | 129 | 45 |
| Linker script | 75 | 69 |
| Nix | 33 | 28 |

</details>

<sub>Measured by <code>tools/python/stats.py</code> from the working tree.
Source totals exclude third-party ports, generated tables and vendored website assets.</sub>
<!-- stats:end -->

## What it is made of

| Layer | Name | What it is |
|---|---|---|
| System | **SchOS** | The distribution — kernel, userland, tooling |
| Kernel | **SchIFT** | Multi-core x86-64 kernel with a modular VFS and Linux's syscall ABI |
| Filesystem | **SchFS** | Transactional, copy-on-write, the root filesystem |
| Image format | **SCFF** | The SchOS Compressed File Format the live root ships in |
| Packages | **apk** | Alpine's package manager manages the root; SchOS itself is the package `schos-base` |
| Desktop | **Xorg + Window Maker** | Alpine's desktop on the framebuffer, with first-party `.app` bundles |
| Crash screen | **PSOGM / GMMOS** | The Purple Screen of Guru Meditation, and the micro OS that runs under it |

`uname -s` reports `SchIFT`, the way every Unix reports its kernel rather than
its distribution.

## What works

**Kernel** — Long mode, 4-level paging, preemptive multitasking, a fair-share
scheduler with `nice`. **SMP** up to 64 processors, enumerated from the ACPI
MADT. **Threads** (`clone`, `futex`, TLB shootdowns), **demand paging** for the
huge reservations browsers make, shared cached pages for file mappings, and
dynamic linking. ACPI through
[uACPI](https://github.com/uACPI/uACPI): interrupt routing, the power button,
clean power-off and reset, batteries and AC through a laptop's embedded
controller, and deep idle states. Memory sized from the firmware's map, up to 256 GB.

**Filesystem** — **SchFS** is the root: a copy-on-write B-tree with an uberblock
ring, so a crash leaves either the old tree or the new one and there is nothing
to repair. The live image ships as **[SCFF](docs/architecture/scff.md)**: the
root compresses with zstd to about a third of its size and is unpacked a chunk at
a time, the first time something reads it. `/proc`, `/sys` and `/dev` are
synthesised, in Linux's layouts, because that is what the programs read.

**Linux software** — `fork`, `clone`, `exec`, pipes, signals, sessions and job
control, `mmap`, POSIX and `memfd` shared memory, Unix sockets with descriptor and
credential passing, `poll`, `epoll`, `eventfd`, `timerfd`, `signalfd`, `inotify`,
pseudo-terminals. The root is managed by Alpine's **apk**: `ports/alpine/world`
says what is installed, `world.lock` pins it, and `apk add` fetches more over HTTPS.

**Desktop** — **Xorg with Window Maker**, NetSurf, SDL games and seven bundled
applications, including the NeXT-inspired Files, System Monitor and Volumes.
[IcyusKit and the bundle layout](docs/architecture/bundles.md) give the apps a
common toolkit and resource layout. Xorg uses Linux fbdev and persistent evdev
input devices, with login prompts on eleven virtual terminals and X on tty7. Mesa
provides software OpenGL 4.6 and Vulkan through llvmpipe and lavapipe. ALSA
uses the OSS devices backed by AC'97 or Intel HDA.

**Drivers** — written from the specifications, and **Linux's own, unmodified,
through [LDLS](docs/architecture/ldls.md)**: a `.ko` runs in an ordinary process
and reaches the hardware through `/dev/pci`, so a crashed driver costs an interface,
not the machine. The Linux Intel driver carries traffic in QEMU and the Linux
Realtek `r8169` driver probes the laptop's adapter.

| | |
|---|---|
| Storage | AHCI (SATA), NVMe, IDE, USB mass storage |
| Network | Intel e1000, Realtek RTL8139 and r8169 (the latter also as Linux's driver in a process) |
| USB | xHCI, hubs, HID keyboards and mice |
| Input | PS/2, I2C-HID laptop touchpads and keyboards (DesignWare I2C, found through ACPI) |
| Display | UEFI GOP framebuffer, virtio-gpu, Bochs/stdvga |
| Audio | AC'97, Intel HDA (QEMU playback verified) |

**Networking** — ARP, IPv4, ICMP, UDP, TCP and DHCP on lwIP; DNS, `wget` and `curl`
over **HTTPS**, `ping`, `httpd`, netlink for `getifaddrs` and `ip route`.
`resolvconf` updates DNS from DHCP, and the IPv4 default route can fail over
to another usable adapter when the current link drops.

**When it dies** — PSOGM, the Purple Screen of Guru Meditation: stop code, fault
address, call chain, and the log as QR codes. Under it runs **GMMOS**, a micro OS with
its own keyboard drivers, so a dead machine can still show its log, take a few
commands, and restart or power off.

**Hardware tested in earlier builds** — AMD B550 desktop (Ryzen 5 4600G), ASUS
TUF A15 laptop and a Windows 8-era Ivy Bridge HP all-in-one. Display, touchpad,
USB input and wired networking still need repeat testing on the laptop.

## Quick start

```sh
make          # kernel + UEFI loader + root filesystem
make qemu     # build it and boot it
make iso      # UEFI ISO for virtual machines or compatible firmware
make usb      # raw FAT32 USB image for UEFI removable-media boot
./write.sh sdX build/schos-usb.img   # write to the selected USB disk on Linux
```

With xorriso, the ISO is a hybrid image that can be written directly to USB.
If the stick is missing from the firmware boot menu, `make usb` builds
`build/schos-usb.img` with a single FAT32 EFI system partition. It uses
`sfdisk` and mtools. Write it with `./write.sh sdX build/schos-usb.img`.
The live system runs from RAM. Log in on the console and type `startx` for
the desktop.

Builds on **Linux, macOS, FreeBSD/OpenBSD/NetBSD and Windows** (Git Bash). The
toolchain is clang + lld everywhere — it is a cross-compiler by construction, so
one LLVM install targets the bare-metal kernel, the UEFI loader and musl
userland from any host; `nix-shell` supplies all of it. See
**[docs/guides/building.md](docs/guides/building.md)** for prerequisites per platform.

## Testing

Booting to a prompt proves nothing: a filesystem can mount and still fail the
first real command, and that has happened here. So the test harness drives the
serial console and asserts on what comes back.

```sh
tools/windows/bootcheck.ps1            # boot, run real commands, check the answers
tools/windows/bootcheck.ps1 -Tty -Ps   # terminal behaviour, process enumeration
make schfs-check                       # SchFS B-tree, object and image suites
make ldls-check                        # Linux module loader and kernel API suites
```

`bootcheck` is PowerShell because `pwsh` runs on every supported host. Several
programs in `cmd/` (`socktest`, `memfdtest`, `xready`, …) exist to be run *on* the
system and report which of their own checks failed. See
**[docs/guides/testing.md](docs/guides/testing.md)** for what each proves. The numbers at
the top come from `python3 tools/python/stats.py`, which updates this README and
the [repository website](docs/Website/README.md) together.

## Layout

```
kernel/     arch/ core/ dev/ drivers/ fs/ net/ proc/ sys/ acpi/ gmmos/ scff/
  fs/schfs/     the filesystem -- same source the host tools compile
ldls/       the Linux driver layer: the .ko loader, BTF reader, Linux symbols
include/    kernel and userland headers, by subsystem (arch/ core/ fs/ dev/ ...)
boot/       uefi/ (PE loader)  common/ (shared loader UI)
lib/ cmd/   first-party userland runtime and programs
app/        the applications, one folder per bundle (Files, Calculator, ...)
config/     build settings, driver selections, and QEMU defaults
packaging/  schos-base files under base/root/ and generated staging under staging/
ports/      third-party software built from source; ports/alpine is the apk root
tools/      windows/ (.ps1)  posix/ (.sh)  python/ (.py)  and .c/.pl
projects/   installer and SchFS-for-Linux designs
docs/       architecture/ (what it is)  plan/ (what's next)
            guides/ (how to work on it)  history/ (why it's like this)
            Website/ (the site, and the docs reader)
```

**[docs/README.md](docs/README.md)** is the index. If you are reading the tree
for the first time, [docs/architecture/README.md](docs/architecture/README.md)
is the system layer by layer, and [docs/plan/roadmap.md](docs/plan/roadmap.md)
is everything still open.

One rule worth knowing: **the kernel and the host tools compile the same SchFS
source**. `mkschfs` cannot disagree with the kernel about the on-disk format,
because there is only one implementation — found and fixed on the host, where a
test takes a second instead of a boot.

Another: **syscalls are declared in exactly one place**,
`kernel/sys/table.inc`. Everything else is generated from it.

## Not there yet

- **`.sip` installation packages.** The live ISO installs to a disk
  ([installing.md](docs/guides/installing.md)) by copying the running system;
  the package format it is meant to apply instead is still a design
  ([projects/schinst](projects/schinst/README.md)).
- **Native GPU acceleration.** The live image uses software Mesa. Threaded LDLS
  can inspect the AMD, Nouveau and virtio DRM module stacks, and a separate QEMU
  VirGL experiment rendered OpenGL on the host GPU. The native path still needs
  a DRM device, missing Linux interfaces and IOMMU-backed DMA isolation.
  See [the GPU plan](docs/plan/gpu.md).
- **Device coverage.** eudev sees PCI and USB, including USB hot-plug. Block
  devices still need sysfs coverage.
- **WebKit sandbox.** Epiphany has rendered a page in a development run with
  its sandbox disabled. NetSurf is the browser shipped in the live image.
- **USB 2.0 controllers (EHCI)** have no driver. On older machines the ports
  wired only to EHCI do nothing; xHCI ports work.
- **Touchpads run in mouse mode**: pointer, click and tap, but no two-finger
  scroll yet.
- **Laptop support.** Wi-Fi, native HDA speaker and jack handling, and sustained
  traffic through Linux `r8169` on the physical laptop remain open.
- SchFS has no Linux driver yet; the plan is on-disk format version first, then
  FUSE, then a kernel module.
- CFF/OpenType outlines and TrueType hinting are deliberately out of scope.

## Licensing

**GPL-2.0-or-later**, copyright Nexoniarz. See [LICENSE](LICENSE).

The kernel derives from xv6, which is MIT — see [LICENSE.MIT](LICENSE.MIT).
Third-party code redistributed in a built image (musl, toybox, mksh, zstd, the
fonts, and Alpine's packages, each under its own licence) keeps that licence;
[NOTICE](NOTICE) carries the attributions. See [docs/licensing.md](docs/licensing.md).

Drivers may be adapted from BSD sources and, since the move to the GPL, from
Linux — GPL-2.0-only code combines with GPL-2.0-or-later, and the result ships
under GPLv2. Linux's own drivers run unmodified through LDLS, and the ISO ships the
Realtek `r8169` set and its firmware; their licences and source are in [NOTICE](NOTICE). Best of
all is still the public specification — xHCI, virtio, AHCI, e1000 — which carries
no licence on what you write from it.

---

<div align="center">
<sub>Built with stubbornness and a serial console.</sub>
</div>
