# Roadmap

Everything that is still open, in one place. What is built is described in
[../architecture/](../architecture/README.md); a line leaves this file when
the work is done and its architecture page says so.

## 0. Checks on real hardware

The live system boots from USB, mounts SchFS, logs in, starts X with Window
Maker and fetches over HTTPS. Each piece has been seen working, most of it in
QEMU/OVMF; what is left is re-running it on the machines it is for.

- **A fresh end-to-end run** of the current USB image on the AMD B550 desktop,
  the ASUS TUF A15 and the Ivy Bridge HP all-in-one: firmware mode selection,
  the early console, USB input and the touchpad ([boot.md](../architecture/boot.md),
  [usb.md](../architecture/usb.md)). [The hardware guide](../guides/hardware-report.md)
  says how to capture a failure.
- **Linux's `r8169` on the laptop.** It finds the PHY; sustained traffic is
  unverified ([networking.md](../architecture/networking.md)).
- **Hibernation on the laptop**, by the checklist in
  [power.md](../architecture/power.md#on-real-hardware): QEMU covers every
  driver SchOS has, real firmware and real disks are what is left.
- **Automated checks of X's output** in the test harness, beside the serial
  tests ([testing.md](../guides/testing.md)).
- **A tagged release** after v0.1.0.

## 1. Storage and the boot path

A USB disk, a SATA disk, an NVMe SSD and their partitions boot, and the root is chosen at boot from
what is present ([boot.md](../architecture/boot.md)).

- **Interrupt-driven, queued I/O for AHCI and NVMe.** Both poll for completion, one command at a time
  per disk: enough to boot and run, not to be fast.
- **An EHCI driver** for USB controllers whose ports cannot be routed to xHCI.

## 2. Graphics

- **A `/dev/dri` device with mode setting**, so a real panel's resolution stops being whatever the
  loader's menu chose and Mesa has something to open. This is the GPU plan, [gpu.md](gpu.md).
- **Presentation and synchronization** for accelerated scanout, including
  buffer exchange and vblank events.
- **Text layout** in the native toolkit, including advance widths and kerning.
- **Physical display validation** on machines with multiple GPUs and unusual
  GOP modes, including the NVIDIA laptop. The loader currently chooses the
  framebuffer used by the console and Xorg.

## 3. Networking

- **Wi-Fi.** The laptop has no other way to be wireless. The route is the same as for the NIC: a Linux
  driver (`iwlwifi`, `mt76`…) through LDLS, which needs `nl80211`, a firmware loader that exists, and a
  supplicant (`wpa_supplicant` is an Alpine package).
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

## 5. The desktop, and the road to Wayland

The current desktop is [Xorg with Window Maker](../architecture/desktop.md).
The Wayland plan uses an existing compositor. eudev, libinput and libseat
are present. Xorg is configured with persistent kernel evdev nodes and Mesa's
software renderers.

0. **Done (2026-11-23):** the simple-framebuffer DRM device,
   [`/dev/dri/card0`](../architecture/drm.md). sway with foot runs on it, with
   pixman rendering; `make kms-check` tests it.
1. Complete DRM KMS and render-node support for [GPU drivers](gpu.md)
   (Linux's virtio-gpu already probes and draws under LDLS), served as
   `/dev/dri` nodes by the driver process.
2. Implement the remaining graphics ABI for dma-buf, sync files and the
   relevant ioctls and events.
3. Test a packaged compositor and its input, display and suspend behavior.
   The [udev coverage notes](../architecture/udev.md#what-is-not-there)
   also track missing block-device discovery.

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
- [x] The apply path: `mkschfs --sip`, which Setup runs; installing from the package is the default

`.sip` is modelled on WIM, and the thing worth copying from WIM is that it is **file-based, not block-based**: one
file holds a whole filesystem, applies to a partition of any size, and several images can share their common files.

The three questions that were open are decided in [sip.md](../architecture/sip.md#decisions): zstd per file, several
images per package in the format, no direct mount in version 1. Still open:

- [ ] A graphical installer.
- [ ] Carrying the package outside the live kernel, on media the kernel can read, so it does not double the live image
      (sip.md, "The live ISO").

Its GUI is the boot manager's (5b) — the installation environment starts in it — or an X client.

## 5c. Socket activation

launchd's reason for existing, and the half of `schinit` that was never built: a job names a socket, `schinit` creates
it at boot, and the job starts on the first connection, receiving the listening socket. Nothing waits for services
to come up, and a service nobody uses never starts.

What it takes, in SchOS's shape:

- `schinitd` creates and binds the socket from the job's `[Socket name]` section (`Path`, and later `Port` for TCP)
  and adds it to the `poll` it already runs on PID 1's control socket.
- On the first readable event it asks PID 1 to start the job, sending the listening descriptor over the control
  socket with `SCM_RIGHTS`, which works today; PID 1 places it at fd 3 in the child.
- The job learns of it the way systemd's convention says, which programs already support: `LISTEN_FDS=1`,
  `LISTEN_PID=<pid>`, and `LISTEN_FDNAMES=<name>`.
- While the job runs, `schinitd` stops watching the socket; when it exits, it watches again.

The first user would be a SchOS service of its own -- `lsregister`'s registry ([bundles.md](../architecture/bundles.md)) is a
natural one.

## 6. SchFS beyond SchOS

The format is settled (version 2, [schfs-format.md](../architecture/schfs-format.md)) and lives in `lib/schfs/`,
compiled alike into SchOS's kernel, the host tools and the Linux driver. Snapshots are taken and dropped on a mounted
volume, scrub re-reads a mounted volume against its checksums, `schfs_fsck --repair` mends an unmounted one, and a
fuzzer feeds damaged images to the mount ([schfs.md](../architecture/schfs.md)). On Linux, FUSE carries birth times
(libfuse 3.18), `O_TMPFILE`, reflink through `copy_file_range` and `SEEK_DATA`/`SEEK_HOLE`.

What is left:

- **xfstests' `generic/quick` group through FUSE**, which has never run: its mounts fail before the first test
  ([RESULTS.md](../../projects/schfs-linux/test/RESULTS.md) says why and what to try next). Semantics, `fsx`,
  `fsstress` and the checker afterwards all pass. Then
  after it a Linux kernel module -- a technical project, SchOS being GPL-2.0-or-later ([../licensing.md](../licensing.md)).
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
- **Paging to swap** when memory runs low. Swap areas exist and hibernation uses them; anonymous memory is never
  written out. The design, and why it needs page pinning first: [swap-paging.md](swap-paging.md).

---

## Kept out of scope on purpose

- TrueType hinting and CFF/Type 2 outlines in the native rasterizer.
- DRM/KMS as a *kernel* subsystem; the GPU plan serves `/dev/dri` from a process.
