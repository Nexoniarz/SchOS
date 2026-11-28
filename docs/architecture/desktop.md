# The desktop: XPrism on the framebuffer

The desktop uses XPrism on the framebuffer with Window Maker as the window
manager. `startx` launches the session. SchOS builds the server and the
`fbdev` video and `evdev` input modules together against XPrism's SDK.
Alpine supplies the X11 clients and libraries, including `xterm`.
SchOS supplies the kernel interfaces, session configuration and
[its own desktop applications and toolkit](bundles.md).

The server's Xorg DDX keeps the usual `/usr/bin/X` and `/usr/bin/Xorg`
entry points. Both run XPrism. See [XPrism](https://github.com/XPrismOrg/xserver).

## The framebuffer and DRM

XPrism uses the framebuffer supplied by the boot display. Sway has a separate
test path through the kernel's simple DRM device, libinput and libseat.
Hosted per-GPU KMS and hardware rendering are tracked in the [GPU plan](../plan/gpu.md).
SchWM and SchDE are the planned release desktop, with WX11 for Wayland
applications. See [The Last Roadmap](../plan/last-roadmap.md#5-xprism-integration).

## What it stands on

| | |
|---|---|
| **fbdev** | `/dev/fb0` speaks Linux's fbdev ([graphics.md](graphics.md#devfb0-and-how-xorg-draws)) |
| **evdev** | `/dev/input/event0` (every keyboard) and `event1` (every mouse and touchpad) with Linux's queries, LED writes and key/button/relative-axis bits |
| **VTs** | `/dev/tty0`, `VT_SETMODE(VT_PROCESS)`, `KD_GRAPHICS`, the release/acquire handshake ([terminals.md](terminals.md)) |
| **dlopen** | XPrism loads its drivers as modules ([kernel.md](kernel.md)) |
| **sysfs** | `/sys/bus/pci/devices/*/{boot_vga,enable,graphics/fb0}`, which libpciaccess reads |
| **ptys** | `xterm` runs its shell on a pseudo-terminal |
| **Unix sockets** | the X11 socket, abstract names, `SO_PEERCRED`, `flock` |
| **headers** | `<linux/*.h>` in the build sysroot, as `ports/linux-headers` |

`cmd/xready` checks the evdev queries, framebuffer ioctls, console calls and
`/sys` files that the framebuffer desktop depends on.

## The files

- **`~/.xserverrc`** starts `/usr/bin/XPrism` on **tty7** with TCP listening
  disabled. It ships in root's home and in `/etc/skel` for new users.
  `startx` creates the session's Xauthority cookie.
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

### Trying SchWM

`SCHOS_WM=schwm startx` starts the early SchWM session. With a custom
`~/.xinitrc`, use `startx /usr/bin/schwm`. Use Alt+Enter to open xterm
and Alt+F4 to close the active window. Click to focus, hold Alt and drag
with the left button to move, or use the right button to resize.
Alt+F10 toggles maximization and Alt+F11 toggles fullscreen. A maximized
window returns to its maximized size after leaving fullscreen and to its
floating size and position after leaving maximization. Ctrl+Alt+Backspace
ends the session.

Alt+1 through Alt+4 switch workspaces. Add Shift to move the focused
window to that workspace and stay where you are. When you return to a
workspace, SchWM restores focus to its last active window when available.

SchWM publishes its managed windows, focus, workspace membership, and
maximized and fullscreen states through EWMH. X11 clients can request a
workspace change, fullscreen, or maximization on either axis. Maximized
and fullscreen windows use the X screen's geometry. Window decorations
and XPRISM-SCENE integration are tracked in the
[implementation status](../plan/roadmap.md#5-xprism-schwm-and-schde).

## What it does not do

- **Device discovery.** eudev sees PCI, USB and USB hot-plug. The shipped XPrism
  setup opens two persistent evdev devices directly, with keyboard and pointer
  events routed to them by the kernel. See [udev](udev.md).
- **Touchpads are mice**: no two-finger scroll, no gestures, no palm rejection.
- **No resolution change from inside X.** The mode is the console's; `schmode` changes the
  `vgpud` head only, and the loader's menu is where a real panel's mode is chosen.
- **Single seat.** `startx` can use ordinary-user device permissions.
  `seatd` runs for libseat clients. See [users](users.md) and [udev](udev.md).
