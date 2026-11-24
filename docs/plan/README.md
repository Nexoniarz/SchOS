# What happens next

[The roadmap](roadmap.md) is the one list of open work, hardware checks first.
[gpu.md](gpu.md) is the one design too large for a roadmap line. Architecture
pages describe the running system.

| Plan | Status |
|---|---|
| [Roadmap](roadmap.md) | Hardware checks, storage, graphics, networking, laptop hardware, applications and the kernel's own gaps. |
| [GPU](gpu.md) | Threaded LDLS and module inspection work. Native DRM/KMS, Mesa hardware rendering and DMA isolation remain. |

## What used to be here, and is built

Plans leave this directory when their architecture replaces the design. Earlier plans have these counterparts.

| Was | Now |
|---|---|
| Descriptor passing, shared memory, sockets in the filesystem, dynamic linking, the event descriptors (`foundations.md`) | [kernel.md](../architecture/kernel.md), [networking.md](../architecture/networking.md), [syscalls.md](../architecture/syscalls.md) |
| `init.md` | [init.md](../architecture/init.md) |
| `hybrid.md` — drivers in processes, `/dev/pci`, a modeset API, the panic path, why USB stays | [devices.md](../architecture/devices.md) |
| `ldls.md` — Linux drivers in a process | [ldls.md](../architecture/ldls.md) |
| `debugger.md` | [debugging.md](../architecture/debugging.md) |
| `alpine.md` — an apk-managed root | [packages.md](../architecture/packages.md) |
| `xorg.md` — the desktop | [desktop.md](../architecture/desktop.md) |
| The interactive crash screen (`roadmap.md` §4) | GMMOS, in [graphics.md](../architecture/graphics.md) |
| `bundles.md` and `nextstep.md` — bundles, the two filesystem faces, Files, apk applications, ELF over Mach-O | [bundles.md](../architecture/bundles.md) |
| `finch.md` — Finch for SchOS's own programs | [finch.md](../architecture/finch.md) |
| `1.0.md` — the live release criteria; its open checks are [roadmap.md](roadmap.md) §0 | [boot.md](../architecture/boot.md), [testing.md](../guides/testing.md) |

And one that was **decided against, then reopened**: `wayland.md`. Wayland needs DRM/KMS, libinput, udev and libseat, and
DRM/KMS alone is a kernel graphics subsystem, so the desktop became X. udev, libinput and libseat have since been built, and
the road to a compositor is [roadmap.md](roadmap.md) §5; DRM is still the missing piece. The reasoning moved to [desktop.md](../architecture/desktop.md).
SchOS uses other people's window manager and desktop — Window Maker now; XLibre, Xorg or a Wayland compositor later — and
puts its work into what they need underneath (udev, DRM).
