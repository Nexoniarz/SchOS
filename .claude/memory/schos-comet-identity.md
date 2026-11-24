---
name: schos-comet-identity
description: SchOS's look is Niveus (skeuomorphic) again, with Block S drawn as a violet Niveus key; Comet (flat) was tried for a day and reverted; PSOGM stays purple by owner's decision
metadata:
  type: project
---

On 2026-11-16 the owner moved SchOS to the flat **Comet** language with the new **Block S** mark. On 2026-11-17 they reversed the *look* but not the mark: back to **Niveus** everywhere (boot manager, splash, vgpud, theme.h, console colours, zsh prompt, site, wallpapers, Window Maker, Instrument Sans), keeping **Block S** and the new flat **pendrive** (docs/Website/Assets/usb.svg), and asked for Block S itself to be **skeuomorphic**.

So the mark is now a violet keycap with the S engraved: `docs/branding/schos-mark.svg` (art) and `schos-mark-mask.svg` (flat silhouette, the source of include/gfx/logo.h and the ASCII logos; the wordmark embeds the key). `include/gfx/mark.h` rebuilds the lit key from the mask for the loader and vgpud. Default wallpaper is Graphite (`default.jpg`), Porcelain for GNOME light.

The **PSOGM crash screen keeps its purple** and its flat white mark -- the owner said explicitly not to change it ("it uses PURPLE in name").

**Why:** the owner prefers the Niveus feel after seeing Comet; they liked the Block S shape and the pendrive.

**How to apply:** don't reintroduce flat styling. docs/Website/niveus is the owner's own uncommitted work: never stage or overwrite it. The Comet files (docs/comet, docs/Website/comet, flat wallpapers) were deleted on the owner's say-so on 2026-11-17. Related: [[schos-boot-split]], [[schunix-crash-screen]], [[schos-handoff-2026-11-17]].
