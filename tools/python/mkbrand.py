#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate the color and flat website marks from the Block S silhouette."""

import re
import shutil
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BRANDING = ROOT / "docs" / "branding"
WEB_ASSETS = ROOT / "docs" / "Website" / "Assets"
SVG = "{http://www.w3.org/2000/svg}"


def prefix_ids(fragment, prefix):
    """Keep fragment references local when artwork is embedded in another SVG."""
    fragment = re.sub(r'id="([^"]+)"', rf'id="{prefix}-\1"', fragment)
    return fragment.replace("url(#", f"url(#{prefix}-").replace('href="#', f'href="#{prefix}-')


def mark_parts(prefix):
    """Return the color mark's definitions and drawing with private IDs."""
    source = (BRANDING / "schos-mark.svg").read_text()
    defs, tail = source.split("<defs>", 1)[1].split("</defs>", 1)
    body = tail.rsplit("</svg>", 1)[0]
    return prefix_ids(defs, prefix), prefix_ids(body, prefix)


def color_mark(cap, letter):
    return f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128" width="128" height="128">
  <title>SchOS Block S</title>
  <desc>A block of ice around an engraved S, in Icyus's ice. Generated from schos-mark-mask.svg.</desc>
  <defs>
    <path id="cap" d="{cap}"/>
    <path id="letter" d="{letter}"/>
    <clipPath id="face-clip"><use href="#cap"/></clipPath>
    <linearGradient id="glass" x1="0" y1="0" x2=".94" y2="1">
      <stop offset="0" stop-color="#D9F1FD"/>
      <stop offset=".35" stop-color="#74C3E9"/>
      <stop offset=".72" stop-color="#4596BA"/>
      <stop offset="1" stop-color="#006486"/>
    </linearGradient>
    <linearGradient id="rim" x1=".14" y1="0" x2=".82" y2="1">
      <stop offset="0" stop-color="#FFF" stop-opacity=".94"/>
      <stop offset=".52" stop-color="#ACE1FC" stop-opacity=".32"/>
      <stop offset="1" stop-color="#4898BC" stop-opacity=".60"/>
    </linearGradient>
    <linearGradient id="floor" x1="0" y1="0" x2=".35" y2="1">
      <stop offset="0" stop-color="#002C42"/>
      <stop offset="1" stop-color="#004C6D"/>
    </linearGradient>
  </defs>
  <use href="#cap" y="3" fill="#004D6E"/>
  <use href="#cap" fill="url(#glass)"/>
  <g clip-path="url(#face-clip)">
    <path d="M1 6H128V29C92 18 61 25 42 44 25 61 18 90 26 116H1Z" fill="#FFF" opacity=".20"/>
    <path d="M123 22C91 40 101 78 66 101 49 112 22 117 0 111V128H128V22Z" fill="#003D5A" opacity=".18"/>
    <path d="M30 21C54 6 91 10 110 28" fill="none" stroke="#FFF" stroke-opacity=".36" stroke-width="1.4" stroke-linecap="round"/>
    <use href="#cap" fill="none" stroke="url(#rim)" stroke-width="3.8"/>
  </g>
  <use href="#letter" y="1.9" fill="#C4EAFD" opacity=".78"/>
  <use href="#letter" fill="url(#floor)"/>
</svg>
'''


def generate():
    source = ET.parse(BRANDING / "schos-mark-mask.svg").getroot()
    path = source.find(f"{SVG}path")
    if source.get("viewBox") != "0 0 128 128" or path is None or path.get("fill-rule") != "evenodd":
        raise ValueError("the mark mask needs a 128-unit viewBox and an even-odd path")

    outline = path.attrib["d"].strip()
    cap, letter = re.split(r"(?<=Z)\s*(?=M)", outline)
    mark = color_mark(cap, letter)
    (BRANDING / "schos-mark.svg").write_text(mark)
    (WEB_ASSETS / "schos-mark.svg").write_text(mark)
    (WEB_ASSETS / "schos-mark-white.svg").write_text(
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128" width="128" height="128">\n'
        '  <title>SchOS Block S in white</title>\n'
        f'  <path fill="#FFF" fill-rule="evenodd" d="{outline}"/>\n'
        '</svg>\n'
    )
    shutil.copyfile(BRANDING / "usb.svg", WEB_ASSETS / "usb.svg")
    shutil.copyfile(BRANDING / "uberblock.svg", WEB_ASSETS / "uberblock.svg")


if __name__ == "__main__":
    generate()
