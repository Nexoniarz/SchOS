# SchOS branding

**Block S** is a single engraved S in a tile of ice, in [Icyus](../Website/icyus/README.md)'s accent. The tile and the
letter use soft curves, with a thin rim and a bright upper-left reflection.
The S stays dark and broad enough to read in a browser tab.

![Block S](schos-mark.svg)

The silhouette in [schos-mark-mask.svg](schos-mark-mask.svg) defines both the
tile and the engraving. The boot loader and kernel use its packed 128×128
coverage mask. The website, crash-screen artwork, terminal logos, and
wallpapers all derive their shapes from the same source.

## Marks and pictograms

| Asset | Use |
| --- | --- |
| [Block S](schos-mark.svg) | The ice mark used in the site navigation, footer, and favicon. The website copy is generated from the same source. |
| [Flat white mark](../Website/Assets/schos-mark-white.svg) | Single-colour artwork for dark surfaces, as on the crash screen. |
| [Wordmark](schos-wordmark.svg) and [light lettering](schos-wordmark-white.svg) | Block S with the SchOS name outlined in Instrument Sans SemiBold. |
| [USB](usb.svg) | The installation-drive icon. The website tints its silhouette with the current theme. |
| [Uberblock](uberblock.svg) | The SchFS ring. The twelve positions, extended newest slot, and central root retain their original geometry in the Glacial treatment. |

Allow clear space around the mark. Use 16 px or larger for the SVG favicon
and 24 px or larger where the engraving needs to read clearly. Older logo
proposals are in [candidates](candidates/).

## Colour

SchOS keeps its native accent in `include/gfx/theme.h`. It is Icyus's ice: the
site, the boot screens, the console, IcyusKit's applications and the mark all
use it. (Until 2026-11-23 it was Niveus's violet; the art was moved to ice by
turning each colour's OKLCH hue to Icyus's 230° and keeping its lightness, so
every highlight and shadow is where it was.)

| | | |
|---|---|---|
| `SCH_BG` | `#07131A` | The console and terminals: a step below Icyus's canvas. Near-black, not black. |
| `SCH_CANVAS` | `#091D25` | Icyus's background: boot screens |
| `SCH_SURFACE` | `#132C37` | Icyus's surface: panels, windows |
| `SCH_FG` | `#DCE9F0` | Primary text |
| `SCH_DIM` | `#7E99A8` | Secondary |
| `SCH_ACCENT` | `#81C1E0` | The one accent, ice, and the mark's face |

The console and the terminals (xterm, foot) share one sixteen-colour theme,
*Icyus Dark* (`kernel/dev/vt.c`): ANSI black is Icyus's surface, cyan is the
ice accent, and every colour reads on the deep ground.
| `PSOGM_BG` | `#4B1D9A` | **Failure only.** The crash screen's ground and nothing else's. |

The crash screen's purple is reserved: if it ever appears on a splash, a
sticker or a README header, it stops meaning *the machine stopped*.

## File formats

**SVG, or PNG at high resolution with no lossy compression**, for marks.
No JPEG for a mark — a mark has hard edges, which is the exact case JPEG is
worst at. No screenshots of marks. No re-exports of re-exports: go back to the
SVG.

Wallpapers are the exception: they are lit, grained surfaces, and grain does not
compress as PNG, so they are SVG source and a JPEG render.

**SVG is the source of truth for every mark.** A raster is something generated
from it, never edited.

## The mark as characters

`Ascii/ascii_{50,68,100,150}.txt` -- Block S rendered in text, named for the
column count each fits in, generated from `schos-mark-mask.png` by
`tools/python/mkascii.py`.

`make` installs the 50-column one as `/usr/share/schos/logo.txt`, so it fits
beside an info block on an 80-column console; fastfetch's system config
(`packaging/base/root/etc/xdg/fastfetch`) draws it in ice (ANSI cyan, the accent in Icyus Dark):

```sh
fastfetch --file-raw /usr/share/schos/logo.txt
```

These are a rendering of the mark, not a second mark: regenerate them, never
edit them.

## Wallpapers

Each 3840×2160 wallpaper places the SchOS wordmark near the lower-right
edge and keeps the surrounding area quiet. The same names are used by
desktop packaging and the website download gallery.

| Wallpaper | Artwork |
| --- | --- |
| [Graphite](wallpapers/graphite.jpg) | Smoky slabs of ice with silver seams on blue-black. The default desktop wallpaper. |
| [Porcelain](wallpapers/porcelain.jpg) | Pale ice folds in silver and frost. Used for the light appearance in GNOME. |
| [Strata](wallpapers/strata.jpg) | Layered ice with luminous fractures. |
| [Dial](wallpapers/dial.jpg) | The original SchFS Uberblock geometry in Glacial colours, embedded in ice. |

## Regenerating assets

From the repository root, regenerate the derived SVGs, raster masks,
wordmarks, terminal logos, and wallpapers in this order. The asset tools use
Inkscape (or rsvg-convert), fontTools, and Pillow. Normal builds use the checked-in outputs.

```sh
python3 tools/python/mkbrand.py
inkscape docs/branding/schos-mark.svg --export-width=512 --export-height=512 --export-filename=docs/branding/schos-mark.png
inkscape docs/branding/schos-mark-mask.svg --export-width=512 --export-height=512 --export-filename=docs/branding/schos-mark-mask.png
make logo
python3 tools/python/mkascii.py
python3 tools/python/mkwordmark.py
python3 tools/wallpapers.py --jpeg
python3 tools/python/mkicons.py
```

The application and file icons (`tools/python/mkicons.py`) are one Icyus tile
recipe -- slate with crisp corners, a frost sheen and a facet of light, a
hairline ice edge -- with each glyph in the ice ramp and a faint glow. Files'
folder, document and application icons are the same ice without the tile.

The pipeline from the mark to the kernel is

```
schos-mark-mask.svg  --(rasterise)-->  schos-mark-mask.png  --(make logo)-->  include/gfx/logo.h
```

**The PNG is committed.** A vector rasteriser is not a build prerequisite (see
[../guides/building.md](../guides/building.md)), and a build that needed one
would stop working on most hosts for a file that changes about once a year.
`tools/python/mklogo.py` reads ink as `(255 - luminance) * alpha`, so the mark
is drawn black on transparent and comes out as full coverage.

## Where the mark is drawn

| | |
|---|---|
| Boot splash and boot manager | The Glacial silhouette in `include/gfx/logo.h`, shaded by `mark_draw()` in `include/gfx/mark.h`. The loader and kernel share the splash layout in `include/gfx/splash.h`. |
| Kernel console / early boot | The same mask, by `gfx_draw_logo`. |
| A display with no compositor | The same key, by `vgpud` through `mark_draw()`, at the loader's size so nothing changes when the kernel takes the display. |
| PSOGM | The same mask, flat, by `gfx_draw_logo()` from `kernel/core/panic.c`, at its native 128 px. |
| Serial crash report | `:(`, as text. |
| Terminal | `Ascii/ascii_50.txt`, as `/usr/share/schos/logo.txt`. |
| Window Maker | Its Icyus theme, and the Graphite wallpaper behind it. |

`include/gfx/mark.h` shades the Glacial silhouette: the cap's outline is the
span of ink in each row and column, so a pixel with no ink inside that span is
the floor of the engraving; the wall is the outline swept down; an edge faces
the light when the pixel up and to the left of it is not cap. Its palette follows the colour SVG.

One trap, since it has already been stepped in: `boot/common/ui.c` includes
`logo.h`, `mark.h`, `theme.h` and `font.h`, and the Makefile rule for the loader
did not list them. A new logo therefore did not rebuild the loader — `make`
reported nothing to do and the splash kept drawing a mask compiled months
earlier. They are listed now; **anything new the loader includes must be added
to that rule too**, and relinking needs `clang` and `lld-link`.

## What this does not cover

- **No trademark position.** These are marks the project uses, not marks anyone
  has registered or defended.
- **No usage rules for third parties** — nothing says what someone else may do
  with them. Worth writing before anything is published.
- **There is no icon and no mascot.** Both were removed rather than left
  half-specified. If either comes back it starts from the argument at the top
  of this file, not from what used to be here.
- **No raster of the wordmark.** `schos-wordmark.svg` is outlines and scales;
  a PNG of it is made when somebody needs one, from the SVG.
