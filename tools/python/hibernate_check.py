#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Hibernation, end to end, in QEMU (make hibernate-check):
#
#   1. Boot the ISO with a blank NVMe disk, a USB keyboard, HD audio, AC'97,
#      an RTL8139 and a virtio GPU; mkswap and swapon the disk; put a
#      system-sleep hook in place; start a counter in the background;
#      `zzz -Z`. QEMU must power off.
#   2. Start QEMU again from nothing, same disks. The loader must find the
#      image and resume it: the shell finishes the command line it was in,
#      the counter carries on, the swap area is still on, the USB keyboard is
#      enumerated again, the network answers, every driver says it resumed,
#      audio plays, and the hook ran before and after.
#
#   hibernate_check.py ISO OVMF_CODE OVMF_VARS WORKDIR
#
# docs/architecture/power.md says how it works.

import json, os, re, shutil, socket, subprocess, sys, tempfile, threading, time

iso, code, vars_src, work = sys.argv[1:5]
os.makedirs(work, exist_ok=True)
swap = os.path.join(work, 'swap.img')
vars_copy = os.path.join(work, 'hib-vars.fd')
with open(swap, 'wb') as f:
    f.truncate(1 << 30)
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std', '-serial', 'stdio', '-monitor', 'none',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
       '-device', 'ich9-ahci,id=ahci',
       '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
       '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1',
       '-drive', f'if=none,format=raw,id=sw,file={swap}',
       '-device', 'nvme,drive=sw,serial=swap1',
       '-device', 'qemu-xhci,id=xh', '-device', 'usb-kbd,bus=xh.0',
       # The drivers with resume hooks besides the disks and USB: HD audio,
       # AC'97, a second NIC and the virtio GPU.
       '-audiodev', 'none,id=snd',
       '-device', 'intel-hda', '-device', 'hda-duplex,audiodev=snd',
       '-device', 'AC97,audiodev=snd',
       '-netdev', 'user,id=n2', '-device', 'rtl8139,netdev=n2',
       '-device', 'virtio-gpu-pci']


class VM:
    def __init__(self):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.buf = bytearray()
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

    def wait(self, pat, t):
        t0 = time.time()
        while time.time() - t0 < t:
            m = re.search(pat, self.text())
            if m:
                return m
            if self.p.poll() is not None:
                break
            time.sleep(0.2)
        print(self.text()[-3000:])
        self.p.kill()
        sys.exit(f'hibernate-check: FAIL waiting for {pat!r}')

    def send(self, s):
        for c in s:
            self.p.stdin.write(c.encode())
            self.p.stdin.flush()
            time.sleep(0.01)


def lines(t, keys):
    return '\n'.join(l for l in re.split(r'[\r\n]+', t) if any(k in l for k in keys))


# Phase 1
vm = VM()
vm.wait(r'Welcome to SchOS', 300)
vm.send('\x1b[B'); time.sleep(0.5); vm.send('\r')
vm.wait(r'schinst. runs Setup', 30)
time.sleep(3)
vm.send('mkswap /dev/nvme0n1 > /dev/null && swapon /dev/nvme0n1; cat /sys/power/state; echo SW-$((40+2))\r')
m = vm.wait(r'(freeze mem[^\r\n]*)[\r\n]+SW-42', 60)
if 'disk' not in m.group(1):
    vm.p.kill()
    sys.exit('hibernate-check: FAIL "disk" not offered with a swap area on')
vm.send('(i=0; while :; do i=$((i+1)); echo $i > /tmp/count; sleep 1; done) & '
        'echo before > /tmp/mark; sleep 3; echo BG-$((40+2))\r')
vm.wait(r'BG-42', 30)
vm.send('mkdir -p /etc/systemd/system-sleep; '
        'printf \'#\\041/bin/sh\\necho "$1 $2 $SYSTEMD_SLEEP_ACTION" >> /tmp/hooks\\n\' '
        '> /etc/systemd/system-sleep/zz-test; chmod +x /etc/systemd/system-sleep/zz-test; '
        'echo HK-$((40+2))\r')
vm.wait(r'HK-42', 30)
vm.send('zzz -Z; echo RC=$?; cat /tmp/mark; echo AFTER-$((40+2))\r')
t0 = time.time()
while time.time() - t0 < 240 and vm.p.poll() is None:
    time.sleep(0.5)
t1 = vm.text()
print(lines(t1, ('PM:',)))
if vm.p.poll() is None:
    vm.p.kill()
    sys.exit('hibernate-check: FAIL the machine did not power off')
print(f'hibernate-check: image written, off after {time.time() - t0:.0f}s; starting again')

# Phase 2
vm = VM()
vm.wait(r'AFTER-42|Welcome to SchOS', 300)
t = vm.text()
print(lines(t, ('schos: a hib', 'schos: image', 'cannot be resumed', 'PM:', 'pci:', 'RC=')))
if 'AFTER-42' not in t:
    vm.p.kill()
    sys.exit('hibernate-check: FAIL booted normally instead of resuming')
time.sleep(2)
vm.send('a=$(cat /tmp/count); sleep 3; b=$(cat /tmp/count); echo "count $a $b"; '
        'grep -c nvme0n1 /proc/swaps; lsusb | grep -c Keyboard; '
        'ping -c 1 -W 3 10.0.2.2 > /dev/null && echo net-ok; echo END-$((40+2))\r')
m = vm.wait(r'count (\d+) (\d+)[\r\n]+(\d+)[\r\n]+(\d+)[\r\n]+(net-ok[\r\n]+)?END-42', 60)
vm.send('dmesg | grep -E "resumed|does not support resume|did not come back" | sed "s/^/DM /"; '
        'tr "\\n" "," < /tmp/hooks; echo; timeout 10 tone 440 1 > /dev/null 2>&1 && echo tone-ok; '
        'echo FIN-$((40+2))\r')
m2 = vm.wait(r'FIN-42[\r\n]', 60)
t2 = vm.text()
vm.p.kill()
dm = [l for l in re.split(r'[\r\n]+', t2) if l.startswith('DM ')]
print('\n'.join(dm))
problems = []
if not re.search(r'RC=0[\r\n]+before', t):
    problems.append('the shell did not carry on with its command line')
if int(m.group(2)) <= int(m.group(1)):
    problems.append('the background program is not running')
if m.group(3) != '1':
    problems.append('the swap area is not on after the resume')
if m.group(4) != '1':
    problems.append('the USB keyboard did not come back')
if not m.group(5):
    problems.append('the network did not come back')
for drv in ('hda', 'ac97', 'virtio-gpu', 'rtl8139'):
    if not any(l.startswith(f'DM {drv}: resumed') or f'{drv}: resumed' in l for l in dm):
        problems.append(f'{drv} did not say it resumed')
for l in dm:
    if 'does not support resume' in l or 'did not come back' in l:
        problems.append(l[3:].strip())
if 'pre hibernate ,post hibernate hibernate,' not in t2:
    problems.append('the system-sleep hook did not run before and after')
if 'tone-ok' not in t2:
    problems.append('audio did not play after the resume')
for p in problems:
    print('hibernate-check: FAIL', p)
print('hibernate-check:', 'PASS' if not problems else 'FAIL')
sys.exit(1 if problems else 0)
