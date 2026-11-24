---
name: schos-next-order
description: After SchFS (2026-11-22) the owner set the order — kernel bugs first, then a text-mode installer (FreeBSD bsdinstall / old Linux / pre-Vista Windows setup style, no GUI)
metadata:
  type: project
---

Set by the owner on 2026-11-22, after SchFS was finished ([[schfs-finished]]):

1. **Kernel bugs first**: the SMP-only `rip 0x0` userspace crash ([[schos-smp-userspace-corruption]]),
   then roadmap §7 (user memory through copy functions only, per-CPU run queues, contiguous page allocator).
2. **Then the installer, CLI/text-mode only for now** — "like FreeBSD", a combination of Unix/BSD/old-Linux
   installers and the pre-Vista Windows (text-mode XP-era) setup. No GUI installer yet; this supersedes the
   roadmap's idea of the installer running inside the boot manager's GUI. `.sip` design is in
   `projects/schinst/README.md`.

**Why:** the owner wants the foundations solid before features, and a working install path before polish.
**How to apply:** don't start graphics/Wayland or GUI-installer work before these two are done unless asked.
The owner is impatient with long test waits — prefer short targeted runs and say how long a run will take.

**Installer: done 2026-11-23 (uncommitted)** — see [[schos-installer]]. Next in the owner's order: the remaining
roadmap §7 kernel items (per-CPU run queues, in-flight descriptor GC, contiguous multi-page allocator); `.sip`
still waits on the owner's answers to its open questions.
