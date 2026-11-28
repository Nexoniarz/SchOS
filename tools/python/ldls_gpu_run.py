#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run Linux's virtio-gpu stack under LDLS, in QEMU (make ldls-gpu-run).
#
#   ldls_gpu_run.py ISO OVMF_CODE OVMF_VARS LDLSD INPUT_DIR WORKDIR [timeout] [mode]
#
# The ISO boots with two displays: -vga std, which keeps the console, and a
# virtio-gpu-pci, which the kernel's own virtio-gpu driver hands over to
# userspace when asked (vgpu_release). ldlsd and the module set ride on a second
# disk, a FAT partition, so an iteration rebuilds ldlsd and that disk -- not the
# ISO. The module set is the directory `make ldls-stage-gpu LDLS_GPU=virtio_gpu`
# makes: the modules, modules.list in load order, and the kernel's raw BTF.
#
# With --dual, bind a second device in a separate process, verify that both
# are claimed while running, and check the framebuffer on each output. A
# spare display must remain unbound.
# With --amdgpu-init, verify the AMDGPU stack reaches PCI matching on a VM
# without an AMD GPU. This exercises module initialization and its failure
# paths while keeping the firmware console on QEMU's VGA device.
# With --boot-display-check, INPUT_DIR supplies the native boot-display-test.

import atexit, os, re, shutil, subprocess, sys, threading, time

iso, code, vars_src, ldlsd, mdir, work = sys.argv[1:7]
modes = ("--dual", "--amdgpu-init", "--boot-display-check")
args = [arg for arg in sys.argv[7:] if arg not in modes]
limit = int(args[0]) if args else 240
dual = "--dual" in sys.argv[7:]
amdgpu_init = "--amdgpu-init" in sys.argv[7:]
boot_display = "--boot-display-check" in sys.argv[7:]
if sum((dual, amdgpu_init, boot_display)) > 1:
    sys.exit("ldls-gpu-run: choose one test mode")
os.makedirs(work, exist_ok=True)

# The second disk: MBR, one FAT32 partition (type 0x0c) at 1 MiB. Built with
# sfdisk and mtools, no root needed.
img = os.path.join(work, 'ldls-gpu.img')
if boot_display:
    files = [ldlsd, os.path.join(mdir, 'boot-display-test')]
else:
    with open(os.path.join(mdir, 'modules.list')) as manifest:
        mods = manifest.read().strip()
    files = [ldlsd, os.path.join(mdir, 'btf')] + [os.path.join(mdir, m) for m in mods.split(',')]
with open(img, 'wb') as f:
    f.truncate(max(64 << 20, sum(os.stat(path).st_size for path in files) + (16 << 20)))
subprocess.run(['sfdisk', '-q', img], input=b'start=2048, type=c\n', check=True)
part = img + '@@1M'
subprocess.run(['mformat', '-i', part, '-F', '-v', 'LDLSGPU', '::'], check=True)
subprocess.run(['mcopy', '-i', part, *files, '::/'], check=True)

import tempfile
sockdir = tempfile.mkdtemp(prefix='ldls')       # a socket path must be under 108 bytes
qsock = os.path.join(sockdir, 'qmp')
vars_copy = os.path.join(work, 'ldls-gpu-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std',
       *([] if amdgpu_init or boot_display else ['-device', 'virtio-gpu-pci,id=vgpu,addr=08.0']),
       *(['-device', 'virtio-gpu-pci,id=vgpu2,addr=09.0'] if dual else []),
       *(['-device', 'secondary-vga,addr=0a.0'] if dual or boot_display else []),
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
if boot_display:
    start = mark
    send('timeout 30 ./boot-display-test; echo HANDOFF-$?\r')
    result = expect(r'HANDOFF-(\d+)', 45)
    assert result[1] == '0', text()[start:mark]
    start = mark
    send('./ldlsd --list-gpus; echo GPU-LIST-$((40+2))\r')
    expect(r'GPU-LIST-42', 30)
    trace = text()[start:mark]
    assert re.search(r'^0000:00:01\.0 .*boot-display driver=unbound$', trace, re.M), trace
    assert re.search(r'^0000:00:0a\.0 .*driver=unbound$', trace, re.M), trace
    print('Boot display handoff passed, including inherited framebuffer mappings')
    sys.exit(0)

modules = ",".join("/mnt/g/" + m for m in mods.split(","))
if amdgpu_init:
    start = mark
    send(f'./ldlsd --hz 250 {modules} /mnt/g/btf; echo AMDGPU-$?\r')
    result = expect(r'AMDGPU-(\d+)', limit)
    trace = text()[start:mark]
    with open(os.path.join(work, 'amdgpu-init.log'), 'w') as log:
        log.write(trace)
    assert result[1] == '78', trace[-3000:]
    assert re.search(r'amdgpu\.ko\n.*init_module returned 0.*driver +"amdgpu"', trace, re.S), trace[-3000:]
    assert 'no available PCI device matches the driver' in trace, trace[-3000:]
    send('./ldlsd --list-gpus; echo GPU-LIST-$((40+2))\r')
    start = mark
    expect(r'GPU-LIST-42', 30)
    assert re.search(r'^\S+ 1234:1111 .*boot-display driver=vga$', text()[start:mark], re.M)
    print('AMDGPU initialized, returned 78 with no matching device, and left VGA active')
    sys.exit(0)

if dual:
    send('./ldlsd --list-gpus; echo PCI-$((40+2))\r')
    start = mark
    expect(r'PCI-42', 30)
    before = text()[start:mark]
    assert re.search(r'^0000:00:08.0 1af4:1050 .*driver=', before, re.M), before
    assert re.search(r'^0000:00:09.0 1af4:1050 .*driver=', before, re.M), before
    assert re.search(r'^0000:00:0a.0 1234:1111 class=038000 driver=unbound$',
                     before, re.M), before
    assert re.search(r'^0000:00:01.0 1234:1111 .*boot-display driver=vga$',
                     before, re.M), before
    assert before.count(' boot-display ') == 1, before

    send('./ldlsd missing.ko missing.btf 0001:00:08.0; echo INVALID-$?\r')
    expect(r'INVALID-2', 30)

start = len(text())
devices = [('vgpu', '0000:00:08.0'), ('vgpu2', '0000:00:09.0')] if dual else [('vgpu', '')]
for device, address in devices:
    # The second driver is allowed to select automatically. It must skip the
    # first GPU, which is already claimed by the first process.
    selection = address if device == 'vgpu' else ''
    send(f'./ldlsd --hz 250 --fb-selftest --hold {modules} /mnt/g/btf {selection} '
         f'> /tmp/{device}.log 2>&1 & '
         f'for i in $(seq 1 60); do grep -q "selftest:" /tmp/{device}.log && break; sleep 1; done; '
         f'cat /tmp/{device}.log; echo READY-{device}-$((40+2))\r')
    trace_start = mark
    expect(rf'READY-{device}-42', limit)
    trace = text()[trace_start:mark]
    assert 'virtio probe returned 0' in trace and 'drawing colour bars' in trace, trace[-2500:]
    if address:
        assert re.search(rf'found +1af4:1050 at {re.escape(address)}\b', trace), trace[-2500:]
if dual:
    send('./ldlsd --list-gpus; echo CLAIMED-$((40+2))\r')
    trace_start = mark
    expect(r'CLAIMED-42', 30)
    trace = text()[trace_start:mark]
    for _, address in devices:
        assert re.search(rf'^{re.escape(address)} .*driver=userspace\b', trace, re.M), trace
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


def verify_scanout(path):
    with open(path, 'rb') as image:
        assert image.readline().strip() == b'P6'
        width, height = map(int, image.readline().split())
        assert image.readline().strip() == b'255'
        pixels = image.read()
    assert len(pixels) == width * height * 3
    y = height // 2
    colors = []
    for bar in range(8):
        x = (2 * bar + 1) * width // 16
        offset = 3 * (y * width + x)
        colors.append(pixels[offset:offset + 3])
    assert len(set(colors)) >= 7, colors


for i, (device, _) in enumerate(devices):
    name = 'virtio-gpu.ppm' if i == 0 else 'virtio-gpu2.ppm'
    shot = os.path.abspath(os.path.join(work, name))
    result = qmp([{'execute': 'screendump',
                   'arguments': {'filename': shot, 'device': device}}])[-1]
    assert 'return' in result, result
    verify_scanout(shot)
    print(f'{device} scanout passed in {shot}')
send('dmesg | tail -n 8; echo DM-$((40+2))\r')
expect(r'DM-42', 30)
p.kill()
p.wait()
