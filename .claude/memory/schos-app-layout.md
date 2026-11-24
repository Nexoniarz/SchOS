---
name: schos-app-layout
description: Built-in .app bundles live in app/<Name>/ (Info.plist, Resources/, Sources/, Tests/, app.mk); found by Info.plist, no Makefile list
metadata:
  type: project
---

Since 2026-11-24 (owner asked: apps to `app/` with a real structure) every bundle in /System/Applications comes from `app/<Name>/`:
`Info.plist`, `Resources/` (mkicons.py writes here), `Sources/*.c` (linked with IcyusKit + libX11) or `Sources/<Name>.sh` (script app: Terminal, AboutThisMachine, WPrefs), `Tests/`, optional `app.mk` (Calculator's calc-check).

- `app/app.mk` discovers apps by `app/*/Info.plist`; `make apps` builds to `build/app/<Name>/<Name>`; `apps-install` (packaging/install.mk) assembles bundles. GUI_APPS/GUI_BINS are gone.
- packaging/base/root/System/Applications no longer exists; command-line programs stay in cmd/.
- Builds must run inside `nix-shell` (MUSLPREFIX etc. are empty outside it).

**How to apply:** a new app = a new folder; never re-add a list to the Makefile. Related: [[schos-icyus-design]], [[schos-bundles]].
