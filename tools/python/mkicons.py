#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# SchOS's application and file icons, in Icyus (docs/Website/icyus): written as
# SVG and rendered to PNG with rsvg-convert. One recipe for every app tile, so
# they read as a family:
#
#   - a slate tile with crisp (crystal) corners, lit from the upper left -- a
#     frost sheen and a facet of light across the top corner;
#   - a hairline ice edge and a lit top line, the bevel of an Icyus key;
#   - the glyph in ice -- the accent ramp from #F0FAFF to #3F86AB -- with a
#     faint glow, the light the system gives things that are on.
#
#   python3 tools/python/mkicons.py          (writes into app/<Name>/Resources)
#
# Needs rsvg-convert (librsvg). The SVGs are kept beside the PNGs.

import os, subprocess, sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else 'app'

DEFS = '''
  <defs>
    <linearGradient id="tile" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#28566B"/><stop offset="0.55" stop-color="#173846"/><stop offset="1" stop-color="#0B1F28"/>
    </linearGradient>
    <linearGradient id="sheen" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#EAF7FF" stop-opacity="0.16"/><stop offset="0.5" stop-color="#EAF7FF" stop-opacity="0.03"/><stop offset="1" stop-color="#000" stop-opacity="0.12"/>
    </linearGradient>
    <linearGradient id="facet" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#FFFFFF" stop-opacity="0.22"/><stop offset="1" stop-color="#FFFFFF" stop-opacity="0"/>
    </linearGradient>
    <linearGradient id="edge" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#B9E6FA" stop-opacity="0.85"/><stop offset="0.5" stop-color="#6FA9C4" stop-opacity="0.45"/><stop offset="1" stop-color="#2E5566" stop-opacity="0.6"/>
    </linearGradient>
    <linearGradient id="ice" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#F0FAFF"/><stop offset="0.45" stop-color="#9AD3EE"/><stop offset="1" stop-color="#3F86AB"/>
    </linearGradient>
    <linearGradient id="icev" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#E6F7FF"/><stop offset="1" stop-color="#5FA6C9"/>
    </linearGradient>
    <linearGradient id="deep" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#4A90B5"/><stop offset="1" stop-color="#245A78"/>
    </linearGradient>
    <linearGradient id="screen" x1="0" y1="0" x2="0" y2="1">
      <stop offset="0" stop-color="#06141B"/><stop offset="1" stop-color="#0B2029"/>
    </linearGradient>
    <filter id="drop" x="-30%" y="-30%" width="160%" height="170%"><feGaussianBlur stdDeviation="3.4"/></filter>
    <filter id="glow" x="-40%" y="-40%" width="180%" height="180%"><feGaussianBlur stdDeviation="2.6"/></filter>
  </defs>'''


def tile(glyph, desc):
    """An app icon: the tile, then the glyph twice -- blurred for its glow, then sharp."""
    return f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128" width="128" height="128">
  <desc>{desc}</desc>{DEFS}
  <rect x="12" y="16" width="104" height="104" rx="12" fill="#000" opacity="0.55" filter="url(#drop)"/>
  <rect x="12" y="10" width="104" height="104" rx="12" fill="url(#tile)"/>
  <rect x="12" y="10" width="104" height="104" rx="12" fill="url(#sheen)"/>
  <path d="M24 10H72L12 70V22C12 15.4 17.4 10 24 10Z" fill="url(#facet)"/>
  <rect x="12.5" y="10.5" width="103" height="103" rx="11.5" fill="none" stroke="url(#edge)" stroke-width="1"/>
  <path d="M22 11.5H106" stroke="#FFFFFF" stroke-opacity="0.38" stroke-width="1"/>
  <g opacity="0.45" filter="url(#glow)">{glyph.replace('url(#ice)', '#81C1E0').replace('url(#icev)', '#81C1E0')}</g>
  {glyph}
</svg>
'''


GLYPHS = {
    'Files': ('Files: a folder in ice, on an Icyus tile.', '''
  <path d="M30 42C30 38.7 32.7 36 36 36H54L61 43H92C95.3 43 98 45.7 98 49V54H30Z" fill="url(#deep)"/>
  <path d="M28 54C28 50.7 30.7 48 34 48H94C97.3 48 100 50.7 100 54V86C100 89.3 97.3 92 94 92H34C30.7 92 28 89.3 28 86Z" fill="url(#ice)"/>
  <path d="M34 49H94" stroke="#FFFFFF" stroke-opacity="0.7"/>'''),
    'Calculator': ('Calculator: the display and its keys, in ice.', '''
  <rect x="34" y="26" width="60" height="18" rx="2" fill="url(#screen)" stroke="#5FA6C9" stroke-opacity="0.7"/>
  <path d="M76 35H88" stroke="#AEE8FF" stroke-width="3" stroke-linecap="round"/>
  <rect x="34" y="52" width="16" height="12" rx="2" fill="url(#icev)"/>
  <rect x="56" y="52" width="16" height="12" rx="2" fill="url(#icev)"/>
  <rect x="78" y="52" width="16" height="12" rx="2" fill="url(#deep)"/>
  <rect x="34" y="70" width="16" height="12" rx="2" fill="url(#icev)"/>
  <rect x="56" y="70" width="16" height="12" rx="2" fill="url(#icev)"/>
  <rect x="78" y="70" width="16" height="12" rx="2" fill="url(#deep)"/>
  <rect x="34" y="88" width="38" height="10" rx="2" fill="url(#icev)"/>
  <rect x="78" y="88" width="16" height="10" rx="2" fill="url(#ice)"/>'''),
    'SystemMonitor': ('System Monitor: activity rising, in ice.', '''
  <rect x="28" y="28" width="72" height="68" rx="2" fill="url(#screen)" stroke="#5FA6C9" stroke-opacity="0.55"/>
  <path d="M34 50H94M34 66H94M34 82H94" stroke="#2A5466" stroke-width="1"/>
  <rect x="36" y="72" width="8" height="20" rx="1" fill="url(#deep)"/>
  <rect x="48" y="62" width="8" height="30" rx="1" fill="url(#deep)"/>
  <rect x="60" y="68" width="8" height="24" rx="1" fill="url(#deep)"/>
  <rect x="72" y="52" width="8" height="40" rx="1" fill="url(#icev)"/>
  <rect x="84" y="40" width="8" height="52" rx="1" fill="url(#ice)"/>
  <path d="M36 64L50 54L62 60L76 44L90 34" fill="none" stroke="#E6F7FF" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>'''),
    'Volumes': ('Volumes: a drive in ice.', '''
  <path d="M30 46C30 38 46 32 64 32C82 32 98 38 98 46V82C98 90 82 96 64 96C46 96 30 90 30 82Z" fill="url(#deep)"/>
  <ellipse cx="64" cy="46" rx="34" ry="14" fill="url(#ice)"/>
  <path d="M30 64C30 72 46 78 64 78C82 78 98 72 98 64" fill="none" stroke="#9AD3EE" stroke-opacity="0.6" stroke-width="1.5"/>
  <circle cx="86" cy="84" r="3" fill="#AEE8FF"/>'''),
    'Terminal': ("Terminal: a prompt on the console's deep ground.", '''
  <rect x="26" y="28" width="76" height="66" rx="3" fill="url(#screen)" stroke="#5FA6C9" stroke-opacity="0.7"/>
  <path d="M26 38H102" stroke="#5FA6C9" stroke-opacity="0.35"/>
  <circle cx="33" cy="33" r="1.6" fill="#5FA6C9"/><circle cx="39" cy="33" r="1.6" fill="#5FA6C9" fill-opacity="0.6"/>
  <path d="M38 54L50 63L38 72" fill="none" stroke="url(#ice)" stroke-width="5" stroke-linecap="round" stroke-linejoin="round"/>
  <path d="M56 74H76" stroke="#AEE8FF" stroke-width="5" stroke-linecap="round"/>'''),
    'AboutThisMachine': ('About This Machine: the Block S, cut from ice.', '''
  <path fill="url(#ice)" fill-rule="evenodd" transform="translate(30 26) scale(0.53)" d="M44 8H84C107 8 120 21 120 44V84C120 107 107 120 84 120H44C21 120 8 107 8 84V44C8 21 21 8 44 8Z M92 34C84 27 74 24 64 24C47 24 35 32 35 46C35 60 46 66 62 70C74 73 80 76 80 82C80 88 73 91 64 91C54 91 46 87 40 82C37 79 32 79 29 83C26 86 27 91 30 94C39 102 50 106 64 106C82 106 95 97 95 81C95 66 83 61 68 57C55 54 50 51 50 45C50 40 56 38 64 38C73 38 79 41 84 45C87 48 92 47 95 43C98 40 96 37 92 34Z"/>'''),
}

# File icons (Files' list and icon views): no tile, the shape itself.
FILEICONS = {
    'folder': ('A folder, in ice.', f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128" width="128" height="128">
  <desc>A folder, in ice.</desc>{DEFS}
  <rect x="14" y="40" width="100" height="70" rx="6" fill="#000" opacity="0.45" filter="url(#drop)"/>
  <path d="M14 30C14 25.6 17.6 22 22 22H48L58 32H106C110.4 32 114 35.6 114 40V48H14Z" fill="url(#deep)"/>
  <path d="M12 48C12 43.6 15.6 40 20 40H108C112.4 40 116 43.6 116 48V98C116 102.4 112.4 106 108 106H20C15.6 106 12 102.4 12 98Z" fill="url(#ice)"/>
  <path d="M20 41H108" stroke="#FFFFFF" stroke-opacity="0.75"/>
  <path d="M12 60C40 52 88 52 116 60V48C116 43.6 112.4 40 108 40H20C15.6 40 12 43.6 12 48Z" fill="#FFFFFF" opacity="0.12"/>
</svg>
'''),
    'document': ('A document: a sheet of frosted ice.', f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128" width="128" height="128">
  <desc>A document: a sheet of frosted ice.</desc>{DEFS}
  <path d="M32 16H78L100 38V112H32Z" fill="#000" opacity="0.45" filter="url(#drop)"/>
  <path d="M30 14C30 11.8 31.8 10 34 10H78L100 32V110C100 112.2 98.2 114 96 114H34C31.8 114 30 112.2 30 110Z" fill="url(#icev)"/>
  <path d="M78 10V28C78 30.2 79.8 32 82 32H100Z" fill="#3F86AB"/>
  <path d="M42 50H86M42 62H86M42 74H86M42 86H70" stroke="#245A78" stroke-opacity="0.55" stroke-width="3" stroke-linecap="round"/>
</svg>
'''),
    'app': ('An application: an Icyus tile with a diamond.', tile('''
  <path d="M64 34L90 62L64 90L38 62Z" fill="url(#ice)"/>
  <path d="M64 34L90 62L64 62Z" fill="#FFFFFF" opacity="0.25"/>''', 'An application: an Icyus tile with a diamond.')),
}

SIZES = {'Terminal': 256, 'AboutThisMachine': 512}


def render(svg_path, png_path, size):
    subprocess.run(['rsvg-convert', '-w', str(size), '-h', str(size), '-o', png_path, svg_path], check=True)


def main():
    for name, (desc, glyph) in GLYPHS.items():
        d = os.path.join(ROOT, name, 'Resources')
        if not os.path.isdir(d):
            print('skipping', name, '(no bundle)')
            continue
        svg = os.path.join(d, f'{name}.svg')
        with open(svg, 'w') as f:
            f.write(tile(glyph, desc))
        render(svg, os.path.join(d, f'{name}.png'), SIZES.get(name, 128))
        print('icon', name)
    d = os.path.join(ROOT, 'Files', 'Resources')
    for name, (desc, svgtext) in FILEICONS.items():
        svg = os.path.join(d, f'{name}.svg')
        with open(svg, 'w') as f:
            f.write(svgtext)
        render(svg, os.path.join(d, f'{name}.png'), 128)
        print('icon', name)


main()
