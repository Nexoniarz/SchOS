#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write the extent a chainloader uses to read the kernel from the ISO's ESP."""

import re
import struct
import subprocess
import sys
from pathlib import Path


esp, kernel, extent = map(Path, sys.argv[1:])
layout = subprocess.check_output(
    ['mshowfat', '-i', str(esp), '::/schos/kernel'], text=True)
clusters = re.fullmatch(r'<(\d+)(?:-(\d+))?>', layout.partition(' ')[2].strip())
if clusters is None:
    sys.exit('mkiso: the kernel is not contiguous in the EFI boot image')
first = int(clusters[1])
last = int(clusters[2] or first)
size = kernel.stat().st_size

with esp.open('rb') as image, kernel.open('rb') as source:
    bpb = image.read(512)
    sectors_per_cluster = bpb[13]
    sector, = struct.unpack_from('<H', bpb, 11)
    reserved, fats, root_entries = struct.unpack_from('<HBH', bpb, 14)
    fat_sectors, = struct.unpack_from('<H', bpb, 22)
    if (sector != 512 or not sectors_per_cluster or not reserved or not fats
            or not root_entries or not fat_sectors or bpb[510:] != b'\x55\xaa'):
        sys.exit('mkiso: incompatible EFI boot image geometry')
    data_start = reserved + fats * fat_sectors + (root_entries * 32 + sector - 1) // sector
    cluster_size = sector * sectors_per_cluster
    offset = data_start * sector + (first - 2) * cluster_size
    if first < 2 or last < first or not (0 < size <= (last - first + 1) * cluster_size):
        sys.exit('mkiso: invalid kernel extent')
    image.seek(offset)
    while (block := source.read(1 << 20)):
        if image.read(len(block)) != block:
            sys.exit('mkiso: kernel extent does not match the original')

extent.write_bytes(struct.pack('<8sQQ', b'SCHISO01', offset, size))
