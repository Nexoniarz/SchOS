#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run Linux's virtio-gpu stack under LDLS, in QEMU (make ldls-gpu-run).
#
#   ldls_gpu_run.py ISO OVMF_CODE OVMF_VARS LDLSD MODULE_DIR WORKDIR [timeout]
#
# The ISO boots with two displays: -vga std, which keeps the console, and a
# virtio-gpu-pci, which the kernel's own virtio-gpu driver hands over to
# userspace when asked (vgpu_release). ldlsd and the module set ride on a second
# disk, a FAT partition, so an iteration rebuilds ldlsd and that disk -- not the
# ISO. The module set is the directory `make ldls-stage-gpu LDLS_GPU=virtio_gpu`
# makes: the modules, modules.list in load order, and the kernel's raw BTF.
#
# Prints the whole of ldlsd's output. Exits 0 when ldlsd ran to the end,
# whatever it said; reading what it said is the point.

import os, re, shutil, subprocess, sys, threading, time

iso, code, vars_src, ldlsd, mdir, work = sys.argv[1:7]
limit = int(sys.argv[7]) if len(sys.argv) > 7 else 240
os.makedirs(work, exist_ok=True)

# The second disk: MBR, one FAT32 partition (type 0x0c) at 1 MiB. Built with
# sfdisk and mtools, no root needed.
img = os.path.join(work, 'ldls-gpu.img')
with open(img, 'wb') as f:
    f.truncate(64 << 20)
subprocess.run(['sfdisk', '-q', img], input=b'start=2048, type=c\n', check=True)
part = img + '@@1M'
subprocess.run(['mformat', '-i', part, '-F', '-v', 'LDLSGPU', '::'], check=True)
mods = open(os.path.join(mdir, 'modules.list')).read().strip()
files = [ldlsd, os.path.join(mdir, 'btf')] + [os.path.join(mdir, m) for m in mods.split(',')]
subprocess.run(['mcopy', '-i', part, *files, '::/'], check=True)

import tempfile
sockdir = tempfile.mkdtemp(prefix='ldls')       # a socket path must be under 108 bytes
qsock = os.path.join(sockdir, 'qmp')
vars_copy = os.path.join(work, 'ldls-gpu-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std', '-device', 'virtio-gpu-pci,id=vgpu',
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
    sys.exit(f'ldls-gpu-run: FAIL waiting for {pat!r}')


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
start = len(text())
send(f'./ldlsd --hz 250 --fb-selftest --trace {",".join("/mnt/g/" + m for m in mods.split(","))} /mnt/g/btf > /tmp/ldls.log 2>&1 & '
     'sleep 1; for i in $(seq 1 60); do grep -q "probe returned" /tmp/ldls.log && break; sleep 1; done; '
     'sleep 6; cat /tmp/ldls.log; echo LDLS-RC-$((40+2))-0\r')
expect(r'LDLS-RC-42-(\d+)', limit)
print(text()[start:])


def qmp(cmds):
    import json, socket
    s = socket.socket(socket.AF_UNIX)
    s.connect(qsock)
    f = s.makefile('rw')
    f.readline()
    out = []
    for c in [{'execute': 'qmp_capabilities'}] + cmds:
        f.write(json.dumps(c) + '\n'); f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                out.append(r); break
    s.close()
    return out


shot = os.path.join(work, 'virtio-gpu.ppm')
print('--- screendump of the virtio-gpu:', qmp([{'execute': 'screendump',
      'arguments': {'filename': shot, 'device': 'vgpu'}}])[-1], shot)
send('dmesg | tail -n 8; echo DM-$((40+2))\r')
expect(r'DM-42', 30)
p.kill()
