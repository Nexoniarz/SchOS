# The GPU, through Linux's own driver

The laptop this is for (ASUS TUF A15 FA507NU) has a Radeon 680M in the CPU and
an RTX 4050 beside it. SchOS draws everything with the CPU on an EFI
framebuffer. Rendering a browser page that way keeps every core busy, and the
machine runs hot doing it.

Writing a Radeon driver is not on the table: amdgpu is around four million lines
before its register headers. The plan is to **run Linux's amdgpu unmodified**,
with its firmware, in a process under LDLS ([../architecture/ldls.md](../architecture/ldls.md)),
and to give Mesa the `/dev/dri` it expects. Licensing is not an obstacle:
SchOS is GPL-2.0-or-later, and the user has said that Linux code and firmware
blobs may be shipped. That supersedes LDLS's rule 1.

## Current status

The live image has Mesa OpenGL 4.6 through llvmpipe and Vulkan through
lavapipe, verified in Xorg with `glxinfo -B` and `vkcube`. These render on the
CPU. The separate QEMU VirGL experiment rendered OpenGL 4.3 through QEMU's
host GPU and presented frames under X11.

LDLS runs Linux drivers on native threads, with kthreads, completions, wait
queues, spinlocks and threaded MSI interrupts. The threaded path has carried
Intel e1000 traffic in QEMU, and Linux's r8169 finds the laptop's PHY. Debian
6.12 AMD, Nouveau and virtio DRM module stacks load, relocate and report their
unresolved imports under `ldlsd --check`, which stops before module
initialization. Running one needs the DRM core and the buffer, lock and timer
pieces [measured below](#where-ldls-stands-measured), then `/dev/dri` nodes.

### 2026-11-23: the first DRM driver runs

Linux's own `virtio-gpu` stack -- `drm.ko`, `drm_kms_helper`, `drm_shmem_helper`,
`virtio_dma_buf` and `virtio-gpu.ko`, Debian 6.12, unmodified -- loads under LDLS
in QEMU, probes the virtio-gpu, registers DRM minor 0 and its fbdev emulation
(`fb0: virtio_gpudrmfb`), sets a mode and puts pixels on the device's own
output. `make ldls-gpu-run` does it end to end and screendumps the virtio-gpu.
What it took, all general LDLS work that amdgpu and nouveau stand on too:

- **The virtio transport** (`ldls/kpi/virtio.c`): the virtio-PCI capabilities,
  feature negotiation, `virtio_config_ops`, split virtqueues in the DMA arena with
  bounce buffers for kmalloc'd commands, interrupts polled. It presents
  `VIRTIO_F_ACCESS_PLATFORM` to the driver so every address goes through the DMA
  API -- without it virtio-gpu computes "physical" addresses from `struct page`,
  which in LDLS is a virtual address, and the device read the wrong memory.
- **The DRM core's ground** (`ldls/kpi/lib.c`, `ldls/kpi/fence.c`): red-black
  trees (augmented, for `drm_mm`), idr/ida/xarray, sorting, user copies, slab
  caches, rw locks and semaphores, timers, pseudo-fs inodes, shmem GEM memory from
  the DMA arena with a real `struct page` window, scatterlists and page
  iterators, dma-fence, dma-resv, `ww_mutex` (with `-EALREADY`), the fbdev core.
- **Loader**: older kernels' fixed `%gs:0x28` stack-guard loads are defused,
  `pv_ops` is filled, and `ldlsd --hz` makes jiffies count at the modules' HZ
  (Debian 250).
- **WARN_ON** is `ud2`; ldlsd catches SIGILL, reports `module: function+off`
  and steps over it, as Linux does. The kernel's `rt_sigreturn` now takes the
  registers back from the handler's ucontext, which that needs.
- **Spinlocks hold their lock word**, so `assert_spin_locked()` is true.

Not yet: `/dev/dri` (ioctl forwarding and mmap), dma-buf and sync files, and
fbcon on the result. Those are step 3 below; the virtio-gpu is the test bed.

## Why LDLS and not an in-kernel linuxkpi

FreeBSD's drm-kmod compiles Linux's DRM source into kernel modules against a
shim (linuxkpi). SchOS has already chosen the other route, and for good reasons
([devices.md](../architecture/devices.md)): GPU drivers live outside the kernel, a crashed driver
falls back to the framebuffer instead of taking the machine down, and LDLS
loads unmodified `.ko` files against the running kernel's BTF instead of
needing a source port per Linux release. vgpud already drives a GPU from a
process, and LDLS already runs 8139too and e1000 that way.

## Where LDLS stands, measured

Measured on 2026-11-21 against Linux 6.18.63 (the build host's modules), by
taking each driver's dependency closure with `modprobe --show-depends`,
collecting what the closure imports and does not define itself, and checking
each name against LDLS's symbol tables (`ldls/kpi/*.c`, 276 names):

| Driver | Modules in the closure | Imports from the core kernel | LDLS has | Missing |
|---|---|---|---|---|
| e1000e | 3 | 280 | 125 | 155 |
| r8169 | 12 | 330 | 159 | 171 |
| nouveau | 14 | 907 | 154 | 753 |
| amdgpu | 15 | 1,168 | 151 | 1,017 |
| xe | 16 | 1,210 | 158 | 1,052 |
| i915 | 9 | 1,219 | 150 | 1,069 |

"Missing" is not a hard wall: an unresolved name gets a logging stub that
returns 0 (`ldls/stub.h`), which is how r8169 and e1000 run with 150-odd names
unanswered. A GPU driver cannot get past its missing names that way, because
most of them are the subsystems it is built on. amdgpu's 1,017, by area:

| Area | Missing |
|---|---|
| DRM core (`drm_*`): ioctls, GEM, KMS, atomic, scheduler helpers | 308 |
| memory and DMA: pages, `vmap`, shmem, DMA mapping, MMU notifiers | 46 |
| dma-fence, dma-buf, dma-resv | 45 |
| PCI | 41 |
| ACPI (`acpi_*`) | 40 |
| time: `timer_list`, `hrtimer` | 20 |
| i2c, backlight, HDMI/CEC | 15 |
| locks: `ww_mutex`, rwsems, `spin_trylock` | 13 |
| everything else: workqueue variants, idr/xarray, seq_file, debugfs, sysfs... | 487 |

nouveau's 753 has the same shape, 258 of them DRM core. **No GPU driver is
close to running under LDLS today.** The DRM core is the largest single piece,
and it is shared: providing it moves amdgpu, nouveau, i915 and xe at once.
`nvidia-open` (out of tree, not in the measured set) stands on the same DRM
core through `nvidia-drm`, plus its own resource manager and GSP firmware.

NixOS builds `drm.ko` and `drm_kms_helper.ko` into its kernel, which is why
`drm_*` counts as core kernel here; LDLS has to supply it either way (step 0).

## What LDLS has, and what it must grow

**Has:** native worker threads for deferred work and Linux kthreads, each with
its own Linux task object; wait queues, completions and mutexes; spinlocks
(every `_raw_spin_*` variant but `trylock`); threaded interrupt handlers; MSI
vectors through `pci_alloc_irq_vectors`; `delayed_work` deadlines;
`request_firmware`; coherent DMA allocation. Driver code still runs one
callback at a time, under a gate that a blocked callback releases.

**Must grow**, in the order the measurement says matters:

1. **The DRM core**: GEM objects and handles, the ioctl table, KMS and atomic
   modesetting, and the helpers TTM and the GPU scheduler call. Loading
   Linux's own `drm.ko` and helpers as modules (a kernel built with `DRM=m`,
   step 0) matches how LDLS treats every other driver.
2. **dma-fence, dma-buf, dma-resv**: what buffers shared between the GPU, the
   display and other processes are made of.
3. **Locks**: `ww_mutex` (TTM and dma-resv lock several buffers with
   wound/wait semantics), rwsems, `spin_trylock`.
4. **Timers**: `timer_list` and `hrtimer` beside `delayed_work`.
5. **Concurrency**: workqueues and interrupt handlers running at the same time
   once per-CPU state is per-thread. The single gate is what keeps today's
   drivers safe, and what a GPU's interrupt load will outgrow.
6. **Memory with physical addresses.** TTM allocates system pages for GTT and
   maps them for the GPU. Without an IOMMU, DMA address equals physical
   address, so the `PCIIOC_DMA` arena has to grow to hundreds of megabytes,
   with `struct page` (vmemmap) coverage for all of it.
7. **ACPI.** On an APU the VBIOS comes from the VFCT table and amdgpu calls
   ATIF/ATCS; nouveau and i915 use `_DSM` and the backlight methods. A small
   `/dev/acpi` (read a table, evaluate a method through uACPI) covers them.

Each of these is general LDLS work, not one driver's.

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

0. **One module set.** Use a Linux build with `DRM=m`, `DRM_AMDGPU=m` and BTF.
   `make ldls-stage-gpu` stages the module dependencies in order alongside the
   kernel's raw BTF. It accepts `LDLS_LINUX_ROOT`, `LDLS_LINUX_RELEASE`,
   `LDLS_LINUX_BTF` and `LDLS_GPU` for an offline kernel tree.
   From the staged directory on SchOS, run
   `ldlsd --check "$(cat modules.list)" btf` to inspect imports and relocations
   without running module initialization.
1. **The pieces under every GPU driver.** The worker and kthread primitives
   are in place. Load the DRM core and dma-buf as Linux modules, then add
   `ww_mutex`, rwsems, timers and ACPI until a closure's missing list holds
   only names a stub may answer. Repeat the measurement after each.
2. **amdgpu probes.** The driver process loads firmware, brings up the IP
   blocks and takes the display from the EFI framebuffer. The kernel console
   must hand over the screen and get it back if the process dies. Done when
   `dmesg` shows amdgpu's "SMU is initialized" and the panel stays lit.
3. **KMS.** `/dev/dri/card0` with ioctl forwarding and the mmap path. Done
   when `modetest` (Alpine `libdrm-tests`) sets a mode and draws a frame.
4. **Rendering.** `renderD128`, GEM mmap, dma-buf, syncobj. Done when
   `eglinfo` names radeonsi and `glmark2-es2-drm` and `vkcube` (RADV) run.
5. **The desktop.** Xorg's modesetting driver with glamor, then Epiphany with
   GL compositing. Done when the fans stay quiet while a page scrolls.

## The RTX 4050

Later, and in two parts:

- **Powered off, now.** Without a driver the dGPU sits in D0 and draws power.
  Putting it in D3cold through its ACPI power resources (`_PR3` / `_OFF`) is
  a few dozen lines in the kernel and helps the heat and the battery today.
- **Driven, after amdgpu.** nouveau with GSP firmware (Ada needs it), or
  NVIDIA's own `nvidia-open` modules, which run the same GSP firmware and
  present themselves through `nvidia-drm`. Either goes through the same LDLS
  and `/dev/dri` machinery, for PRIME render offload; both need the DRM core
  first.

## Not GPU, but also why the laptop runs hot

Until now, idle CPUs halted at C1 and never reached the deep states listed in
ACPI `_CST`. That kept every core powered at an idle shell prompt. It is fixed
alongside this plan: the scheduler's idle path now enters `_CST`'s C2 (CC6 on
Zen). P-state control (AMD CPPC) is still missing, so the cores run at the
firmware's default clock under load.
