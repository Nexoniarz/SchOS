#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The boot display handed to a userspace driver, in QEMU (make boot-display-check).
#
#   boot_display_check.py ISO OVMF_CODE OVMF_VARS TOOLS_DIR WORKDIR
#
# Runs tools/boot_display_test.c on SchOS: claiming the firmware framebuffer's
# GPU is refused while anything still maps the framebuffer -- including a
# mapping a child inherited -- and allowed once nothing does, after which the
# framebuffer and the fallback DRM node say ENODEV. It is what a GPU driver run
# in a process (LKL's, docs/plan/gpu.md) depends on. The test rides on a second
# disk, a FAT partition, so the ISO is not rebuilt for it.

import atexit, os, re, shutil, subprocess, sys, tempfile, threading, time

iso, code, vars_src, tdir, work = sys.argv[1:6]
os.makedirs(work, exist_ok=True)
img = os.path.join(work, 'boot-display.img')
files = [os.path.join(tdir, 'boot-display-test')]
with open(img, 'wb') as f:
    f.truncate(64 << 20)
subprocess.run(['sfdisk', '-q', img], input=b'start=2048, type=c\n', check=True)
part = img + '@@1M'
subprocess.run(['mformat', '-i', part, '-F', '-v', 'BOOTDISP', '::'], check=True)
subprocess.run(['mcopy', '-i', part, *files, '::/'], check=True)

sockdir = tempfile.mkdtemp(prefix='bdc')       # a socket path must be under 108 bytes
qsock = os.path.join(sockdir, 'qmp')
vars_copy = os.path.join(work, 'boot-display-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std',
       '-device', 'secondary-vga,addr=0a.0',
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
    sys.exit(f'boot-display-check: FAIL waiting for {pat!r}')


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
send('timeout 30 ./boot-display-test; echo HANDOFF-$?\r')
result = expect(r'HANDOFF-(\d+)', 45)
assert result[1] == '0', text()[start:mark]
print('Boot display handoff passed, including inherited framebuffer mappings')
