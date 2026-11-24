---
name: no-schapi-no-own-desktop
description: SchAPI, Schcom, SchWM and SchDE are removed for good -- never reintroduce, propose or reference them
metadata:
  type: feedback
---

SchAPI (docs/plan/schapi.md) was deleted on 2026-11-21 along with every mention of Schcom, SchWM and SchDE,
in docs, code comments and memory. The owner had asked for SchAPI's removal for months and called it "a cancer".

**Why:** SchOS goes the NeXTSTEP/BSD/Linux way -- other people's window manager and desktop (Window Maker,
later XLibre/Xorg/Wayland compositors), Linux's ABI, NeXT's bundles -- not a bespoke native API or its own
desktop stack. "There's no Schcom, no SchWM, no SchDE and never will be."

**How to apply:** never write a native "SchAPI" layer, stability-tier plan or own compositor/WM/DE into docs,
comments or plans. If old text mentions them, delete it. Compatibility questions are answered with the Linux
ABI, NeXT/GNUstep conventions and BSD precedent. Related: [[schos-nextstep-direction]].
