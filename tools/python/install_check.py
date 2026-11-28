#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The installer, end to end, in QEMU (make install-check):
#
#   1. Boot schos.iso with a blank 8 GB SATA disk, choose Shell on the welcome
#      screen, and install with `schinst --auto` over the serial line -- from
#      /dev/liveimg, the live image as built (docs/architecture/sip.md).
#   2. Boot the disk alone -- no ISO -- log in as the account the install made,
#      and check the host name, the root device, the groups and `su`.
#
#   install_check.py ISO OVMF_CODE OVMF_VARS WORKDIR [SIP]
#
# The serial line is the console, so the test reads what a person would see.
# About two minutes with KVM. Markers are computed ($((40+2))) so a line's own
# echo never matches what is being waited for.

import os, re, subprocess, sys, threading, time

iso, code, vars_src, work = sys.argv[1:5]
sip = sys.argv[5] if len(sys.argv) == 6 else None
os.makedirs(work, exist_ok=True)
disk = os.path.join(work, 'install-target.img')
vars_copy = os.path.join(work, 'install-vars.fd')
with open(disk, 'wb') as f:
    f.truncate(8 << 30)
with open(vars_src, 'rb') as a, open(vars_copy, 'wb') as b:
    b.write(a.read())

if sip:
    media = os.path.join(work, 'packages.img')
    sectors = (os.path.getsize(sip) // (1 << 20) + 16) * 2048
    with open(media, 'wb') as f:
        f.truncate(sectors * 512)
    subprocess.run(['mformat', '-i', media, '-h', '64', '-s', '32',
                    '-T', str(sectors), '::'], check=True)
    subprocess.run(['mcopy', '-i', media, sip, '::schos.sip'], check=True)

accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []


def boot(with_iso):
    cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
           '-display', 'none', '-vga', 'std', '-serial', 'stdio', '-monitor', 'none',
           '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
           '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
           '-device', 'ich9-ahci,id=ahci',
           '-drive', f'if=none,format=raw,id=hd,file={disk}',
           '-device', 'ide-hd,drive=hd,bus=ahci.0,bootindex=2']
    if with_iso:
        cmd += ['-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
                '-device', 'ide-cd,drive=cd,bus=ahci.1,bootindex=1']
    if with_iso and sip:
        cmd += ['-drive', f'if=none,format=raw,readonly=on,id=sip,file={media}',
                '-device', 'nvme,drive=sip,serial=package']
    return VM(cmd)


class VM:
    def __init__(self, cmd):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.buf = bytearray()
        self.mark = 0
        self.lock = threading.Lock()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                return
            with self.lock:
                self.buf.extend(b)

    def text(self):
        with self.lock:
            raw = bytes(self.buf)
        return re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]', b'', raw).decode('utf-8', 'replace')

    def expect(self, pat, timeout):
        t0 = time.time()
        while time.time() - t0 < timeout:
            m = re.search(pat, self.text()[self.mark:])
            if m:
                self.mark += m.end()
                return m
            if self.p.poll() is not None:
                break
            time.sleep(0.2)
        tail = self.text()[-2000:]
        self.p.kill()
        sys.exit(f'install-check: FAIL waiting for {pat!r}\n--- serial tail ---\n{tail}')

    def send(self, s, delay=0.03):
        for ch in s:
            self.p.stdin.write(ch.encode())
            self.p.stdin.flush()
            time.sleep(delay)

    def line(self, s):
        self.send(s + '\r')

    def stop(self):
        self.p.kill()
        self.p.wait()


t0 = time.time()
print(f'install-check: installing from {sip or "the ISO"}', flush=True)
vm = boot(True)
vm.expect(r'Welcome to SchOS', 300)
vm.send('\x1b[B', 0)
time.sleep(0.5)
vm.send('\r', 0)                                      # Shell
vm.expect(r'schinst. runs Setup', 30)
time.sleep(2)
if sip:
    vm.line('mkdir -p /mnt/pkg && mount -t vfat -o ro /dev/nvme0n1 /mnt/pkg && echo SIP-$((40+2))')
    vm.expect(r'SIP-42', 60)
    # Verify a missing explicit package fails before Setup inspects any disk.
    vm.line('schinst --auto --disk sata0 --root-password test --yes --sip /mnt/pkg/missing.sip; echo BAD-$?')
    vm.expect(r'BAD-1', 60)
vm.line('schinst --auto --disk sata0 --hostname checkbox --root-password rootpw '
        '--user tester --full-name "Test User" --user-password userpw --yes'
        # No path: Setup has to find the package on the mounted volume itself.
        + (' --source package' if sip else '') + '; echo RC-$((40+2))-$?')
source = '/mnt/pkg/schos.sip' if sip else '/dev/liveimg'
vm.expect(rf'schinst: installing from {re.escape(source)}', 60)
m = vm.expect(r'RC-42-(\d+)', 900)
if m.group(1) != '0':
    tail = vm.text()[-2500:]
    vm.stop()
    sys.exit(f'install-check: FAIL schinst exited {m.group(1)}\n{tail}')
vm.line('sync; echo SYNC-$((40+2))')
vm.expect(r'SYNC-42', 60)
vm.stop()
print(f'install-check: installed ({time.time() - t0:.0f}s); booting the disk')

vm = boot(False)
vm.expect(r'checkbox login:', 300)
vm.line('tester')
vm.expect(r'Password:', 30)
vm.line('userpw')
vm.expect(r'tester@checkbox', 60)
time.sleep(1)
vm.line('id; tail -1 /proc/mounts; echo ID-$((40+2))')
m = vm.expect(r'(uid=1000\(tester\)[^\n]*)\n(/dev/\S+) / schfs[^\n]*\n[^\n]*ID-42', 60)
ident, root = m.group(1), m.group(2)
problems = []
if 'gid=1000(tester)' not in ident:
    problems.append(f'the account has no group of its own: {ident}')
if '10(wheel)' not in ident:
    problems.append(f'the account is not in wheel: {ident}')
if not root.startswith('/dev/sata0p'):
    problems.append(f'the root is {root}, not the installed partition')
vm.line('su -c "id -u; echo SU-$((40+2))"')
vm.expect(r'Password:', 30)
vm.line('rootpw')
m = vm.expect(r'(\d+)\s+SU-42', 60)
if m.group(1) != '0':
    problems.append('su did not make the account root')
vm.stop()

if problems:
    sys.exit('install-check: FAIL\n  ' + '\n  '.join(problems))
os.unlink(disk)
print(f'install-check: passed in {time.time() - t0:.0f}s '
      f'(installed system booted from {root}, {ident.split()[0]})')
