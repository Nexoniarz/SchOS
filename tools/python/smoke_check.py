#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The system, end to end, in QEMU (make smoke-check): boot the ISO, choose
# Shell, run every self-testing program the image carries and a few shell-level
# checks, and report each as passed or failed with its last lines.
#
#   smoke_check.py ISO OVMF_CODE OVMF_VARS WORKDIR
#
# What tools/windows/bootcheck.ps1 does on Windows, for this machine: the
# programs here (cmd/*test) check themselves and exit non-zero on a failure,
# so the harness only has to run them and read the exit codes. Each runs under
# `timeout` so one that hangs is a failure, not a stuck run.

import os, re, shutil, subprocess, sys, threading, time

iso, code, vars_src, work = sys.argv[1:5]
os.makedirs(work, exist_ok=True)
vc = os.path.join(work, 'smoke-vars.fd')
shutil.copyfile(vars_src, vc)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '4', *accel,
       '-display', 'none', '-vga', 'std', '-serial', 'stdio', '-monitor', 'none',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vc}',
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


def text():
    with lock:
        raw = bytes(buf)
    return re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]', b'', raw).decode('utf-8', 'replace')


def wait(pat, t):
    t0 = time.time()
    while time.time() - t0 < t:
        m = re.search(pat, text())
        if m:
            return m
        if p.poll() is not None:
            break
        time.sleep(0.2)
    print(text()[-3000:])
    p.kill()
    sys.exit(f'smoke-check: FAIL waiting for {pat!r}')


def send(s):
    for c in s:
        p.stdin.write(c.encode())
        p.stdin.flush()
        time.sleep(0.008)


wait(r'Welcome to SchOS', 300)
send('\x1b[B'); time.sleep(0.5); send('\r')
wait(r'schinst. runs Setup', 30)
time.sleep(2)

# name, command. A command passes when it exits 0.
TESTS = [
    ('abitest',   'abitest'),
    ('sigtest',   'sigtest'),
    ('locktest',  'locktest'),
    ('shmtest',   'shmtest'),
    ('memfdtest', 'memfdtest'),
    ('socktest',  'socktest'),
    ('nettest',   'nettest'),
    ('pcitest',   'pcitest'),
    ('file io',   'echo hello > /tmp/a && echo more >> /tmp/a && test "$(cat /tmp/a | wc -l)" = 2'),
    ('pipes',     'test "$(yes | head -n 1000 | wc -l)" = 1000'),
    ('big pipe',  'test "$(head -c 3000000 /dev/zero | wc -c)" = 3000000'),
    ('pty/tmux',  'rm -f /tmp/t; tmux new-session -d "echo ok > /tmp/t"; sleep 2; grep -q ok /tmp/t'),
    ('/dev/shm',  'echo x > /dev/shm/probe && test -f /tmp/probe && rm /dev/shm/probe'),
    ('fork storm','for i in $(seq 1 200); do /bin/true || exit 1; done'),
    ('dri node',  'test -c /dev/dri/card0 && modetest -M simpledrm -c > /dev/null'),
    ('XPrism desktop',
     'apk info -e xprism && ! apk info -e xorg-server && '
     'XPrism -version 2>&1 | grep "XPrism X Server" && '
     'printf "%s\\n" "xmodmap -pm && ! XAUTHORITY=/dev/null xmodmap -pm && echo XPrism cookie enforced" '
     '>/tmp/sm-xprism.sh && startx /bin/sh /tmp/sm-xprism.sh >/tmp/sm-xprism.log 2>&1 && '
     'grep "XPrism cookie enforced" /tmp/sm-xprism.log || '
     '{ cat /tmp/sm-xprism.log; exit 1; }'),
    ('app libraries',
     'unset DISPLAY; for app in Calculator Files SystemMonitor Volumes; do '
     '"/System/Applications/$app.app/Contents/MacOS/$app" >/tmp/app-start 2>&1; '
     'grep "this session has no graphical desktop" /tmp/app-start || { cat /tmp/app-start; exit 1; }; '
     'done'),
    # Socket activation: a job with a [Socket] section, picked up by a
    # restarted schinitd, started by a connection and started again by the
    # next one after it exits (cmd/acttest).
    ('socket activation',
     'printf "Label = os.schos.acttest\\nProgram = /bin/acttest\\nArgs = acttest serve\\n'
     '[Socket probe]\\nPort = 7777\\n" > /etc/schinit/zz-acttest.job && '
     'kill $(pidof schinitd) && sleep 3 && acttest 7777; r=$?; '
     'rm -f /etc/schinit/zz-acttest.job; exit $r'),
    ('df',        'df / > /dev/null'),
]

script = []
for i, (name, c) in enumerate(TESTS):
    script.append(f"( timeout 60 sh -c '{c}' ) > /tmp/sm{i}.log 2>&1; echo \"SMOKE {i} rc=$?\"")
# One line at a time: a long command line is slow over the serial console,
# and each line returning gives the harness a point to resynchronise at.
results = {}
for i, line in enumerate(script):
    send(line + '\r')
    m = wait(rf'SMOKE {i} rc=(\d+)', 90)
    results[i] = int(m.group(1))

failed = [i for i in results if results[i] != 0]
for i in failed:
    send(f'echo LOG{i}-BEGIN; tail -n 15 /tmp/sm{i}.log; echo LOG{i}-END\r')
    wait(rf'LOG{i}-END\s*\n', 30)
send('dmesg | grep -i -E "panic|warn|trap|kill proc|fail" | tail -n 20; echo DM-$((40+2))\r')
wait(r'DM-42\s*\n', 30)
out = text()
p.kill()

print('\n=== smoke-check ===')
for i, (name, _) in enumerate(TESTS):
    print(f'  [{"ok" if results.get(i) == 0 else "FAIL rc=" + str(results.get(i))}] {name}')
for i in failed:
    s = out.rfind(f'LOG{i}-BEGIN')
    e = out.rfind(f'LOG{i}-END')
    print(f'\n--- {TESTS[i][0]} ---\n' + out[s + len(f"LOG{i}-BEGIN"):e].strip())
s = out.rfind('dmesg | grep')
print('\n--- kernel log, warnings ---\n' + out[s:].split('\n', 1)[1][:3000] if s >= 0 else '')
sys.exit(1 if failed else 0)
