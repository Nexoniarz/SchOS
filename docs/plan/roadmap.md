# Implementation status

[The Last Roadmap](last-roadmap.md) defines the release scope. This page
tracks what the SchOS tree can run today, what is partly implemented, and
what still needs engineering or validation. Subsystem details are in the
[architecture notes](../architecture/README.md).

## Current state

| Area | Working | Still needs |
| --- | --- | --- |
| Live image and installer | UEFI boot, SchFS root, text Setup and installation from the live image or a SIP package it finds on a mounted volume | Rerun raw USB and chainloading on the three target machines. Build graphical Setup and boot entries. Validate updates and recovery. |
| XPrism | The x86-64 image starts XPrism from `startx`. QEMU exercises control by keyboard and `chvt`, framebuffer restoration after RTC wake, and software OpenGL and Vulkan. | Qualify VT switching and suspend on physical displays. Complete the PAL, device and session management, policy and launcher integration, WX11, and native rendering tests. |
| GPU and display | Kernel simpledrm and software-rendered sway in QEMU. LDLS can drive two virtio GPU scanouts. The staged AMDGPU stack has reached register reads against an emulated 680M endpoint. | Expose hosted KMS and render nodes, finish DMA-BUF and synchronization, then validate physical AMDGPU and Nouveau initialization, acceleration, hotplug, PRIME and display timing. |
| SchWM and SchDE | The opt-in SchWM manages X11 placement, focus, move, resize, close, maximization, fullscreen and four virtual workspaces. Files already has columns, previews and drag-and-drop. The bundle loader and native applications are in the image. | Add decorations, minimization, per-monitor placement and XPRISM-SCENE to SchWM. Build the SchDE session, workspace controls, MicroDock, Status Capsule, permissions and settings, and decide which Files code to carry into Workspace. |
| Icyus | IcyusKit supplies a dark theme, accent derivation, Crystal/Glacial geometry, and reduced-motion primitives. | Apply Icyus across SchWM and SchDE. Finish native light appearance, live theme updates, and accessibility validation. |
| SchIFT and power | x86-64 SMP, anonymous swap, suspend and hibernation have QEMU coverage, including resume with swapped pages. | Stress memory, scheduling and locking. Validate repeated sleep and hibernation with real storage, graphics, and network drivers. |
| Network and laptop devices | Ethernet works in QEMU. Hosted r8169 reaches the laptop's PHY. HDA plays in QEMU, and the touchpad sends mouse events. | Test sustained r8169 traffic on the laptop. Bring up Wi-Fi and Bluetooth, then finish HDA jack and amplifier handling, lid events and touchpad gestures. |
| SchFS on Linux | FUSE passes its semantics, fsx and fsstress tests. Most applicable generic xfstests pass. | Resolve the remaining xfstests failures and coverage gaps before a native Linux module. |
| Application and service compatibility | Alpine packages run through the Linux ABI. NetSurf ships, Finch builds three bundled commands on the host, and schinit runs jobs, including socket-activated ones. | Stabilize WebKit, upstream Finch's musl C importer fix, and run Finch on SchOS. |
| ARM64 and RISC-V 64 | Both have entry and exception assembly, low-level CPU and MMU code, and interrupt-controller support in `kernel/arch/`. | Wire each port into a kernel build and boot target. Complete platform initialization, get to QEMU userland, then validate SMP, drivers and physical boards. |

## 0. Checks on real hardware

The live system boots from USB, mounts SchFS, logs in, starts X with Window
Maker and fetches over HTTPS. Each piece has been seen working, most of it in
QEMU/OVMF; what is left is re-running it on the machines it is for.

- **A fresh end-to-end run** of the single-copy hybrid ISO, including raw USB
  and a real chainloader, on the AMD B550 desktop, the ASUS TUF A15 and the
  Ivy Bridge HP all-in-one. Check firmware mode selection,
  the early console, USB input and the touchpad ([boot.md](../architecture/boot.md),
  [usb.md](../architecture/usb.md)). [The hardware guide](../guides/hardware-report.md)
  says how to capture a failure.
- **Linux's `r8169` on the laptop.** It finds the PHY; sustained traffic is
  unverified ([networking.md](../architecture/networking.md)).
- **Hibernation on the laptop**, by the checklist in
  [power.md](../architecture/power.md#on-real-hardware): QEMU covers every
  driver SchOS has, real firmware and real disks are what is left.
- **XPrism VT and suspend on physical displays.** QEMU covers both with
  framebuffer captures ([testing.md](../guides/testing.md)).
- **A tagged release** after v0.1.0.

## 1. Storage and the boot path

A USB disk, a SATA disk, an NVMe SSD and their partitions boot, and the root is chosen at boot from
what is present ([boot.md](../architecture/boot.md)).

- **Interrupt-driven, queued I/O for AHCI and NVMe.** Both poll for completion, one command at a time
  per disk: enough to boot and run, not to be fast.

## 2. Graphics

- **Per-GPU DRM devices** served by LDLS, with KMS for display controllers
  and render nodes for acceleration. PCI-address selection and two independent
  virtio GPU scanouts are the current test bed. See [gpu.md](gpu.md).
- **Hybrid graphics on the TUF.** Bring up the Radeon 680M, map the panel and
  external connectors to their owning GPU, and add RTX render offload with
  shared buffers and explicit synchronization.
- **Presentation and synchronization** for accelerated scanout, including
  buffer exchange and vblank events.
- **Text layout** in the native toolkit, including advance widths and kerning.
- **Physical display validation** on machines with multiple GPUs and unusual
  GOP modes, including the NVIDIA laptop. The loader currently chooses the
  framebuffer used by the console and XPrism.

## 3. Networking

- **LDLS wireless, after graphics.** Bring up [Wi-Fi, then Bluetooth](wireless.md).
  Wi-Fi needs the Linux wireless stack and `nl80211` for `wpa_supplicant`.
  Bluetooth needs USB driver hosting and the HCI and management interfaces
  used by BlueZ.
- **IPv6.**
- **A netlink event stream**, for anything that wants to be told a link changed.

## 4. The hardware that makes a laptop a laptop

- **HDA on real laptops.** The driver exists and plays in QEMU ([audio.md](../architecture/audio.md));
  left are a speaker amplifier switched by a GPIO, and jack detection (unsolicited responses), so
  that speakers mute when headphones go in.
- **Embedded-controller queries** (ACPI `_Qxx`) for lid and other laptop events. AC and battery status already
  update through power-supply uevents.
- **CPU frequency control** (AMD CPPC; Intel HWP/EIST). Idle already reaches `_CST`'s C2; under load the cores run at
  the firmware's default clock.
- **Touchpad gestures** — two-finger scroll, palm rejection — on top of I2C-HID's mouse mode.
- **An IOMMU** (VT-d / AMD-Vi), which turns "a driver in a process is isolated against bugs" into "against malice" —
  the largest honest caveat on [ldls.md](../architecture/ldls.md).

## 4b. Applications

- **Epiphany.** WebKit has rendered a page with its sandbox disabled, then
  crashed; the image ships NetSurf ([packages.md](../architecture/packages.md)).
- **Finch on SchOS.** The compiler runs on the build host only. Running it
  inside SchOS needs clang 21 and libclang from Alpine and a seed built for
  musl ([finch.md](../architecture/finch.md)). The C importer's fix for
  tag-only structs (musl's `sockaddr_in`) is in the local copy of Finch and
  has to go upstream.
- **Finch bindings** for `/dev/pci`, `/dev/netdev`, schinit's job protocol and
  IcyusKit, generated from `include/uapi/` by the C importer so they cannot
  drift. Nothing has needed them yet.
- **More programs in Finch**, those that parse text they did not write first:
  `resolvconf`, `hwreport`, then `passwd` and `su`. Not `schinit` until Finch
  programs have run on hardware for a while. Moving a program deletes its C.
- **The remaining one-name pairs** of the two filesystem faces
  ([bundles.md](../architecture/bundles.md#the-filesystem-has-two-faces)):
  `/mnt` (a link into `/Volumes`, or root's alone), `/Library/Fonts` with
  `/usr/local/share/fonts`, `~/Library/Fonts` with `~/.local/share/fonts`, and
  whether `~/Library/Preferences` and `~/Library/ApplicationSupport` become
  `~/.config` and `~/.local/share`.
- **GNUstep applications** (compatibility level 2 in
  [bundles.md](../architecture/bundles.md#compatibility-with-macos-and-gnustep)):
  base, GUI and back end, and `libobjc2`.
- **The in-kernel LDLS window.** The unused kernel-side LDLS mapping and the
  display vtable are still in the tree; userspace LDLS replaced them. To delete,
  on the owner's word.

## 5. XPrism, SchWM and SchDE

The current desktop is [XPrism with Window Maker](../architecture/desktop.md).
The [release desktop](last-roadmap.md#5-xprism-integration) uses SchWM and
SchDE with XPrism. Sway and foot exercise the kernel's simple DRM device
through `make kms-check`.

1. Qualify VT switching and power transitions on the target hardware.
   `make xprism-check` covers the release/acquire handshake and framebuffer
   restoration after RTC wake. The current package uses XPrism's Linux ABI
   paths and static SchOS evdev configuration. Bring up the PAL device and
   session integration against SchIFT and LDLS.
2. Complete hosted KMS, render nodes, DMA-BUF and sync files, then qualify
   XPrism's modesetting and compositor paths. Test OpenGL, Vulkan, multiple
   GPUs and displays, hotplug, frame timing and supported color modes.
   See the [GPU plan](gpu.md).
3. Extend SchWM's ICCCM and EWMH behavior from its current opt-in session.
   SchWM supports maximize, fullscreen, and four virtual workspaces. Add
   decorations, minimization and per-monitor placement, then connect visual
   policy to XPRISM-SCENE. Build the SchDE session and shell around it, including
   graphical workspace controls.
4. Bind app bundle identity to XPrism's namespace and capability policy
   through the launcher. Integrate permission controls and WX11, then test
   that Wayland clients keep their own identity and permissions.

## 5b. The boot manager

The loader ([boot.md](../architecture/boot.md#the-boot-manager)) is now an Icyus-styled window: bevelled keys, wells, Instrument Sans,
keyboard and pointer, a list of other systems it finds on the disks and can chain-load, the F8 options (resolution with its
"keep this?" confirmation, verbose boot), and real Firmware Setup, Restart and Shut Down.

Still to do:

- [ ] boot entries from a file on the ESP (several kernels, command lines, "drivers off", a default and a timeout), instead of
      the two fixed ways of starting this system
- [ ] a SchFS partition as a boot source, not just the volume the loader came from
- [ ] an honest failure screen for the loader's own errors (today `die()` prints to the console)
- [ ] the pointer path verified on a real machine; QEMU with OVMF never delivered a USB mouse event to the loader
- [ ] light appearance, and a theme read from the ESP

It is its own piece of work in `boot/uefi/`; the kernel's TrueType rasteriser is not available at that point, which is why the
loader carries a pre-rasterised face (`include/gfx/nvfont.h`).

### The installer and `.sip`

Scoped in [`projects/schinst/README.md`](../../projects/schinst/README.md), which holds the detail. In short:

- [x] An installer: `cmd/schinst`, text-mode, run from the live ISO. It partitions (GPT), formats, copies the running
      system with `mkschfs`, configures it and installs the loader ([installing.md](../guides/installing.md)).
- [x] `.sip` format specification: [sip.md](../architecture/sip.md)
- [x] `sip create` (`tools/sip.c`) captures a directory tree into a package
- [x] Setup installs from the original SCFF live root by default. It applies
      standalone SIP packages through `mkschfs --sip`.

`.sip` is modelled on WIM, and the thing worth copying from WIM is that it is **file-based, not block-based**: one
file holds a whole filesystem, applies to a partition of any size, and several images can share their common files.

The three questions that were open are decided in [sip.md](../architecture/sip.md#decisions): zstd per file, several
images per package in the format, no direct mount in version 1. Still open:

- [ ] A graphical installer.
- [x] Setup discovers a standalone SIP package at the top of any mounted volume;
      `--sip FILE` still names one exactly. `make sip-install-check` installs that way.

Its GUI is the boot manager's (5b) — the installation environment starts in it — or an X client.

## 5c. Socket activation

Done: a job's `[Socket name]` section (`Path` or `Port`) makes `schinitd` hold the
listening socket and start the job on the first connection, handing it over as fd 3
with `LISTEN_FDS`, `LISTEN_PID` and `LISTEN_FDNAMES` ([init.md](../architecture/init.md#socket-activation)).
Left: moving a SchOS service onto it -- `lsregister`'s registry
([bundles.md](../architecture/bundles.md)) is the natural first one.

## 6. SchFS beyond SchOS

The format is settled (version 2, [schfs-format.md](../architecture/schfs-format.md)) and lives in `lib/schfs/`,
compiled alike into SchOS's kernel, the host tools and the Linux driver. Snapshots are taken and dropped on a mounted
volume, scrub re-reads a mounted volume against its checksums, `schfs_fsck --repair` mends an unmounted one, and a
fuzzer feeds damaged images to the mount ([schfs.md](../architecture/schfs.md)). On Linux, FUSE carries birth times
(libfuse 3.18), `O_TMPFILE`, reflink through `copy_file_range` and `SEEK_DATA`/`SEEK_HOLE`.

What is left:

- **Remaining `generic/quick` failures through FUSE.** The documented run
  passed 537 tests and failed 19. A later fix passed `generic/103`, leaving
  18 failures across the harness, FUSE and libfuse limitations, and I/O error
  handling. See [RESULTS.md](../../projects/schfs-linux/test/RESULTS.md).
  A native Linux module is a separate follow-up.
- **Compression, encryption and metadata redundancy**, all asked for on 2026-08-10 and none designed. Each is a
  format feature behind a feature bit, and each wants a decision first: the algorithm and where it runs (the kernel
  has zstd's decompressor only, and compressing in the kernel wants the contiguous allocator in §7); where keys come
  from; and where a second copy of a node is recorded, since a child pointer has room for one block number.
- **The next format change** brings its converter with it -- the version policy
  ([schfs.md](../architecture/schfs.md#format-version-and-what-a-bump-means)) refuses a format it does not know, and
  version 2 was the last time a format could be replaced rather than upgraded.

## 7. The kernel's own gaps

Not phases, and each one improves everything above it:

- **Per-CPU run queues** and work stealing, with a load balancer that is not worse than the lock it replaces.
- **A garbage collector for descriptors in flight.** An `AF_UNIX` socket passed over itself and never received leaks the pair;
  bounded at thirty-two, and nothing in the tree does it.
- **A contiguous multi-page allocator**, so `struct proc` and `struct socket` can come from somewhere other than fixed tables.

---

## Kept out of scope on purpose

- TrueType hinting and CFF/Type 2 outlines in the native rasterizer.
- DRM/KMS as a *kernel* subsystem; the GPU plan serves `/dev/dri` from a process.
