#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the shared ESP and boot all three views of the compact ISO in QEMU."""
import concurrent.futures
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import time

iso, firmware, vars_source, work = (Path(arg).resolve() for arg in sys.argv[1:5])
work.mkdir(parents=True, exist_ok=True)
tree = work / 'iso-tree'
tree.mkdir(exist_ok=True)
report = subprocess.check_output(
    ['xorriso','-indev',iso,'-report_el_torito','plain','-report_system_area','plain',
     '-find','/','-type','f','-exec','report_lba','--'], text=True, stderr=subprocess.STDOUT)
(work / 'layout.txt').write_text(report)
eltorito = re.search(r'^El Torito boot img\s*:\s+1\s+UEFI\s+.*\s(\d+)$', report, re.M)
partition = re.search(r'^GPT partition path\s*:\s*(\d+)\s+/boot/efiboot.img$', report, re.M)
assert eltorito and partition, report
esp = re.search(rf'^GPT start and size\s*:\s*{partition[1]}\s+(\d+)\s+(\d+)$',
                report, re.M)
assert esp and int(esp[1]) == 4 * int(eltorito[1]), report
assert "'/schos/kernel'" not in report, report
subprocess.run(['xorriso','-osirrox','on','-overwrite','on','-indev',iso,
                '-extract','/EFI', tree / 'EFI', '-extract','/boot', tree / 'boot'],
               check=True, stdout=subprocess.DEVNULL)
assert not (tree / 'schos/kernel').exists()

# A regular EFI filesystem containing only the files a chainloader exposes.
# This exercises the extent reader without requiring a Ventoy installation.
chain = work / 'chainloader.img'
start = 2048
sectors = (iso.stat().st_size // (1 << 20) + 16) * 2048
with chain.open('wb') as f:
    f.truncate((start + sectors) * 512)
subprocess.run(['sfdisk', '--quiet', '--label', 'dos', chain],
               input=f'start={start}, size={sectors}, type=ef\n', text=True, check=True)
fat = f'{chain}@@{start * 512}'
subprocess.run(['mformat', '-i', fat, '-F', '-h', '255', '-s', '63',
                '-H', str(start), '-T', str(sectors), '::'], check=True)
subprocess.run(['mcopy', '-s', '-i', fat, tree / 'EFI', tree / 'boot', '::/'], check=True)

accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else ['-cpu','qemu64,+rdtscp']

def boot(name, disk):
    vars_copy = work / (name + '.fd')
    log = work / (name + '.log')
    shutil.copyfile(vars_source, vars_copy)
    args = ['qemu-system-x86_64','-machine','q35','-m','1G','-smp','2', *accel,
            '-display','none','-serial',f'file:{log}','-monitor','none',
            '-drive',f'if=pflash,format=raw,unit=0,readonly=on,file={firmware}',
            '-drive',f'if=pflash,format=raw,unit=1,file={vars_copy}', *disk]
    with subprocess.Popen(args) as qemu:
        try:
            end = time.monotonic() + 90
            while time.monotonic() < end and qemu.poll() is None:
                if log.exists() and b'SchOS is running from the installation medium' in log.read_bytes():
                    if name == 'chainloader-tree':
                        assert b'loading the kernel from the ISO boot image' in log.read_bytes()
                    print(f'{name} boot passed', flush=True)
                    return
                time.sleep(0.25)
            raise RuntimeError(f'{name}: {log.read_text(errors="replace")[-1500:]}')
        finally:
            if qemu.poll() is None:
                qemu.terminate()

with concurrent.futures.ThreadPoolExecutor() as pool:
    tests = [
        pool.submit(boot, 'optical', ['-device','ich9-ahci,id=ahci',
                    '-drive',f'if=none,format=raw,media=cdrom,id=disk,file={iso}',
                    '-device','ide-cd,drive=disk,bus=ahci.0,bootindex=1']),
        pool.submit(boot, 'usb', ['-device','qemu-xhci,id=xhci',
                    '-drive',f'if=none,format=raw,snapshot=on,id=disk,file={iso}',
                    '-device','usb-storage,drive=disk,bootindex=1']),
        pool.submit(boot, 'chainloader-tree', ['-device','qemu-xhci,id=xhci',
                    '-drive',f'if=none,format=raw,snapshot=on,id=disk,file={chain}',
                    '-device','usb-storage,drive=disk,bootindex=1']),
    ]
    for test in tests:
        test.result()
