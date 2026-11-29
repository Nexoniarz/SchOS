#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Linux's e1000e driver, in LKL, in a SchOS process, in QEMU (make lkl-pci-check).
#
#   lkl_pci_check.py ISO OVMF_CODE OVMF_VARS LKL_PCI WORKDIR
#
# QEMU's e1000e (8086:10d3) on user networking. SchOS's own e1000 driver
# takes it at boot; lkl-pci (ports/lkl) claims it from that driver, boots
# Linux on it, and pings QEMU's gateway through Linux's driver and Linux's
# network stack -- config space, BARs, DMA and interrupts all through
# /dev/pci. The tool rides on a second disk, a FAT partition, so the ISO is
# not rebuilt for it.

import atexit, os, re, shutil, subprocess, sys, tempfile, threading, time

iso, code, vars_src, tool, work = sys.argv[1:6]
os.makedirs(work, exist_ok=True)
img = os.path.join(work, 'lkl-pci.img')
files = [tool]
# A firmware file, put where a distribution's package would put it
# (/lib/firmware/...) and asked for through Linux's test_firmware: Linux's
# request_firmware() reads it from SchOS (patch 0006).
fw = os.path.join(work, 'firmware')
os.makedirs(os.path.join(fw, 'schos'), exist_ok=True)
with open(os.path.join(fw, 'schos', 'check.bin'), 'wb') as f:
    f.write(b'lkl-pci-check firmware\n' * 100)
# And one compressed, the way Alpine and Arch ship theirs (NAME.fw.zst):
# Linux asks for NAME.zst and unpacks it itself.
with open(os.path.join(fw, 'schos', 'zcheck.bin'), 'wb') as f:
    f.write(b'lkl-pci-check compressed firmware\n' * 300)
subprocess.run(['zstd', '-q', '--rm', '-f', os.path.join(fw, 'schos', 'zcheck.bin')],
               check=True)
files.append(fw)
with open(img, 'wb') as f:
    f.truncate(os.stat(tool).st_size + (64 << 20))
subprocess.run(['sfdisk', '-q', img], input=b'start=2048, type=c\n', check=True)
part = img + '@@1M'
subprocess.run(['mformat', '-i', part, '-F', '-v', 'LKLPCI', '::'], check=True)
subprocess.run(['mcopy', '-s', '-i', part, *files, '::/'], check=True)

sockdir = tempfile.mkdtemp(prefix='lkl')       # a socket path must be under 108 bytes
qsock = os.path.join(sockdir, 'qmp')
vars_copy = os.path.join(work, 'lkl-pci-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std',
       '-netdev', 'user,id=n0', '-device', 'e1000e,netdev=n0,addr=0b.0',
       '-serial', 'stdio', '-monitor', 'none',
       '-qmp', f'unix:{qsock},server=on,wait=off',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
       '-device', 'ich9-ahci,id=ahci',
       '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
       '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1',
       '-drive', f'if=none,format=raw,id=hd,file={img}',
       '-device', 'ide-hd,drive=hd,bus=ahci.1']

p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def cleanup():
    if p.poll() is None:
        p.kill()
    p.wait()
    shutil.rmtree(sockdir)


atexit.register(cleanup)
buf = bytearray()
lock = threading.Lock()


def reader():
    while True:
        b = p.stdout.read1(4096)
        if not b:
            return
        with lock:
            buf.extend(b)


threading.Thread(target=reader, daemon=True).start()
mark = 0


def text():
    with lock:
        raw = bytes(buf)
    return re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]', b'', raw).decode('utf-8', 'replace')


def expect(pat, timeout):
    global mark
    t0 = time.time()
    while time.time() - t0 < timeout:
        m = re.search(pat, text()[mark:])
        if m:
            mark += m.end()
            return m
        if p.poll() is not None:
            break
        time.sleep(0.2)
    print(text()[-4000:])
    p.kill()
    sys.exit(f'lkl-pci-check: FAIL waiting for {pat!r}')


def send(s):
    for ch in s:
        p.stdin.write(ch.encode())
        p.stdin.flush()
        time.sleep(0.02)


expect(r'Welcome to SchOS', 300)
send('\x1b[B')
time.sleep(0.5)
send('\r')                                   # Shell
expect(r'schinst. runs Setup', 30)
time.sleep(2)
send('mkdir -p /mnt/g; for d in /dev/sata*p1; do mount -t vfat $d /mnt/g 2>/dev/null && break; done; '
     'cd /mnt/g; ls; echo MNT-$((40+2))\r')
expect(r'MNT-42', 30)
start = mark
send('mkdir -p /lib/firmware/schos && cp firmware/schos/* /lib/firmware/schos/; '
     './lkl-pci -t 2 -f schos/check.bin,schos/zcheck.bin -n 10.0.2.15/24,10.0.2.2,10.0.2.2 8086:10d3 2>&1; echo LKLPCI-$?\r')
result = expect(r'LKLPCI-(\d+)', 240)
trace = text()[start:mark]
with open(os.path.join(work, 'run.log'), 'w') as f:
    f.write(trace)
print(trace[-6000:])
assert 'e1000e' in trace, 'Linux never got to the e1000e driver'
assert re.search(r'reply from 10\.0\.2\.2', trace), 'no ping answered through Linux\'s driver'
assert re.search(r'lkl-pci: firmware /lib/firmware/schos/check\.bin \(2 KB\)', trace), \
    'Linux never read the firmware file from SchOS\'s /lib/firmware'
assert 'request_firmware(schos/check.bin): ok' in trace, \
    'request_firmware() failed in Linux'
assert re.search(r'lkl-pci: firmware /lib/firmware/schos/zcheck\.bin\.zst', trace), \
    'Linux did not look for the .zst firmware'
assert 'request_firmware(schos/zcheck.bin): ok' in trace, \
    'a zstd-compressed firmware file did not load'
assert 'test_firmware: loaded: 10200' in trace, \
    'the compressed firmware did not unpack to its real size'
print('lkl-pci passed: Linux\'s e1000e drove the device and answered a ping;'
      ' firmware reached Linux\'s /lib/firmware')
