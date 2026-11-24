#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the SchOS 4K Glacial wallpapers as self-contained SVGs."""

import argparse
import random
import subprocess
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

from python.mkbrand import prefix_ids

BRANDING = Path(__file__).resolve().parents[1] / "docs" / "branding"
W, H = 1920, 1080


def embed(name, x, y, width, height):
    source = (BRANDING / f"{name}.svg").read_text()
    viewbox = ET.fromstring(source).attrib["viewBox"]
    artwork = prefix_ids(source.split(">", 1)[1].rsplit("</svg>", 1)[0], name)
    return f'<svg x="{x}" y="{y}" width="{width}" height="{height}" viewBox="{viewbox}">{artwork}</svg>'


def wordmark(light):
    name = "schos-wordmark" if light else "schos-wordmark-white"
    return embed(name, 1512, 901, 285, 78)


def frost(seed, light):
    """A little surface grain, sized for the 4K export."""
    rng = random.Random(seed)
    color = "#3E697D" if light else "#CEEBFA"
    points = []
    for _ in range(680):
        x, y = rng.uniform(0, W), rng.uniform(0, H)
        radius = rng.uniform(0.24, 0.85)
        points.append(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{radius:.2f}"/>')
    return f'<g fill="{color}" opacity=".13">{"".join(points)}</g>'


def svg(name, description, defs, body, *, light=False, seed=0):
    return f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="3840" height="2160">
  <title>SchOS — {name}</title>
  <desc>{description}</desc>
  <defs>
{defs}
  </defs>
{body}
  {frost(seed, light)}
  {wordmark(light)}
</svg>
'''


def graphite():
    return svg("Graphite", "Smoky slabs of ice and silver seams over blue-black graphite.", '''
    <linearGradient id="ground" x1="0" y1="0" x2=".88" y2="1">
      <stop stop-color="#002838"/><stop offset=".48" stop-color="#001A26"/><stop offset="1" stop-color="#010F16"/>
    </linearGradient>
    <radialGradient id="light" cx=".34" cy=".23" r=".68">
      <stop stop-color="#4BACD7" stop-opacity=".28"/><stop offset="1" stop-color="#4BACD7" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="ice" x1=".18" y1="0" x2=".95" y2=".85">
      <stop stop-color="#90D1F1" stop-opacity=".54"/><stop offset=".46" stop-color="#3784A6" stop-opacity=".27"/>
      <stop offset="1" stop-color="#004B68" stop-opacity=".02"/>
    </linearGradient>
    <linearGradient id="slate" x1=".08" y1=".1" x2=".88" y2="1">
      <stop stop-color="#4099BF" stop-opacity=".40"/><stop offset="1" stop-color="#002F46" stop-opacity=".06"/>
    </linearGradient>
    <linearGradient id="seam" x1="0" y1=".3" x2="1" y2=".8">
      <stop stop-color="#9BD7F5" stop-opacity=".08"/><stop offset=".42" stop-color="#BDE4F8" stop-opacity=".76"/>
      <stop offset="1" stop-color="#45A7D2" stop-opacity=".06"/>
    </linearGradient>
''', '''
  <rect width="1920" height="1080" fill="url(#ground)"/>
  <rect width="1920" height="1080" fill="url(#light)"/>
  <path d="M-180 811 421 532 914 218 1253 -44H-180Z" fill="#4D95B6" opacity=".11"/>
  <path d="M-200 745 440 522 892 188 1123 -85H669L382 178 107 416Z" fill="url(#ice)"/>
  <path d="M-180 1092 388 810 440 522 892 188 1115 290 775 616 690 893 511 1122Z" fill="url(#slate)"/>
  <path d="M388 810 690 893 775 616 440 522Z" fill="#006182" opacity=".18"/>
  <path d="M892 188 1123 -85 1543 -40 1431 167 1115 290Z" fill="#60A3C3" opacity=".16"/>
  <path d="M690 893 775 616 1115 290 1431 167 1743 -33H1965L1665 336 1312 519 924 891 801 1115H511Z" fill="url(#ice)" opacity=".63"/>
  <path d="M924 891 1312 519 1665 336 1950 324V639L1608 632 1384 706 1099 945 857 1124H801Z" fill="#007BA4" opacity=".11"/>
  <path d="M-155 722 440 522 892 188 1123 -85M-172 1088 388 810 440 522M511 1122 690 893 775 616 1115 290 1431 167 1739 -32M805 1119 924 891 1312 519 1665 336 1969 -16" fill="none" stroke="url(#seam)" stroke-width="2"/>
  <path d="M388 810 690 893M892 188l223 102M1115 290l197 229M107 416l333 106M924 891l175 54" fill="none" stroke="#83CFF3" stroke-opacity=".2"/>
''', seed=12)


def porcelain():
    return svg("Porcelain", "Pale ice folds in silver, lilac, and cloud white.", '''
    <linearGradient id="ground" x1=".05" y1="0" x2=".9" y2="1">
      <stop stop-color="#EEF7FF"/><stop offset=".53" stop-color="#D5E5EE"/><stop offset="1" stop-color="#B7D6E6"/>
    </linearGradient>
    <linearGradient id="glass" x1=".12" y1=".06" x2=".95" y2=".78">
      <stop stop-color="#FFF" stop-opacity=".85"/><stop offset=".55" stop-color="#BFE0F1" stop-opacity=".58"/>
      <stop offset="1" stop-color="#78B7D5" stop-opacity=".31"/>
    </linearGradient>
    <linearGradient id="lilac" x1=".94" y1=".1" x2=".08" y2=".9">
      <stop stop-color="#BCDEEF"/><stop offset=".55" stop-color="#92C2DA" stop-opacity=".48"/>
      <stop offset="1" stop-color="#5DA4C5" stop-opacity=".18"/>
    </linearGradient>
    <linearGradient id="edge" x1=".12" y1="0" x2=".96" y2="1">
      <stop stop-color="#FFF" stop-opacity=".32"/><stop offset=".5" stop-color="#FFF" stop-opacity=".98"/>
      <stop offset="1" stop-color="#FFF" stop-opacity="0"/>
    </linearGradient>
''', '''
  <rect width="1920" height="1080" fill="url(#ground)"/>
  <path d="M-140 415 306 229 594 -44H1399L1102 172 753 242 341 612 -140 872Z" fill="#96C0D5" opacity=".24"/>
  <path d="M-180 731 304 433 565 153 904 -61H1539L1218 179 905 289 584 619 299 868 -180 987Z" fill="url(#glass)"/>
  <path d="M-98 1120 299 868 584 619 905 289 1088 409 759 629 663 920 465 1139Z" fill="url(#lilac)"/>
  <path d="M565 153 905 289 584 619 304 433Z" fill="#FFF" opacity=".25"/>
  <path d="M663 920 759 629 1088 409 1218 179 1514 -40H1888L1633 304 1354 446 1074 699 914 937 744 1119H465Z" fill="url(#glass)"/>
  <path d="M1354 446 1633 304 1940 280V592L1673 665 1427 639 1074 699Z" fill="#95C6DE" opacity=".32"/>
  <path d="M-180 731 304 433 565 153 904 -61M-92 1120 299 868 584 619 905 289 1218 179 1539 -60M465 1139 663 920 759 629 1088 409 1218 179M744 1119 914 937 1074 699 1354 446 1633 304 1888 -25" fill="none" stroke="url(#edge)" stroke-width="2.3"/>
  <path d="M304 433l280 186M565 153l340 136M905 289l183 120M759 629l315 70M663 920l251 17" fill="none" stroke="#2B89B0" stroke-opacity=".2"/>
''', light=True, seed=33)


def strata():
    return svg("Strata", "Translucent ice layers with luminous natural fractures.", '''
    <linearGradient id="ground" x1="0" y1="0" x2="1" y2="1">
      <stop stop-color="#00283B"/><stop offset=".48" stop-color="#00283C"/><stop offset="1" stop-color="#00141F"/>
    </linearGradient>
    <radialGradient id="bloom" cx=".42" cy=".28" r=".58">
      <stop stop-color="#369AC4" stop-opacity=".35"/><stop offset="1" stop-color="#369AC4" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="shelf" x1=".16" y1="0" x2="1" y2=".7">
      <stop stop-color="#62C2EE" stop-opacity=".66"/><stop offset=".63" stop-color="#007CA5" stop-opacity=".23"/>
      <stop offset="1" stop-color="#00577D" stop-opacity=".05"/>
    </linearGradient>
    <linearGradient id="other" x1=".18" y1=".7" x2=".76" y2="0">
      <stop stop-color="#004869"/><stop offset=".42" stop-color="#00648C" stop-opacity=".54"/>
      <stop offset="1" stop-color="#58B9E4" stop-opacity=".2"/>
    </linearGradient>
    <linearGradient id="line" x1="0" y1=".9" x2="1" y2=".05">
      <stop stop-color="#47A9D4" stop-opacity=".07"/><stop offset=".54" stop-color="#A9DEF9" stop-opacity=".72"/>
      <stop offset="1" stop-color="#7CD2FA" stop-opacity=".16"/>
    </linearGradient>
''', '''
  <rect width="1920" height="1080" fill="url(#ground)"/>
  <rect width="1920" height="1080" fill="url(#bloom)"/>
  <path d="M-100 76 503 259 774 212 1261 -49H-100Z" fill="#1785AF" opacity=".23"/>
  <path d="M-190 133 500 286 792 228 1242 -28H1588L1139 325 769 449 386 433 -190 303Z" fill="url(#shelf)"/>
  <path d="M769 449 1139 325 1588 -28H1745L1421 264 1206 378 852 522 386 433Z" fill="#5ABAE6" opacity=".14"/>
  <path d="M-177 372 298 506 691 548 1029 451 1434 289 1811 -60H1967L1740 271 1426 491 1139 553 750 719 302 741 -177 619Z" fill="url(#other)"/>
  <path d="M-176 651 215 773 677 818 1139 624 1446 560 1733 433 1980 160V497L1705 638 1403 707 1117 830 850 945 267 1005 -176 890Z" fill="url(#shelf)" opacity=".66"/>
  <path d="M-160 925 267 1005 850 945 1117 830 1403 707 1336 778 1188 943 818 1124H-160Z" fill="#005377" opacity=".38"/>
  <path d="M-190 133 500 286 792 228 1242 -28M-190 303 386 433 769 449 1139 325 1588 -28M-177 372 298 506 691 548 1029 451 1434 289 1811 -60M-177 619 302 741 750 719 1139 553 1426 491 1740 271 1967 -63M-176 651 215 773 677 818 1139 624 1446 560 1733 433 1980 160M-176 890 267 1005 850 945 1117 830 1403 707 1705 638 1980 497" fill="none" stroke="url(#line)" stroke-width="2"/>
  <path d="M500 286 386 433l-88 73m494-278-23 221-78 99m338-97 110 102v71m-389 95-73 99 173 127m596-385-43 147" fill="none" stroke="#71CCF6" stroke-opacity=".23"/>
''', seed=53)


def dial():
    return svg("Dial", "The original SchFS uberblock ring in Glacial colours.", '''
    <linearGradient id="ground" x1="0" y1="0" x2="1" y2="1">
      <stop stop-color="#0D3343"/><stop offset=".62" stop-color="#001F2D"/><stop offset="1" stop-color="#03141D"/>
    </linearGradient>
    <radialGradient id="halo" cx=".36" cy=".43" r=".47">
      <stop stop-color="#3197C1" stop-opacity=".47"/><stop offset="1" stop-color="#228CB5" stop-opacity="0"/>
    </radialGradient>
''', f'''
  <rect width="1920" height="1080" fill="url(#ground)"/>
  <rect width="1920" height="1080" fill="url(#halo)"/>
  <path d="M-79 690 258 478 426 129 1187 -57 1466 103 1288 431 1034 554 878 822 365 1042 -79 993Z" fill="#74B1CF" opacity=".12"/>
  <path d="M-79 993 365 1042 878 822 1034 554 1288 431 1466 103 1606 241 1377 548 1107 719 950 1013 688 1140H-100Z" fill="#379CC6" opacity=".13"/>
  <path d="M258 478 603 646 365 1042 -79 993V690Z" fill="#3783A4" opacity=".17"/>
  <path d="M426 129 809 129 1288 431 1466 103 1187 -57Z" fill="#A7D0E5" opacity=".12"/>
  <path d="M-79 690 258 478 426 129 1187 -57M365 1042 878 822 1034 554 1288 431 1466 103M258 478 603 646 365 1042M426 129h383l479 302" fill="none" stroke="#8BCBEA" stroke-opacity=".31" stroke-width="2"/>
  {embed("uberblock", 565, 128, 790, 790)}
''', seed=70)


WALLS = {
    "graphite": graphite,
    "porcelain": porcelain,
    "strata": strata,
    "dial": dial,
}

def render_jpeg(source, png):
    from PIL import Image

    import shutil
    if shutil.which("inkscape"):
        subprocess.run(["inkscape", str(source), "--export-type=png", f"--export-filename={png}"], check=True)
    else:
        subprocess.run(["rsvg-convert", "-w", "3840", "-h", "2160", "-o", str(png), str(source)], check=True)
    with Image.open(png) as image:
        if image.size != (3840, 2160):
            raise ValueError(f"{source}: expected a 3840×2160 render")
        image.convert("RGB").save(source.with_suffix(".jpg"), quality=94, subsampling=0, optimize=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", type=Path, default=BRANDING / "wallpapers")
    parser.add_argument("--jpeg", action="store_true", help="also render JPEGs with Inkscape (or rsvg-convert) and Pillow")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    for name, generate in WALLS.items():
        path = args.output / f"{name}.svg"
        path.write_text(generate())
        print(path)
        if args.jpeg:
            with tempfile.TemporaryDirectory(prefix="schos-wallpaper-") as tmp:
                render_jpeg(path, Path(tmp) / f"{name}.png")


if __name__ == "__main__":
    main()
