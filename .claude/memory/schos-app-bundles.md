---
name: schos-app-bundles
description: Owner wants macOS/GNUstep-style .app bundles and a NeXT layout (/System, /Applications, /Library, /Users) beside a full FHS; decisions made 2026-11-16
metadata:
  type: project
---

On 2026-11-16 the owner asked for .app bundles "from macOS/GNUstep" ("I just love how .app works on macOS")
and a filesystem that mixes Unix FHS with the macOS/NeXT layout. Specified in docs/architecture/bundles.md, to start
after the current work is committed and the open signal-mask bug is fixed.

Decided by the owner: macOS `Contents/` layout (GNUstep flat bundles also read), program in `Contents/MacOS/`,
XML Info.plist (OpenStep text also read), homes at `/Users/<name>` with `/home` a link to it.

**Why:** SchOS goes the NeXTSTEP/BSD/Linux way, and Window Maker already speaks GNUstep .app.

**How to apply:**
- The FHS stays complete: the root is an apk root and Alpine packages need it. The NeXT dirs are added beside it,
  and GUI tools hide the Unix half.
- Lookups search domains user -> local (/) -> system (/System), NeXT's order.
- No bundle knowledge in the kernel: `open`, the registry and the plist reader are userspace, written in Finch
  ([[schos-finch-programs]]).
- No spaces in system paths.

**Compatibility (owner, 2026-11-16: "make it compatible with macOS/GNUstep because why not"; "we don't have
that CPU but we can do it later").** Four levels in docs/architecture/bundles.md (compatibility section): (1) the bundle/plist format, with
the plan; (2) GNUstep apps via GNUstep libs + libobjc2 -- the realistic prize; (3) x86-64 Mach-O CLI programs via
a Darwin personality (a third syscall map beside native and Linux, plus Mach messaging and libSystem, Darling's
approach) -- later; (4) Cocoa apps -- research, AppKit is closed. ARM-only Mac binaries need translation.
