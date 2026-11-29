# What happens next

[The Last Roadmap](last-roadmap.md) defines the November 2026 release scope.
[Implementation status](roadmap.md) tracks the current tree and the work needed
to reach it. Architecture pages describe the running system.

| Plan | Status |
|---|---|
| [The Last Roadmap](last-roadmap.md) | Release objectives for SchIFT, LKL, XPrism, SchWM, SchDE, SchFS, hardware, installation and stabilization. |
| [Implementation status](roadmap.md) | Working, partial and pending work by subsystem. |
| [GPU](gpu.md) | Linux's drivers in LKL, in a process: the PCI back end and Ethernet work; amdgpu is built and waits for the laptop; KMS remains. |
| [Swap paging](swap-paging.md) | Anonymous paging and resume with swapped data are exercised in QEMU. |
| [Wireless](wireless.md) | Hosted Wi-Fi and Bluetooth drivers, firmware and their Linux userland interfaces remain. |

## What used to be here, and is built

Plans leave this directory when their architecture replaces the design. Earlier plans have these counterparts.

| Was | Now |
|---|---|
| Descriptor passing, shared memory, sockets in the filesystem, dynamic linking, the event descriptors (`foundations.md`) | [kernel.md](../architecture/kernel.md), [networking.md](../architecture/networking.md), [syscalls.md](../architecture/syscalls.md) |
| `init.md` | [init.md](../architecture/init.md) |
| `hybrid.md` — drivers in processes, `/dev/pci`, a modeset API, the panic path, why USB stays | [devices.md](../architecture/devices.md) |
| `linux-drivers.md` — Linux drivers in a process | [linux-drivers.md](../architecture/linux-drivers.md) |
| `debugger.md` | [debugging.md](../architecture/debugging.md) |
| `alpine.md` — an apk-managed root | [packages.md](../architecture/packages.md) |
| `xorg.md` — the desktop | [desktop.md](../architecture/desktop.md) |
| The interactive crash screen (`roadmap.md` §4) | GMMOS, in [graphics.md](../architecture/graphics.md) |
| `bundles.md` and `nextstep.md` — bundles, the two filesystem faces, Files, apk applications, ELF over Mach-O | [bundles.md](../architecture/bundles.md) |
| `finch.md` — Finch for SchOS's own programs | [finch.md](../architecture/finch.md) |
| `1.0.md` — the live release criteria; its open checks are [roadmap.md](roadmap.md) §0 | [boot.md](../architecture/boot.md), [testing.md](../guides/testing.md) |

The default desktop runs XPrism with Window Maker. The release plan moves
to SchWM and SchDE and uses WX11 for Wayland applications. Sway remains
useful for exercising SchOS's simple DRM support.
