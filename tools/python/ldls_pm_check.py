#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# A Linux driver under LDLS across a hibernation, in QEMU (make ldls-pm-check).
#
#   ldls_pm_check.py ISO OVMF_CODE OVMF_VARS LDLSD KO BTF HZ WORKDIR
#
#   1. Boot the ISO with an RTL8139 as the only network card, a blank NVMe
#      disk for swap, and a FAT disk carrying ldlsd, Linux's 8139too.ko and
#      the BTF of the kernel it was built for. Start ldlsd on the card the
#      way /lib/modules/ldls-*.sh scripts do (a pidfile in /run), wait for its
#      interface to answer a ping, swapon, `zzz -Z`. QEMU must power off.
#   2. Start again. The session must come back, with the system-sleep hook
#      `ldls` having had the driver's own .freeze and .restore called -- the
#      same ldlsd, not a restarted one -- and the network answering through it.
#
# docs/architecture/power.md ("Drivers").

import os, re, shutil, subprocess, sys, threading, time

iso, code, vars_src, ldlsd, ko, btf, hz, work = sys.argv[1:9]
os.makedirs(work, exist_ok=True)

img = os.path.join(work, 'ldls-pm.img')
with open(img, 'wb') as f:
    f.truncate(64 << 20)
subprocess.run(['sfdisk', '-q', img], input=b'start=2048, type=c\n', check=True)
part = img + '@@1M'
subprocess.run(['mformat', '-i', part, '-F', '-v', 'LDLSPM', '::'], check=True)
subprocess.run(['mcopy', '-i', part, ldlsd, ko, btf, '::/'], check=True)
kname = os.path.basename(ko)

swap = os.path.join(work, 'swap.img')
with open(swap, 'wb') as f:
    f.truncate(1 << 30)
vars_copy = os.path.join(work, 'ldls-pm-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std', '-serial', 'stdio', '-monitor', 'none',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
       '-device', 'ich9-ahci,id=ahci',
       '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
       '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1',
       '-drive', f'if=none,format=raw,id=hd,file={img}',
       '-device', 'ide-hd,drive=hd,bus=ahci.1',
       '-drive', f'if=none,format=raw,id=sw,file={swap}',
       '-device', 'nvme,drive=sw,serial=swap1',
       '-netdev', 'user,id=n0', '-device', 'rtl8139,netdev=n0']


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
        print(self.text()[-4000:])
        self.p.kill()
        sys.exit(f'ldls-pm-check: FAIL waiting for {pat!r}')

    def send(self, s):
        for c in s:
            self.p.stdin.write(c.encode())
            self.p.stdin.flush()
            time.sleep(0.01)


# Phase 1
vm = VM()
vm.wait(r'Welcome to SchOS', 300)
vm.send('\x1b[B'); time.sleep(0.5); vm.send('\r')
vm.wait(r'schinst. runs Setup', 30)
time.sleep(3)
vm.send('mkdir -p /mnt/g; for d in /dev/sata*p1; do mount -t vfat $d /mnt/g 2>/dev/null && break; done; '
        f'printf \'#\\041/bin/sh\\necho $$ > /run/ldls-test.pid\\n'
        f'exec /mnt/g/ldlsd --hz {hz} /mnt/g/{kname} /mnt/g/btf > /var/log/ldls-test.log 2>&1\\n\' '
        '> /lib/modules/ldls-test.sh; setsid sh /lib/modules/ldls-test.sh < /dev/null > /dev/null 2>&1 & '
        'echo GO-$((40+2))\r')
vm.wait(r'GO-42', 30)
vm.send('i=0; until grep -q "carrying frames" /var/log/ldls-test.log || [ $i -gt 60 ]; do sleep 1; i=$((i+1)); done; '
        'i=0; until ping -c 1 -W 2 10.0.2.2 > /dev/null 2>&1 || [ $i -gt 60 ]; do sleep 1; i=$((i+1)); done; '
        'ping -c 1 -W 2 10.0.2.2 > /dev/null 2>&1 && echo NET1-ok; echo UP-$((40+2))\r')
m = vm.wait(r'(NET1-ok[\r\n]+)?UP-42', 200)
if not m.group(1):
    vm.send('tail -n 30 /var/log/ldls-test.log; echo LOG-$((40+2))\r')
    vm.wait(r'LOG-42', 20)
    print(vm.text()[-4000:])
    vm.p.kill()
    sys.exit('ldls-pm-check: FAIL the driver under LDLS did not carry traffic before hibernating')
vm.send('mkswap /dev/nvme0n1 > /dev/null && swapon /dev/nvme0n1; cat /run/ldls-test.pid; echo SW-$((40+2))\r')
pid1 = vm.wait(r'[\r\n](\d+)[\r\n]+SW-42', 30).group(1)
vm.send('zzz -Z; echo RC=$?; echo AFTER-$((40+2))\r')
t0 = time.time()
while time.time() - t0 < 240 and vm.p.poll() is None:
    time.sleep(0.5)
if vm.p.poll() is None:
    print(vm.text()[-3000:])
    vm.p.kill()
    sys.exit('ldls-pm-check: FAIL the machine did not power off')
print(f'ldls-pm-check: ldlsd {pid1} up, image written; starting again')

# Phase 2
vm = VM()
vm.wait(r'AFTER-42|Welcome to SchOS', 300)
if 'AFTER-42' not in vm.text():
    vm.p.kill()
    sys.exit('ldls-pm-check: FAIL booted normally instead of resuming')
time.sleep(2)
vm.send('cat /run/ldlsd-*.frozen; echo; cat /run/ldlsd-*.resumed; echo; '
        'cat /run/ldls-test.pid; grep "power:" /var/log/ldls-test.log | sed "s/^/PW /"; '
        'i=0; until ping -c 1 -W 2 10.0.2.2 > /dev/null 2>&1 || [ $i -gt 30 ]; do sleep 1; i=$((i+1)); done; '
        'ping -c 1 -W 2 10.0.2.2 > /dev/null 2>&1 && echo NET2-ok; echo END-$((40+2))\r')
m = vm.wait(r'END-42[\r\n]', 120)
t = vm.text()
vm.p.kill()
tail = t[t.rfind('cat /run/ldlsd-'):]
print('\n'.join(l for l in re.split(r'[\r\n]+', tail) if l.startswith('PW ')))
problems = []
answers = re.findall(r'^(ok|none|failed)\s*$', tail, re.M)
if answers[:2] != ['ok', 'ok']:
    problems.append(f'freeze/restore answers were {answers[:2]}, not ok/ok')
if not re.search(rf'[\r\n]{pid1}[\r\n]', tail):
    problems.append('ldlsd was started again rather than restored')
if 'NET2-ok' not in tail:
    problems.append('the network through the LDLS driver did not come back')
for p in problems:
    print('ldls-pm-check: FAIL', p)
print('ldls-pm-check:', 'PASS' if not problems else 'FAIL')
sys.exit(1 if problems else 0)
