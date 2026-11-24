---
name: schos-ldls-gpu
description: 2026-11-23 Linux virtio-gpu+DRM runs under LDLS in QEMU (colour bars on screen); how to run it, the traps found, what is next (/dev/dri)
metadata:
  type: project
---

**Milestone 2026-11-23 (uncommitted):** Debian 6.12's unmodified drm.ko, drm_kms_helper,
drm_shmem_helper, virtio_dma_buf, virtio-gpu.ko load under ldlsd in QEMU, probe, register minor 0
and fbdev, set a mode and draw colour bars on the virtio-gpu output. Run: `make iso` then
`make ldls-gpu-run` (tools/python/ldls_gpu_run.py: FAT disk with ldlsd + set, `-vga std` +
`virtio-gpu-pci,id=vgpu`, QMP screendump → build/ldls-gpu/virtio-gpu.ppm). Set staged at
build/ldls/gpu/6.12.96+deb13-amd64-virtio_gpu. ldlsd flags: `--hz 250` (Debian), `--fb-selftest`, `--trace`.

New files: ldls/kpi/virtio.c (transport), lib.c (rbtree/idr/xarray/sort/strings/uaccess/slab/locks/
timers/shmem GEM pool/fbdev), fence.c (dma-fence/resv/ww_mutex). Tools: tools/python/ldls_where.py
(fault addr → module function, replays ko_plan layout). BTF prototypes: bpftool via
`nix-shell -p bpftools`, dump `btf dump file BTF format c`.

Traps worth remembering:
- Debian 6.12 modules read the canary as `%gs:0x28` (no reloc): ko_defuse_gs_fixed().
- `pv_ops` slot irq.save_fl is called; others ret.
- virtio-gpu uses sg_phys() unless VIRTIO_F_ACCESS_PLATFORM → LDLS page ptr = VA, device read wrong
  memory. Transport sets bit 33 in vdev->features for the driver only.
- DRM device is vdev->dev.parent (the pci_dev); `dev->bus == &pci_bus_type` is an address compare.
- xa_alloc(NULL) reservations must read back NULL; ww_mutex must return -EALREADY for same ctx.
- fbdev mode is applied by fb_set_par (fbcon does it); without it nothing is on screen.
- WARN = ud2 → ldlsd SIGILL handler steps over; needs kernel rt_sigreturn honouring ucontext
  (done) and SA_RESTORER for native processes (done; driver thread stacks are NX).
- KPI spinlocks now set the lock byte (bounded 100 ms wait); e1000 regression-tested OK.
Next: /dev/dri ioctl forwarding + mmap (gpu.md step 3), then amdgpu. See [[schos-team-split]].
