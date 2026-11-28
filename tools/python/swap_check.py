#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise swap under memory pressure and across a cold hibernation resume."""

import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path


iso, code, vars_src, probe, work = map(Path, sys.argv[1:6])
work.mkdir(parents=True, exist_ok=True)
swap = work / 'swap.img'
with swap.open('wb') as f:
    f.truncate(1 << 30)

media = work / 'probe.img'
with media.open('wb') as f:
    f.truncate(16 << 20)
subprocess.run(['mformat', '-i', media, '::'], check=True)
subprocess.run(['mcopy', '-i', media, probe, '::swaptest'], check=True)

vars_copy = work / 'vars.fd'
shutil.copyfile(vars_src, vars_copy)
accel = (['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK)
         else ['-cpu', 'qemu64,+rdtscp'])


class VM:
    def __init__(self, name, memory):
        cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', memory, '-smp', '2',
               *accel, '-display', 'none', '-vga', 'std', '-serial', 'stdio',
               '-monitor', 'none',
               '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
               '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
               '-device', 'ich9-ahci,id=ahci',
               '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
               '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1',
               '-drive', f'if=none,format=raw,id=swap,file={swap}',
               '-device', 'nvme,drive=swap,serial=swap1',
               '-drive', f'if=none,format=raw,id=probe,file={media}',
               '-device', 'nvme,drive=probe,serial=probe1']
        self.log = work / (name + '.log')
        self.capture = self.log.open('wb')
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=self.capture,
                                  stderr=subprocess.STDOUT)
        self.mark = 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        self.capture.close()

    def text(self):
        raw = self.log.read_bytes()
        return re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]', b'', raw).decode('utf-8', 'replace')

    def expect(self, pattern, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            tail = self.text()[self.mark:]
            match = re.search(pattern, tail)
            if match:
                self.mark += match.end()
                return match
            if self.p.poll() is not None or re.search(r'swap-test: (?:[^\r\n]*failed|data mismatch)', tail):
                break
            time.sleep(0.25)
        raise RuntimeError(f'waiting for {pattern!r}\n{self.text()[-4000:]}')

    def send(self, command):
        for char in command:
            self.p.stdin.write(char.encode())
            self.p.stdin.flush()
            time.sleep(0.008)

    def boot(self):
        self.expect(r'Welcome to SchOS', 300)
        self.send('\x1b[B')
        time.sleep(0.5)
        self.send('\r')
        self.expect(r'schinst. runs Setup', 60)
        time.sleep(2)
        self.send('mkdir -p /mnt/swapcheck && mount -t vfat -o ro /dev/nvme1n1 /mnt/swapcheck'
                  ' && cp /mnt/swapcheck/swaptest /tmp/swaptest && chmod +x /tmp/swaptest'
                  ' && umount /mnt/swapcheck'
                  ' && mkswap /dev/nvme0n1 > /dev/null && swapon /dev/nvme0n1'
                  ' && echo READY-$((40+2))\r')
        self.expect(r'READY-42', 90)


try:
    with VM('pressure', '512M') as vm:
        vm.boot()
        vm.send('/tmp/swaptest /dev/nvme0n1\r')
        print(vm.expect(r'swap-test: verified [^\r\n]+', 300).group(0), flush=True)
        vm.expect(r'swap-test: PASS', 90)
    with swap.open('wb') as f:
        f.truncate(1 << 30)
    shutil.copyfile(vars_src, vars_copy)
    with VM('hibernate', '2G') as vm:
        vm.boot()
        vm.send('/tmp/swaptest hibernate\r')
        vm.expect(r'swap-test: pages on disk, hibernating', 60)
        if vm.p.wait(timeout=150) != 0:
            raise RuntimeError(f'QEMU exited during hibernation\n{vm.text()[-4000:]}')
    with VM('resume', '2G') as vm:
        vm.expect(r'schos: a hibernated session was found', 150)
        vm.expect(r'swap-test: PASS', 150)
except (RuntimeError, subprocess.TimeoutExpired) as error:
    sys.exit(f'swap-check: FAIL {error}')
print('swap-check: PASS')
