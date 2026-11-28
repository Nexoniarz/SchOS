#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise XPrism's VT handoff, framebuffer resume, and SchWM in QEMU."""

from pathlib import Path

# Use the same QEMU and serial harness as the KMS test.
harness = Path(__file__).with_name("kms_run.py").read_text()
exec(harness.split("expect(r'Welcome to SchOS', 300)", 1)[0])

blue = bytes((49, 114, 183))
border = bytes((212, 75, 98))


def frame_until(name, predicate, timeout):
    path = Path(work, name + ".ppm").resolve()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = qmp([{"execute": "screendump", "arguments": {"filename": str(path)}}])
        if "error" in result:
            raise RuntimeError(result["error"])
        pixels = path.read_bytes().split(b"\n", 3)[3]
        if predicate(pixels):
            return pixels
        time.sleep(0.25)
    raise RuntimeError(f"display did not reach {name}")


def has_terminal(pixels):
    return pixels.count(blue) > 10000


def terminal_border(pixels):
    return pixels.find(border), pixels.rfind(border), pixels.count(border)


def keys(*names):
    result = qmp([{"execute": "send-key", "arguments": {
        "hold-time": 150, "keys": [{"type": "qcode", "data": name} for name in names],
    }}])
    if "error" in result:
        raise RuntimeError(result["error"])


def xclient(name, script):
    send(f"cat >/tmp/{name}.sh <<'XCLIENT'\r")
    for line in script.strip().splitlines():
        send(line + "\r")
    send("XCLIENT\r")
    shell = f"timeout 40 startx /bin/sh /tmp/{name}.sh >/tmp/{name}.log 2>&1"
    send(shell + f"; chvt 1; cat /tmp/{name}.log; echo {name}-DONE-$((40+2))\r")


def finished(name, *checks):
    expect(name + r"-DONE-42", 55)
    for check in checks:
        if not re.search(rf"^{check}\r?$", text(), re.M):
            raise RuntimeError(f"{name}: missing guest result {check!r}")


def main():
    expect(r"Welcome to SchOS", 300)
    send("\x1b[B")
    time.sleep(0.5)
    send("\r")
    expect(r"schinst. runs Setup", 30)
    time.sleep(2)
    if not re.search(r"^xready: ok\r?$", run("timeout 15 xready", "XREADY", 25), re.M):
        raise RuntimeError("xready failed")
    console_background = frame_until("console", lambda pixels: bool(pixels), 2)[-3:]

    xclient("vt", """
set -e
test "$(fgconsole)" = 7
chvt 2
test "$(fgconsole)" = 2
chvt 7
test "$(fgconsole)" = 7
echo VT-IOCTL-PASS
xterm -geometry 60x20+100+100 -bg '#3172b7' -e sleep 30 &
sleep 15
test "$(fgconsole)" = 7
xmodmap -pm >/dev/null
echo VT-CLIENT-PASS
""")
    frame_until("vt-desktop", has_terminal, 15)
    keys("ctrl", "alt", "f2")
    frame_until("vt-console", lambda pixels: pixels.count(console_background) > len(pixels) // 6, 8)
    keys("alt", "f7")
    frame_until("vt-return", has_terminal, 8)
    finished("vt", "VT-IOCTL-PASS", "VT-CLIENT-PASS")

    xclient("sleep", """
set -e
xterm -geometry 60x20+100+100 -bg '#3172b7' -e sleep 30 &
sleep 6
echo +8 >/sys/class/rtc/rtc0/wakealarm
echo mem >/sys/power/state
test "$(cat /sys/power/last_wake)" = 'wake alarm'
xmodmap -pm >/dev/null
echo SLEEP-CLIENT-PASS
sleep 4
""")
    before = frame_until("before-sleep", has_terminal, 15)
    frame_until("asleep", lambda pixels: not any(pixels), 15)
    frame_until("after-wake", lambda pixels: pixels == before, 15)
    finished("sleep", "SLEEP-CLIENT-PASS")

    send("mkdir -p /tmp/schwm-check; cat >/tmp/schwm-check/xterm <<'XTERM'\r")
    send("#!/bin/sh\recho SCHWM-KEY-PASS\r")
    send("exec /usr/bin/xterm -geometry 60x20+100+100 -bg '#3172b7' -bd '#d44b62' -bw 4 -e sleep 50\r")
    send("XTERM\rchmod +x /tmp/schwm-check/xterm\r")
    send("PATH=/tmp/schwm-check:$PATH SCHOS_WM=schwm timeout 55 startx >/tmp/schwm.log 2>&1; chvt 1; "
         "cat /tmp/schwm.log; echo schwm-DONE-$((40+2))\r")
    frame_until("schwm", lambda pixels: pixels.count(b"\0\0\0") > len(pixels) // 4, 12)
    time.sleep(1)
    keys("alt", "ret")
    normal = frame_until("schwm-terminal", lambda pixels: has_terminal(pixels) and border in pixels, 8)
    bounds = terminal_border(normal)
    keys("alt", "f10")
    maximized = frame_until("schwm-maximized", lambda pixels: pixels[:3] == border and
                            pixels.count(blue) > len(pixels) // 4, 6)
    keys("alt", "f11")
    frame_until("schwm-fullscreen", lambda pixels: border not in pixels and
                pixels.count(blue) > len(pixels) // 4, 6)
    keys("alt", "f11")
    frame_until("schwm-back-to-maximized", lambda pixels: terminal_border(pixels) ==
                terminal_border(maximized), 6)
    keys("alt", "f10")
    frame_until("schwm-restored", lambda pixels: has_terminal(pixels) and
                terminal_border(pixels) == bounds, 6)
    keys("alt", "2")
    frame_until("schwm-workspace-empty", lambda pixels: border not in pixels, 6)
    keys("alt", "1")
    frame_until("schwm-workspace-return", lambda pixels: terminal_border(pixels) == bounds, 6)
    keys("alt", "shift", "3")
    frame_until("schwm-workspace-moved", lambda pixels: border not in pixels, 6)
    keys("alt", "3")
    frame_until("schwm-workspace-destination", lambda pixels: terminal_border(pixels) == bounds, 6)
    keys("ctrl", "alt", "backspace")
    finished("schwm", "SCHWM-KEY-PASS")
    print("xprism-check: VT handoff, exact framebuffer restore, SchWM window states and workspaces passed")


try:
    main()
finally:
    Path(work, "serial.log").write_text(text())
    if p.poll() is None:
        p.kill()
    p.wait()
    shutil.rmtree(sockdir)
