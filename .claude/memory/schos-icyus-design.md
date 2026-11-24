---
name: schos-icyus-design
description: SchOS's look is Icyus (docs/Website/icyus), ice accent #81C1E0; IcyusKit replaced NiveusKit (ik_ API); boot splash/menu, console palette, icons, wallpapers all Icyus
metadata:
  type: project
---

On 2026-11-23 the owner switched SchOS's design system from Niveus (violet, graphite) to **Icyus**, which lives in docs/Website/icyus (docs/Website/niveus is gone).

**Why:** the owner asked for the switch to be close to one-to-one, animations included, wherever the system draws.

**How to apply:**
- **Tokens:** Icyus dark computed from brand #80C0DF. The system copy is in include/gfx/theme.h; IcyusKit.h has the full IK_* set.
- **Accent:** ice #81C1E0. The PSOGM crash screen stays purple, on purpose.
- **IcyusKit:**
  - lib/IcyusKit replaces lib/NiveusKit, and the API prefix went from nk_ to ik_.
  - Materials follow Icyus's CSS recipes: bevel, sheen, contact outline, elevation 1–5, crystal 1–3 px corners.
  - Motion: ik_anim with Icyus's durations and cubic-bezier curves.
  - Apps: Files, Calculator, SystemMonitor, Volumes.
- **Boot:**
  - Loader boot manager and splash: boot/common/ui.c.
  - Kernel Plymouth-like splash: kernel/dev/bootsplash.c. It shares include/gfx/splash.h with the loader, and ends on the first tty write, a cprintf, a key press or a display server.
- **Terminal:** "Icyus Dark" 16-colour palette in kernel/dev/vt.c, mirrored in xterm (Terminal.app), foot (/etc/xdg/schos/foot) and the schinst TUI colours.
- **Art:**
  - Icons come from tools/python/mkicons.py.
  - Brand art and wallpapers were hue-shifted to OKLCH 230° (mkbrand.py, wallpapers.py, mkwordmark.py).
  - Window Maker's theme lives in tools/posix/mkaroot.sh.
- Related: [[schos-power]] [[schos-wayland-kms]].

## 2026-11-24: theming, Files, XDG
- IcyusKit's colours are now runtime: `ik_current_theme()` is derived from a brand colour (OKLCH, as in the CSS). It is read from `icyus/theme.conf` via XDG (`~/.config`, then `/etc/xdg/schos`) or from `IK_BRAND`. Keys: `brand`, `geometry` (crystal or glacial) and `motion`. The console and boot manager stay fixed ice. The user wants colour customisation, so any future Appearance panel writes this file.
- `ik_control` with `ik_control_key` animates hover and press; `ik_segments_moving` has a travelling marker.
- Files has:
  - a shelf with XDG places plus a divider plus kept items, where the virtual index is `slot_path(k)` and places come first;
  - a typable location bar (Ctrl+L, Tab completion);
  - rubber-band selection;
  - a wheel that falls back to the active column.
- XDG: `/etc/profile.d/xdg.sh`, `/etc/xdg/user-dirs.defaults`, and the `xdg-runtime.job` that makes `/run/user/UID`.
- Trap: mkaroot copies `/etc/profile` into `profile.d/schos.sh`. That copy must not contain the profile.d loop, or zsh recurses at login until it hits a stack-guard fault (no prompt; the smoke check fails).
- NXProject (wlroots-based WM/DE, Linux-first) is the future desktop. It is undeveloped: be aware of it, don't build it unless asked.

## 2026-11-24: Calculator
- `cmd/calculator` is split up:
  - `engine.c`/`units.c` hold the maths; `make calc-check` runs 308 host tests;
  - `app.h` plus `main`/`field`/`keypad`/`graph`/`convert` are the window.
- It has five modes. The window morphs between mode sizes. The 0/0 easter egg is `CALC_ZERO_BY_ZERO`.
- Apps link `-nostdlib` with no compiler-rt, so don't use C complex `*`/`/` (`__muldc3`/`__divdc3`) or `__int128` division/modulo (`__divti3`/`__modti3`). The engine has `cmul`/`cdiv` and 64-bit division instead.
- IcyusKit gained `IK_FONT_DISPLAY` (30 px) and `IK_FONT_MONO` (JetBrains Mono 12). Instrument Sans has no ², ³, µ or Greek; they render as a box. ° × ÷ · are fine.
- Apps moved to `app/<Name>/` on 2026-11-24, see [[schos-app-layout]].
