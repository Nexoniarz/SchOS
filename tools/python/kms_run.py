#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Exercise /dev/dri/card0 in QEMU (make kms-check): boot the ISO, choose Shell,
# run modetest and then sway on the KMS device, and screendump the display at
# each step to WORKDIR/{modetest,sway}.ppm.
#
#   kms_run.py ISO OVMF_CODE OVMF_VARS WORKDIR
#
# The display is QEMU's -vga std, which the console is on and which card0
# drives (kernel/dev/drm.c). Prints what each step printed.

import json, os, re, shutil, socket, subprocess, sys, tempfile, threading, time

iso, code, vars_src, work = sys.argv[1:5]
os.makedirs(work, exist_ok=True)
sockdir = tempfile.mkdtemp(prefix='kms')
qsock = os.path.join(sockdir, 'qmp')
vars_copy = os.path.join(work, 'kms-vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std', '-serial', 'stdio', '-monitor', 'none',
       '-qmp', f'unix:{qsock},server=on,wait=off',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
       '-device', 'ich9-ahci,id=ahci',
       '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
       '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1']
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
    sys.exit(f'kms-run: FAIL waiting for {pat!r}')


def send(s):
    for ch in s:
        p.stdin.write(ch.encode())
        p.stdin.flush()
        time.sleep(0.01)


def run(script, marker, timeout=120):
    start = len(text())
    send(script + f'; echo {marker}-$((40+2))\r')
    expect(marker + r'-42', timeout)
    out = text()[start:]
    print(out)
    return out


def qmp(cmds):
    s = socket.socket(socket.AF_UNIX)
    s.connect(qsock)
    f = s.makefile('rw')
    f.readline()
    r = None
    for c in [{'execute': 'qmp_capabilities'}] + cmds:
        f.write(json.dumps(c) + '\n'); f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                break
    s.close()
    return r


def type_keys(text):
    names = {' ': 'spc', '\n': 'ret', '-': 'minus', '.': 'dot', '/': 'slash'}
    for ch in text:
        k = names.get(ch, ch)
        qmp([{'execute': 'send-key', 'arguments': {'keys': [{'type': 'qcode', 'data': k}]}}])
        time.sleep(0.05)


def screendump(name):
    s = socket.socket(socket.AF_UNIX)
    s.connect(qsock)
    f = s.makefile('rw')
    f.readline()
    for c in [{'execute': 'qmp_capabilities'},
              {'execute': 'screendump', 'arguments': {'filename': os.path.join(work, name)}}]:
        f.write(json.dumps(c) + '\n'); f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r or 'error' in r:
                break
    s.close()
    print(f'--- screendump {name}: {r}')


expect(r'Welcome to SchOS', 300)
send('\x1b[B'); time.sleep(0.5); send('\r')              # Shell
expect(r'schinst. runs Setup', 30)
time.sleep(2)

run('ls -ld /dev/shm; ls -l /dev/dri; cat /sys/class/drm/card0/uevent; modetest -M simpledrm -c -p 2>&1 | head -40',
    'LIST')
# modetest -s waits for a key before it restores the screen; a pipe that stays
# open keeps it waiting while the screen is captured.
run('(sleep 20 | modetest -M simpledrm -s \'34:#0\' > /tmp/mt.log 2>&1 &); sleep 4; cat /tmp/mt.log',
    'MODESET')
screendump('modetest.ppm')
run('sleep 18; dmesg | tail -n 5', 'MTDONE', 60)

# sway, with foot, ending itself after 20 s so the console comes back. While
# it runs the serial line is no use -- the console has given the keyboard up --
# so the keys go in through QEMU's keyboard and the shell command after sway is
# what prints the logs.
# The watchdog, as a script: after 30 s, sway's system calls (without its log
# writes) and the end of its log, then sway is killed so the console returns.
run(r"""printf '%s\n' 'sleep 30' 'echo WATCHDOG' 'dmesg | grep sway: | grep -v "sway: 20" | grep -v 5413 | tail -n 120' 'echo SWAYLOG' 'tail -n 30 /tmp/sway.log' 'killall -9 sway' > /tmp/wd.sh; cat /tmp/wd.sh""", 'WD')
start = len(text())
send('echo sway > /proc/strace; (sh /tmp/wd.sh) & '
     'mkdir -p /tmp/xdg && chmod 700 /tmp/xdg; '
     'printf "exec foot\\nexec sh -c \\"sleep 20; swaymsg exit\\"\\noutput * bg #3a6ea5 solid_color\\n" > /tmp/sway.cfg; '
     'XDG_RUNTIME_DIR=/tmp/xdg WLR_RENDERER=pixman LIBSEAT_BACKEND=seatd sway -c /tmp/sway.cfg -d > /tmp/sway.log 2>&1; '
     'grep -E -i "error|fail|flip|commit" /tmp/sway.log | tail -n 25; dmesg | grep -i drm | tail -n 5; echo SWAY-$((40+2))\r')
time.sleep(8)
screendump('sway.ppm')
type_keys('uname -a\n')
time.sleep(2)
type_keys('ls /dev/dri\n')
time.sleep(3)
screendump('sway-typed.ppm')
expect(r'SWAY-42', 90)
print(text()[start:])
p.kill()
