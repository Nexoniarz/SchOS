#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Linux's drivers, chosen and started by SchOS itself (make lkl-auto-check).
#
#   lkl_auto_check.py ISO OVMF_CODE OVMF_VARS WORKDIR
#
# Two of QEMU's igb (Intel 82576, 8086:10c9) are the only network cards, and
# SchOS has no driver of its own for them. At boot the lkl-drivers job
# (lkl-pci -S) has to find them in /usr/lib/lkl/modules.alias and start ONE
# Linux for both (patch 0007; 64 MB + 16 MB a card), each card a SchOS
# interface, and SchOS's own stack has to get DHCP leases through them and
# ping QEMU's gateway -- nothing typed by hand. Then:
#
#   /proc/<pid>/exe is the resolved file, even for a program run as ./prog,
#     and /proc/<pid>/cmdline has every argument;
#   schdrv add r8169 downloads Alpine's linux-firmware-rtl_nic through apk
#     (QEMU's user network reaches the Internet), schdrv del takes it away,
#     and the job is told to look again;
#   modprobe.d's options and blacklist change what lkl-pci -a decides.

import atexit, os, re, shutil, subprocess, sys, tempfile, threading, time

iso, code, vars_src, work = sys.argv[1:5]
os.makedirs(work, exist_ok=True)
sockdir = tempfile.mkdtemp(prefix='lkla')
vars_copy = os.path.join(work, 'vars.fd')
shutil.copyfile(vars_src, vars_copy)
accel = ['-enable-kvm', '-cpu', 'host'] if os.access('/dev/kvm', os.W_OK) else []
cmd = ['qemu-system-x86_64', '-machine', 'q35', '-m', '2G', '-smp', '2', *accel,
       '-display', 'none', '-vga', 'std',
       '-netdev', 'user,id=n0', '-device', 'igb,netdev=n0,addr=0c.0',
       # Behind a PCIe root port, as a laptop's NIC is: bus 1, and away from
       # the first card's SR-IOV functions, which want the same slots.
       '-device', 'pcie-root-port,id=rp1,chassis=1,slot=1,addr=0e.0',
       '-netdev', 'user,id=n1,net=10.0.3.0/24', '-device', 'igb,netdev=n1,bus=rp1',
       '-serial', 'stdio', '-monitor', 'none',
       '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
       '-drive', f'if=pflash,format=raw,unit=1,file={vars_copy}',
       '-device', 'ich9-ahci,id=ahci',
       '-drive', f'if=none,format=raw,media=cdrom,id=cd,file={iso}',
       '-device', 'ide-cd,drive=cd,bus=ahci.0,bootindex=1']

p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT)


def cleanup():
    with open(os.path.join(work, 'run.log'), 'w') as f:
        f.write(text())
    if p.poll() is None:
        p.kill()
    p.wait()
    shutil.rmtree(sockdir, ignore_errors=True)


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
    print(text()[-5000:])
    with open(os.path.join(work, 'run.log'), 'w') as f:
        f.write(text())
    p.kill()
    sys.exit(f'lkl-auto-check: FAIL waiting for {pat!r}')


def send(s):
    for ch in s:
        p.stdin.write(ch.encode())
        p.stdin.flush()
        time.sleep(0.02)


def run(command, tag, timeout=60):
    """Type a command; return what it printed before `tag-<status>`."""
    start = len(text())
    send(f'{command}; echo {tag}-$?\r')
    m = expect(rf'{tag}-(\d+)\r?\n', timeout)
    return text()[start:], int(m.group(1))


expect(r'Welcome to SchOS', 300)
send('\x1b[B')
time.sleep(0.5)
send('\r')                                   # Shell
expect(r'schinst. runs Setup', 30)
time.sleep(2)

# The job: one Linux for both cards.
out, _ = run('for i in $(seq 60); do grep -q "started one Linux" /var/log/lkl/drivers.log '
             '2>/dev/null && break; sleep 1; done; cat /var/log/lkl/drivers.log', 'JOB', 90)
assert re.search(r'00:0c\.0 8086:10c9 class 0200: igb', out), 'card 1 not matched'
assert re.search(r'01:00\.0 8086:10c9 class 0200: igb', out), 'card 2 not matched'
assert re.search(r'started one Linux \(pid \d+, 96 MB\) for 00:0c\.0,01:00\.0', out), \
    'the two cards did not get one Linux of 96 MB'

# SchOS's stack, through Linux's driver: a lease on each, then a ping.
out, _ = run('for i in $(seq 60); do grep -q "address *10\\.0\\.2\\." /proc/netif && '
             'grep -q "address *10\\.0\\.3\\." /proc/netif '
             '&& break; sleep 1; done; cat /proc/netif; tail -n 25 /var/log/lkl/linux.log',
             'NETIF', 90)
assert out.count('is a SchOS network interface now') == 2, 'both bridges did not come up'
assert re.search(r'address\s+10\.0\.2\.\d+', out) and \
    re.search(r'address\s+10\.0\.3\.\d+', out), \
    'not both cards got a DHCP lease through Linux\'s igb'
out, rc = run('ping -c 3 10.0.2.2', 'PING', 60)
assert rc == 0, 'SchOS could not ping the gateway through Linux\'s igb'
out, _ = run('n=0; for p in /proc/[0-9]*; do [ "$(cat $p/comm 2>/dev/null)" = lkl-pci ] || continue; '
             'n=$((n+1)); done; echo "LKLPROCS=$n"', 'COUNT')
# The supervisor (lkl-pci -S) and the one Linux it started: two, however
# many cards.
assert 'LKLPROCS=2' in out, 'not exactly one Linux (and its supervisor) for the two cards'
out, _ = run('cat /proc/$(cat /run/lkl-drivers.pid)/comm', 'PIDF')
assert re.search(r'^lkl-pci\r?$', out, re.M), 'no /run/lkl-drivers.pid for schdrv to signal'
out, _ = run('tr "\\0" " " < /proc/$(cat /run/lkl-drivers.pid)/cmdline; echo', 'CMDL')
assert 'lkl-pci -S' in out, '/proc/<pid>/cmdline does not carry the arguments'

# /proc/<pid>/exe: the file itself, not the path it was run by.
out, _ = run("cd /bin && ./busybox sh -c 'readlink /proc/$$/exe'; cd /", 'EXE')
assert re.search(r'^/bin/busybox\r?$', out, re.M), \
    '/proc/<pid>/exe of a program run as ./busybox is not /bin/busybox'

# schdrv: the list, and a real download.
out, _ = run('schdrv firmware r8169 | grep -c rtl_nic', 'FW')
assert re.search(r'^(\d+)\r?$', out, re.M) and int(re.search(r'^(\d+)\r?$', out, re.M).group(1)) > 5, \
    'schdrv does not know r8169\'s firmware'
out, _ = run('schdrv detect', 'DETECT')
assert re.search(r'igb\s+needs no firmware', out), 'schdrv detect did not see the igb cards'
out, rc = run('schdrv add r8169; ls /lib/firmware/rtl_nic/ | grep -c rtl8125b-2', 'ADD', 240)
assert rc == 0 and 'linux-firmware-rtl_nic' in out, 'schdrv add did not ask apk for the package'
assert re.search(r'^1\r?$', out, re.M), 'the RTL8125B firmware was not downloaded'
assert 'lkl-drivers told to look again' in out, 'the job was not told'
out, _ = run('grep -E "^r8169$" /etc/schos/drivers; apk info -e .schos-drivers', 'WORLD')
assert 'r8169' in out and '.schos-drivers' in out, 'not recorded in the list and apk'
out, rc = run('schdrv del r8169; ls /lib/firmware/rtl_nic 2>/dev/null | grep -c rtl8125b-2', 'DEL', 120)
assert re.search(r'^0\r?$', out, re.M), 'schdrv del left the firmware behind'
out, _ = run('for i in $(seq 60); do [ "$(grep -c "started one Linux" /var/log/lkl/drivers.log)" -ge 3 ] '
             '&& break; sleep 1; done; grep -c "SIGHUP: matching again" /var/log/lkl/drivers.log', 'HUP', 90)
assert re.search(r'^[2-9]\r?$', out, re.M), 'the job did not look again after schdrv'

# modprobe.d, read as modprobe reads it.
out, _ = run('mkdir -p /etc/modprobe.d; echo "options igb max_vfs=0 debug=16" '
             '> /etc/modprobe.d/check.conf; lkl-pci -a', 'OPT')
assert 'igb, with igb.max_vfs=0 igb.debug=16' in out, \
    'an options line in modprobe.d did not reach the driver\'s parameters'
out, _ = run('echo "blacklist igb" >> /etc/modprobe.d/check.conf; lkl-pci -a', 'BL')
assert 'not started: blacklisted (igb)' in out, 'a blacklist line was ignored'

print('lkl-auto-check passed: one Linux of 96 MB drove both igb cards, SchOS got '
      'leases and pinged through them, /proc/<pid>/exe is resolved, schdrv '
      'downloaded and removed linux-firmware-rtl_nic through apk, and '
      'modprobe.d options and blacklist were honoured')
