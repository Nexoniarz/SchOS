# The GPU, through Linux's own driver

The laptop this is for (ASUS TUF A15 FA507NU) has a Radeon 680M in the CPU and
an RTX 4050 beside it. SchOS draws everything with the CPU on an EFI
framebuffer. Rendering a browser page that way keeps every core busy, and the
machine runs hot doing it.

Writing a Radeon driver is not on the table: amdgpu is around four million lines
before its register headers. The plan is to **run Linux's amdgpu unmodified**,
with its firmware, in a process, built into LKL
([../architecture/linux-drivers.md](../architecture/linux-drivers.md)), and to give
Mesa the `/dev/dri` it expects. Licensing is not an obstacle: SchOS is
GPL-2.0-or-later, and the user has said that Linux code and firmware blobs may
be shipped.

## LKL: Linux's drivers built from source

SchOS runs Linux's drivers inside [LKL](https://github.com/lkl/linux), built
from source. Loading a distribution's compiled `.ko` files instead was tried
until 2026-11 and abandoned: every kernel function a module imports has to be
written again (amdgpu left 683 missing), and every structure layout compiled
into it has to match exactly.

Projects that run amdgpu outside Linux build it from source against a
compatibility layer: FreeBSD's LinuxKPI with drm-kmod, NetBSD's drm2, and
Genode's lx_emul. SchOS takes the variant with the least to maintain,
[LKL](https://github.com/lkl/linux). LKL is Linux itself built as a library
that runs inside a process. The driver API is then Linux's own, and SchOS
maintains only the host side.

| Step | State |
|---|---|
| 1. LKL (Linux 6.12) builds for SchOS and boots in a process | done. `make -C ports/lkl` builds it; all 35 of LKL's boot tests pass on SchOS. This needed POSIX timers (`timer_create` and related calls) and a real `rt_sigtimedwait` in the kernel. |
| 2. A SchOS PCI back end for LKL over `/dev/pci`, modelled on LKL's `vfio_pci.c`; config-space writes in `/dev/pci` | done. `ports/lkl/host/schos_pci.c`; `make lkl-pci-check` has Linux's e1000e bring up QEMU's e1000e and answer pings. |
| 3. amdgpu built into LKL, run by a probe tool on the TUF A15 | built; waiting for its first run on the laptop. LKL runs in MMU mode (RAM at 256 GB) with DRM, amdgpu and DC; patches 0003–0006 give it kernel FPU use, a settable memory base, a TTM fix, host firmware and the PCI alias table. Linux reads firmware from SchOS's `/lib/firmware` on demand (patch 0006; `apk add linux-firmware-amdgpu`, or the stick's `firmware/` with `-F`), and the VBIOS comes from ACPI VFCT as an emulated expansion ROM (`-V`). `make gpu-bundle` stages `lkl-pci`, `gpu-probe` and the `yellow_carp` firmware for a USB stick. |
| 4. The old compiled-module loader removed, with its daemon, kernel window, boot job, sleep hook, tests and docs | done, 2026-11-29. The native RTL8168 driver is back on. |
| 5. KMS from LKL to the SchOS screen and XPrism | |
| 6. Linux's network drivers (the laptop's RTL8125B), Wi-Fi and Bluetooth in LKL | Ethernet done: the `lkl-drivers` job starts one Linux for every card SchOS has no driver for, 64 MB plus 16 MB a card, each card a SchOS interface (`make lkl-auto-check`). r8169 covers the RTL8125B once `schdrv add r8169` has downloaded its firmware. Wi-Fi and Bluetooth: next. See [linux-drivers.md](../architecture/linux-drivers.md#installing-a-driver). |

## Current status

The live image has Mesa OpenGL 4.6 through llvmpipe and Vulkan through
lavapipe, verified in Xorg with `glxinfo -B` and `vkcube`. These render on the
CPU. The separate QEMU VirGL experiment rendered OpenGL 4.3 through QEMU's
host GPU and presented frames under X11.

No GPU driver runs on real hardware yet. amdgpu is built into LKL and waits
for its first run on the laptop (step 3).

## The new kernel piece: `/dev/dri` served by a process

Mesa and Xorg open `/dev/dri/card0` and `/dev/dri/renderD128`, then use
`ioctl`, `mmap` and `poll`, and pass buffers to each other as dma-buf file
descriptors. The kernel has to forward each of those to the driver process:

- **open, ioctl, poll, close** go to the server process with the client's
  identity attached, the same pattern `/dev/netdev` uses for NICs, extended to
  ioctls with their argument buffers.
- **mmap** is the part the kernel must do itself. The server replies with
  physical ranges (VRAM through the BAR, or GTT pages from the arena), and the
  kernel maps those into the client's address space.
- **dma-buf** becomes a kernel file object naming a buffer the server owns.
  `SCM_RIGHTS` passes it between processes (already built; see
  [networking.md](../architecture/networking.md#descriptor-passing)), and X's DRI3 needs exactly that.
- **sysfs**: `/sys/class/drm/card0`, `/sys/dev/char/226:*`, and the
  vendor/device files that libdrm and Mesa read to pick a driver.

## Order

Each step ends with something you can run.

1. **LKL with PCI.** A SchOS host back end for LKL's PCI layer, modelled on
   `tools/lkl/lib/vfio_pci.c`: config space, BARs and interrupts through
   `/dev/pci`, DMA from its arena. Done when LKL's own `lspci`-style walk lists
   a QEMU device and a Linux driver built into LKL (e1000) probes it.
2. **amdgpu probes.** amdgpu and its firmware built into LKL, run from a probe
   tool on the laptop. The driver brings up the IP blocks and takes the display
   from the EFI framebuffer (`PCIIOC_CLAIM_BOOT_DISPLAY`); the console must get
   the screen back if the process dies. Done when the log shows amdgpu's "SMU
   is initialized" and the panel stays lit.
3. **KMS.** `/dev/dri/card0` with ioctl forwarding and the mmap path. Done
   when `modetest` (Alpine `libdrm-tests`) sets a mode and draws a frame.
4. **Rendering.** `renderD128`, GEM mmap, dma-buf, syncobj. Done when
   `eglinfo` names radeonsi and `glmark2-es2-drm` and `vkcube` (RADV) run.
5. **The desktop.** XPrism's modesetting path with glamor, then Epiphany with
   GL compositing. Done when the fans stay quiet while a page scrolls.

## Hybrid graphics on the TUF

The Radeon 680M is integrated and shares system RAM. The RTX 4050 is a
discrete PCIe adapter with its own VRAM. Determine the panel and external
connector routing on the board before choosing display or render roles.
On a muxless configuration, the GPU wired to the panel scans out the
frames. A second GPU can render into an exportable buffer, with PRIME
dma-buf and fences carrying the buffer and its completion to the display
GPU. A hardware MUX may change that routing.

Bring up the Radeon by itself first. Then validate Nouveau with GSP firmware
and Mesa NVK on the RTX. The NVIDIA open module stack is a later option for
features that need NVIDIA userspace. Use separate DRM devices for each GPU.
Test the shared-buffer path across them before enabling runtime D3cold on
the idle dGPU through its platform power resources. After graphics, the
next drivers for LKL are [Wi-Fi and Bluetooth](wireless.md).

## Not GPU, but also why the laptop runs hot

Until now, idle CPUs halted at C1 and never reached the deep states listed in
ACPI `_CST`. That kept every core powered at an idle shell prompt. It is fixed
alongside this plan: the scheduler's idle path now enters `_CST`'s C2 (CC6 on
Zen). P-state control (AMD CPPC) is still missing, so the cores run at the
firmware's default clock under load.
