# The desktop: Xorg on the framebuffer

The desktop is X11, on the framebuffer: Alpine's `xorg-server` with the `fbdev` video
driver and the `evdev` input driver, Window Maker as the window manager, and `xterm`.
`startx` launches the session. SchOS adds the kernel interfaces, session configuration,
and [its own desktop applications and toolkit](bundles.md).

**Xorg is the desktop for now, not for ever.** SchOS does not write its own compositor, window manager or desktop.
What comes next is whichever of XLibre (the Xorg fork), Xorg or a Wayland compositor from Alpine suits the machine; the groundwork
Wayland needs — udev, `/sys/devices`, libinput, a DRM device — is in [../plan/roadmap.md](../plan/roadmap.md) §5.

## Why X and not Wayland

Every Wayland compositor worth running — labwc, and everything built on wlroots — needs
DRM/KMS, libinput, udev and libseat. DRM/KMS is the largest of them by far: a kernel graphics
subsystem, and in practice a great deal taken from Linux. Xorg runs on a plain framebuffer
through `fbdev`, which SchOS already had. That is the shorter road to a desktop by a long way,
and it brings the window managers with it. udev, libinput and libseat are now in the image
([udev.md](udev.md)); DRM/KMS is the part still missing, and it is the GPU plan
([../plan/gpu.md](../plan/gpu.md)).

## What it stands on

| | |
|---|---|
| **fbdev** | `/dev/fb0` speaks Linux's fbdev ([graphics.md](graphics.md#devfb0-and-how-xorg-draws)) |
| **evdev** | `/dev/input/event0` (every keyboard) and `event1` (every mouse and touchpad) with Linux's queries, LED writes and key/button/relative-axis bits |
| **VTs** | `/dev/tty0`, `VT_SETMODE(VT_PROCESS)`, `KD_GRAPHICS`, the release/acquire handshake ([terminals.md](terminals.md)) |
| **dlopen** | Xorg loads its drivers as modules, so `exec` does dynamic linking ([kernel.md](kernel.md)) |
| **sysfs** | `/sys/bus/pci/devices/*/{boot_vga,enable,graphics/fb0}`, which libpciaccess reads |
| **ptys** | `xterm` runs its shell on a pseudo-terminal |
| **Unix sockets** | the X11 socket, abstract names, `SO_PEERCRED`, `flock` |
| **headers** | `<linux/*.h>` in the build sysroot, as `ports/linux-headers` |

`cmd/xready` checks every one of the kernel calls Xorg makes before it draws anything — the
evdev queries, the fbdev calls, the console calls, and the `/sys` files — one at a time, on a
terminal of its own, and puts everything back. The calls were written against what the
programs are documented to do; each step past it found one that was not, which is what running
the real program is for.

## The files

- **`/root/.xserverrc`** starts `X` on **tty7**, which has no login on it for this: Xorg
  switches the screen there when it starts and back to where `startx` was typed when it
  exits, so `startx` takes you to the desktop from a VT, an xterm's pty or the serial line
  alike. It used to start X on the VT `startx` was started from, which was nowhere when that
  was not a VT -- every other terminal has a login, so Xorg found none free. It used to add **`-dumbSched`**,
  Xorg's switch for reading input on the main loop, because Xorg normally reads input on a
  thread of its own and, when SchOS had no threads, the server crashed the first time a client
  disconnected, in `pthread_join` on a thread that was never made. Threads exist now and the switch
  is gone: under QEMU, X starts with Window Maker, `xclock` and `xeyes` connect and disconnect, an
  `xterm` runs and exits, and the server stays up.
- **`/root/.xinitrc`** prepares the session and starts Window Maker under
  `dbus-run-session` when available.
- **`/etc/X11/xorg.conf.d/10-schos.conf`** enables Ctrl+Alt+Backspace, sets up the framebuffer,
  and opens the two persistent input nodes directly. USB hotplug adds keyboards and mice to
  those same nodes in the kernel.
- **`~/Library/WindowMaker/Defaults/WindowMaker`** (root's and `/etc/skel`'s; `WMAKER_USER_ROOT`, set in `.xinitrc` and `/etc/zsh/zshenv`, moves Window Maker's settings out of `~/GNUstep`) is Window Maker in
  Icyus, in the boot manager's and IcyusKit's palette: the Graphite wallpaper, slate title
  bars and menu titles lit from above (the focused window a step brighter), Instrument Sans,
  the menu selection in the ice accent with dark text, and smart placement, so new windows
  go where they overlap least. Only the keys that differ from Window Maker's own
  defaults; it merges the rest.
- **`/etc/asound.conf`** is for sound, not X ([audio.md](audio.md)).
- **XDG.** `/etc/profile.d/xdg.sh` (sourced by `/etc/profile`, and by
  `/etc/zsh/zshenv` for zsh) sets the base directories:
  - `XDG_CONFIG_HOME` is `~/.config`, `XDG_DATA_HOME` is `~/.local/share`,
    `XDG_STATE_HOME` is `~/.local/state` and `XDG_CACHE_HOME` is `~/.cache`;
  - `XDG_CONFIG_DIRS` is `/etc/xdg/schos:/etc/xdg`;
  - `XDG_DATA_DIRS` is `/usr/local/share:/usr/share`;
  - `XDG_RUNTIME_DIR` is `/run/user/UID`. The `xdg-runtime` boot job makes it
    for each account, owned by that account with mode 0700. If it can't be
    used, the script falls back to a private directory in `/tmp`.

  On the first login it writes `~/.config/user-dirs.dirs` from
  `/etc/xdg/user-dirs.defaults`, in xdg-user-dirs' format, and creates the
  folders that file names (Desktop, Documents, Downloads, Music, Pictures,
  Videos, Templates, Public). Files shows them as its places.

## Using it

Twelve virtual terminals, switched with Ctrl+Alt+F1–F12 — on the console and under X
alike, because X owns the keyboard while it runs and switches only with that chord. `startx`
switches to the desktop on tty7 (Ctrl+Alt+F7); Ctrl+Alt+Backspace ends the session and puts
you back on the terminal you typed it on, with its text still there. Window Maker, `xterm`, `xeyes`, `xclock`, `xcalc`, DejaVu fonts; SDL 2 games
(`lbreakouthd`) and NetSurf, a GTK 3 browser, run in it.

Touchpads that sit on an I2C bus (most laptops) are driven by `kernel/acpi/i2c_hid.c`, found
through ACPI, and reach X as a mouse: pointer, click and tap.

Mesa provides OpenGL through llvmpipe and Vulkan through Lavapipe. In an X
session, `glxinfo -B` shows the OpenGL renderer and `vkcube` tests Vulkan
presentation. On the terminal, `vulkaninfo --summary` lists the Vulkan device.
These renderers run on the CPU. Native acceleration depends on
[the GPU driver and DRM work](../plan/gpu.md).

## What it does not do

- **Device discovery.** eudev sees PCI, USB and USB hot-plug. The shipped Xorg
  setup opens two persistent evdev devices directly, with keyboard and pointer
  events routed to them by the kernel. See [udev](udev.md).
- **Touchpads are mice**: no two-finger scroll, no gestures, no palm rejection.
- **No resolution change from inside X.** The mode is the console's; `schmode` changes the
  `vgpud` head only, and the loader's menu is where a real panel's mode is chosen.
- **Single seat.** `startx` can use ordinary-user device permissions.
  `seatd` runs for libseat clients. See [users](users.md) and [udev](udev.md).
