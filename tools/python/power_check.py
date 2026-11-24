#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Sleep and the power keys, in QEMU (make power-check): boot the ISO, choose
# Shell, and check /sys/power, a suspend woken by the RTC wake alarm (with a
# background program shown frozen meanwhile), one woken by a key, the power
# button handled by powerd under a logind.conf drop-in, and suspend-then-
# hibernate, which ends with the machine powered off until hibernation exists.
#
#   power_check.py ISO OVMF_CODE OVMF_VARS WORKDIR
#
# Prints what each step printed; docs/architecture/power.md says what to see.

import sys, time
src = open(__file__.replace('power_check.py', 'kms_run.py')).read()
pre = src.split("expect(r'Welcome to SchOS', 300)")[0]
exec(pre)
def key(k):
    qmp([{'execute': 'send-key', 'arguments': {'keys': [{'type': 'qcode', 'data': k}]}}])
expect(r'Welcome to SchOS', 300)
send('\x1b[B'); time.sleep(0.5); send('\r')
expect(r'schinst. runs Setup', 30)
time.sleep(3)
run('ls /dev/input; cat /sys/power/state /sys/power/mem_sleep /sys/power/disk; ls /sys/class/rtc/rtc0; cat /sys/class/input/input2/name /sys/class/input/input2/capabilities/key; pgrep -l powerd; powerd -p', 'INFO')

# background ticker to see freezing
run('(while :; do date +%s >> /tmp/tick; sleep 1; done) & sleep 2; date +%s; echo +4 > /sys/class/rtc/rtc0/wakealarm; echo mem > /sys/power/state; date +%s; cat /sys/power/last_wake; tail -n 8 /tmp/tick | tr "\\n" " "', 'ALARM', 60)
start = len(text())
send('zzz; echo ZZ-$((40+2))\r')
time.sleep(5)
key("shift")
expect('ZZ-42', 30); print(text()[start:])
# power button -> powerd: make it suspend, press, then press again to wake
run('mkdir -p /etc/systemd/logind.conf.d; printf "[Login]\\nHandlePowerKey=suspend\\n" > /etc/systemd/logind.conf.d/t.conf; pkill -HUP powerd; sleep 1; powerd -p | head -4', 'CFG')
qmp([{'execute': 'system_powerdown'}]); time.sleep(4)
qmp([{'execute': 'system_powerdown'}]); time.sleep(3)
run('dmesg | grep -E "PM:|powerd" | tail -n 6; cat /var/log/powerd.log; cat /sys/power/last_wake', 'BTN')
# suspend-then-hibernate with a short delay: should power off
start = len(text())
send('zzz -T 4s\r')
t0 = time.time()
while time.time() - t0 < 40 and p.poll() is None: time.sleep(0.5)
print(text()[start:][-1500:])
off = p.poll() is not None
print('QEMU', 'exited' if off else 'still running', f'{time.time()-t0:.1f}s')
p.kill()
out = text()
ok = all(s in out for s in ('woken by wake alarm', 'woken by keyboard or mouse',
                            'woken by power button', 'powering off')) and off
print('power-check:', 'PASS' if ok else 'FAIL')
sys.exit(0 if ok else 1)
