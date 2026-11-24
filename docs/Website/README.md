<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# SchOS website

The static site includes the [homepage](index.html), [philosophy](philosophy.html),
[downloads](download.html), and the [documentation reader](docs.html). All four
use [Icyus](icyus/README.md) with the SchOS ice accent, the system's own.

## Preview locally

From the repository root, serve the site and its documentation together.

```sh
python3 -m http.server 8000
```

Open `http://localhost:8000/docs/Website/`. The documentation reader fetches
Markdown from the surrounding `docs/` directory. Serve the repository layout
when publishing so the reader and wallpaper links can resolve their files.

## Design system

`app.css` handles layout and composition. It sets the shared brand to
`SCH_ACCENT` from [theme.h](../../include/gfx/theme.h). Icyus derives the
surface, glass, and control colours from that ice. It also supplies Crystal
geometry, Frost Ice navigation, and motion that honours reduced-motion
preferences. Long documents stay on opaque surfaces.

`app.js` restores the Light, Dark, or System choice before first paint. The
initial appearance is dark. Icyus handles the appearance controls and their
pressed states.

The website links the local bundle in `icyus/dist/icyus.css` and the script
at `icyus/icyus/icyus.js`. The vendored [showcase](icyus/index.html) and
examples use those same assets. Sync changes from the [source tree](../icyus/)
and run these checks from the repository root.

```sh
python3 docs/Website/icyus/tools/build.py
python3 docs/Website/icyus/tools/check.py
```

The included Instrument Sans and JetBrains Mono fonts have their licences in
the vendored `fonts/` directory.

## Branding and media

The Glacial [website mark](Assets/schos-mark.svg) is generated from the
[Block S silhouette](../branding/schos-mark-mask.svg) along with the standalone
branding artwork. The site uses it for the favicon, navigation, and footer. The white crash-screen mark and the native assets are
documented in the [branding guide](../branding/README.md).

`Assets/screens/` contains SchOS screenshots from QEMU, including the desktop,
boot manager, and crash screen. The Pride flag appears in the navigation and
footer year-round.

## Downloads

The download page links to the ISO attached to the Forgejo release. Update the
ISO URL, size, and version together when releasing a new build. The page records
observed boots for earlier physical hardware and identifies QEMU/OVMF as the
regular test environment. The current-source instructions cover `make usb`
and writing the FAT32 image with `write.sh` on Linux.

## Documentation reader

`docs.js` renders the indexed Markdown into the Icyus site shell. Add documents
to `DOCS` to make them available in the filterable index. The reader keeps
links between indexed pages inside the reader and resolves images relative to
their Markdown source. On small screens the index collapses above the article.
The desktop layout also includes a table of contents.

Run `python3 tools/python/stats.py` from the repository root to refresh the
homepage counts and the project README.
