# `/dev/dri/card0`: KMS over the boot display

SchOS offers the screen the kernel already draws on — the firmware
framebuffer, the Bochs VGA, its own virtio-gpu — through Linux's DRM/KMS
interface. It is what Linux's `simpledrm` is, and it is what makes Wayland
compositors run: sway (wlroots) with foot runs on it today, rendering with
pixman on the CPU. When LDLS serves real `/dev/dri` nodes from GPU drivers
([plan/gpu.md](../plan/gpu.md)), the same programs move to them unchanged.

| | |
|---|---|
| driver | `kernel/dev/drm.c` |
| the ABI (Linux's numbers and layouts) | `include/uapi/drm.h` |
| node | `/dev/dri/card0`, `226:0`, group `video` (devfs) |
| sysfs | `/sys/class/drm/card0`, `/sys/dev/char/226:0`, `DEVTYPE=drm_minor`; `device` links to the boot display's PCI directory, which has a `drm/` marker — libdrm's test for "is this a DRM node" |
| test | `make iso && make kms-check` — modetest, then sway + foot typed into, screendumps in `build/kms-check/` |

For driver testing, `ldlsd --list-gpus` reports PCI addresses and ownership.
Two LDLS processes can claim different PCI GPUs and drive their outputs.
The hosted devices still need a bridge to publish their own DRM character
devices. See [the GPU plan](../plan/gpu.md#multiple-adapters).

## What a client sees

One CRTC (32) with its primary plane (31) and cursor plane (30), one encoder
(33), one connector (34, `Virtual-1`, connected) with one mode: the screen's,
at 60 Hz, named `WxH`. Properties: the planes' `type`, the connector's `DPMS`
and `non-desktop`. The driver calls itself `simpledrm`, so userspace's handling
of a firmware framebuffer device (prefer a real GPU when there is one)
applies as on Linux.

Implemented: `VERSION`, `GET_CAP`, `SET_CLIENT_CAP`, master and auth (always
granted), `GETRESOURCES`, `GETCONNECTOR`, `GETENCODER`, `GETCRTC`, `SETCRTC`,
`GETPLANERESOURCES`, `GETPLANE`, `SETPLANE`, `OBJ_GETPROPERTIES`,
`GETPROPERTY`, `SETPROPERTY`/`OBJ_SETPROPERTY` (DPMS), dumb buffers
(`CREATE_DUMB`, `MAP_DUMB`, `DESTROY_DUMB`, `GEM_CLOSE`), `ADDFB`, `ADDFB2`
(XRGB8888, ARGB8888), `RMFB`, `CLOSEFB`, `GETFB`, `GETFB2`, `PAGE_FLIP` with
events, `DIRTYFB`, `WAIT_VBLANK`, `CURSOR`/`CURSOR2`, PRIME both ways,
`CREATE_LEASE` (with no objects), and `read()`/`poll()` for events.

Refused on purpose: `SET_CLIENT_CAP ATOMIC` (clients take the legacy path —
wlroots says "Atomic modesetting unsupported, using legacy DRM interface"),
gamma tables (size 0), modifiers.

## How it works

- **Dumb buffers are memfd segments** (`memfd_kernel()` in
  `kernel/sys/sys_mem.c`). mmap of one maps the segment like any memfd and
  takes a reference; munmap and exit drop it. So a buffer destroyed while
  still mapped keeps its pages until the last mapping goes, the lifetime rule
  Linux has. PRIME export hands the segment out as a memfd fd.
- **A flip copies.** The framebuffer is copied to the display class's back
  buffer (`display_acquire`/`display_present`) when that display is the
  console's screen, so the driver behind it does its part (virtio-gpu's
  transfer and flush), or straight into the framebuffer otherwise.
- **The cursor plane is emulated**: the cursor buffer is blended over the
  frame where it is presented; moving the pointer redraws two small
  rectangles.
- **Events are paced at 60 Hz.** A flip takes effect at once, but its event
  becomes readable at the next 16.7 ms boundary; a compositor paces itself on
  them and would otherwise draw as fast as the CPU allows.
- **The console steps aside.** A client that puts a framebuffer on the CRTC
  while the terminal on screen is in text mode switches it to `KD_GRAPHICS`,
  as Linux's fbcon stops for a DRM master; closing the device gives it back.

## Known gaps

- **One context per device.** Handles, framebuffers and the event queue belong
  to the device, not to each open file; everything is released when the last
  opener closes it. One display server works (wlroots' allocator lease shares
  the namespace, and handles are reference-counted for exactly that). A second
  independent client — a screenshot tool while a compositor runs — would see
  the first one's objects.
- No atomic API, no Xwayland in the image yet, no `swaybg` (a solid
  background colour works).

## What Wayland needed elsewhere

Found by running sway and fixed with this:

- **Sparse memfds.** A memfd's pages are made when touched (`shm_page_make`,
  faulted in by `vm_fault`), so foot's 512 MB scrollback pool costs nothing
  until used. Segments: 256 of them, up to 1 GB each, page tables allocated
  as they grow.
- **`/dev/shm`**, a link to `/tmp` made by schinit: `shm_open()` lives there,
  and without it a compositor has no keymap to send.
- **Pty data**: writes to and reads from a terminal had been failing with
  `EFAULT` since device I/O started going through a kernel bounce page — the
  pty driver still copied as if from user memory.
- **`FIONREAD` on sockets**: sway's IPC asks it, and dropped every client on
  `ENOTTY`.
- **Input timestamps** on `CLOCK_MONOTONIC`, not the tick count, which ran
  0.7 s behind; libinput called every key late.
