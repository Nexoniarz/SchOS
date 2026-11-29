# SchOS documentation

Four kinds of document, kept in four directories, because they answer four
different questions and go stale at four different rates.

| | | |
|---|---|---|
| **[architecture/](architecture/)** | *What SchOS is* | Present tense. Describes what is built and working. |
| **[plan/](plan/)** | *What SchOS will be* | Open work and the designs not yet built. |
| **[guides/](guides/)** | *How to work on it* | Imperative. Build it, test it, add to it. |
| **[history/](history/)** | *Why it is the way it is* | Past tense. Bugs whose cause is not visible from the fix. |

Plus two that belong to no category and apply to everything:
**[licensing.md](licensing.md)** — read it before copying anyone else's code in —
and **[branding/](branding/)**, which holds the marks and the rules for using
them.

---

## Keeping docs current

Describe implemented behavior in architecture, including its limits and how to
verify it. Link completed plans to that description. Keep design decisions
in plans and incident write-ups in history.

## Start here

**New to the tree** → [architecture/README.md](architecture/README.md), the
system layer by layer, then [guides/layout.md](guides/layout.md) for where the
files are.

**Trying to build it** → [guides/building.md](guides/building.md).

**Checking progress** → [implementation status](plan/roadmap.md) and [The Last Roadmap](plan/last-roadmap.md).

**Something is broken and it feels familiar** → [history/](history/). There is a
good chance it is in there.

---

## architecture/ — what SchOS is

| | |
|---|---|
| [README](architecture/README.md) | The system, layer by layer. Read first. |
| [bundles.md](architecture/bundles.md) | Application bundles and the domains: `/System`, `/Applications`, `/Users`, the bundle layout, `Info.plist`, and `open`. |
| [boot.md](architecture/boot.md) | Firmware to the first userspace process, and where the loader puts the kernel. |
| [kernel.md](architecture/kernel.md) | SchIFT: memory, processes and threads, traps, signals, SMP. |
| [scheduler.md](architecture/scheduler.md) | Fair share by virtual runtime, slices, and `nice`. |
| [syscalls.md](architecture/syscalls.md) | The call table, and the Linux personality that lets real software run. |
| [filesystem.md](architecture/filesystem.md) | The VFS, buffer and page caches, procfs, sysfs, devtmpfs and mounts. |
| [schfs.md](architecture/schfs.md) | SchFS: the copy-on-write root filesystem. |
| [schfs-format.md](architecture/schfs-format.md) | The SchFS on-disk format, version 2, specified for a second implementation. |
| [scff.md](architecture/scff.md) | SCFF: the compressed image the live root ships as. |
| [sip.md](architecture/sip.md) | `.sip`: the SchOS Installation Package, and how Setup applies it. |
| [fat.md](architecture/fat.md) | FAT12/16/32 with long names: USB sticks, SD cards, the ESP. |
| [devices.md](architecture/devices.md) | The device model, driver binding, the class vtables, and drivers that live in a process. |
| [linux-drivers.md](architecture/linux-drivers.md) | Running Linux's drivers: a `.ko` in a process, reaching hardware through `/dev/pci`. |
| [udev.md](architecture/udev.md) | Device discovery, hot-plug, libinput and seats. |
| [users.md](architecture/users.md) | Logins, groups and device permissions. |
| [usb.md](architecture/usb.md) | xHCI, the USB core, and the class drivers. |
| [graphics.md](architecture/graphics.md) | Framebuffer, `/dev/fb0`, text rendering, the console, PSOGM and GMMOS. |
| [terminals.md](architecture/terminals.md) | The twelve virtual terminals, ptys, and handing one to a display server. |
| [power.md](architecture/power.md) | Shutdown, sleep (s2idle), the power keys and the lid, powerd and logind.conf. |
| [audio.md](architecture/audio.md) | `/dev/dsp`, AudioEngine, AC'97, Intel HDA and ALSA over OSS. |
| [networking.md](architecture/networking.md) | NIC drivers, lwIP, sockets — Unix, INET and netlink. |
| [init.md](architecture/init.md) | `schinit`, PID 1 as a role, and the job manifests. |
| [packages.md](architecture/packages.md) | The apk root: Alpine's packages, and SchOS as one of them. |
| [desktop.md](architecture/desktop.md) | XPrism on the framebuffer with Window Maker. |
| [finch.md](architecture/finch.md) | Building and shipping Finch userland programs. |
| [debugging.md](architecture/debugging.md) | Symbols, a log that outlives the kernel, and asking the kernel a question. |

## plan/ — future work

| | |
|---|---|
| [README](plan/README.md) | Status of the major plans. |
| [last-roadmap.md](plan/last-roadmap.md) | November 2026 release scope and completion criteria. |
| [roadmap.md](plan/roadmap.md) | Implementation status and remaining engineering work. |
| [gpu.md](plan/gpu.md) | Linux's `amdgpu` in LKL, and `/dev/dri` served by a process. |

## guides/ — how to work on it

| | |
|---|---|
| [building.md](guides/building.md) | Prerequisites and the build, per host. |
| [testing.md](guides/testing.md) | The harnesses, and what each one actually proves. |
| [layout.md](guides/layout.md) | Repository map, and how to add a program or a port. |
| [adding-a-driver.md](guides/adding-a-driver.md) | Writing one, binding it, publishing its class vtable. |
| [installing.md](guides/installing.md) | Installing SchOS from the live ISO onto a disk: the screens, `--auto`, what is copied. |
| [hardware-report.md](guides/hardware-report.md) | `hwreport`: describing a machine onto a USB stick, for whoever fixes it. |

## branding/ — the marks

| | |
|---|---|
| [README](branding/README.md) | Block S, the one mark: what it is for, the colour rule, why an icon and a mascot were removed, and why a raster is committed next to its SVG. |

The [website guide](Website/README.md) covers the static site and documentation reader.
[Icyus](icyus/README.md) documents the design system used by both, including its
[guidelines](icyus/GUIDELINES.md) and [component reference](icyus/REFERENCE.md).

## history/ — why it is the way it is

| | |
|---|---|
| [README](history/README.md) | What belongs in here and what does not. |
| [kernel.md](history/kernel.md) | Bugs whose cause was nowhere near their symptom. |
| [schfs.md](history/schfs.md) | The filesystem's own, from the same period as its design. |
| [moving-to-linux.md](history/moving-to-linux.md) | The Windows-to-Fedora move, kept for the parts that recur. |

---

## Writing one of these

Four conventions, all of them observable in the existing files:

**State the cost.** Every design choice gave something up. A document that does
not say what is a document that will be argued with later by somebody who only
sees the downside.

**Prefer the measured number to the remembered one.** "500 of 3565 files carry
the advertising clause" is worth more than "some do", and it was worth the
minute it took to count.

**Write down the bug that shaped it.** Half the non-obvious code in this tree is
non-obvious because something failed once. If a design is strange, the strangeness
is load-bearing and the reader deserves to know why before changing it.

**No dates in headings.** A date in a heading turns a description into a
changelog, and the description is the thing with a long life. Dates belong in
`history/`, where they mean something.
