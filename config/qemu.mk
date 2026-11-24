SMP ?= 2
QEMU    = qemu-system-x86_64

# Hardware virtualisation, when the host has it.
#
# Not a micro-optimisation. Without KVM, QEMU emulates every instruction, and
# measured on this tree that is where most of "the system feels slow" came from:
# `ls /bin` took 120 ms emulated against 20 ms with KVM, on identical code. Every
# guess about the kernel being at fault has to be made against the KVM number,
# or it is really a measurement of TCG.
#
# Probed rather than assumed, because /dev/kvm is absent on a machine without
# the extension, inside another VM, or when the user is not in the kvm group --
# and a hard -enable-kvm turns each of those into a QEMU that refuses to start.
# `-cpu host` only makes sense with KVM: it is the physical CPU, which an
# emulator cannot present.
ifneq ($(wildcard /dev/kvm),)
  QEMU_ACCEL = -enable-kvm -cpu host
else
  QEMU_ACCEL = -cpu qemu64,+rdtscp
endif

# A single VGA framebuffer by default. For virtio-gpu testing, use
# QEMU_DISPLAY='-vga std -device virtio-gpu-pci' and start vgpud manually.
QEMU_DISPLAY_1 = -vga std
QEMU_DISPLAY = $(QEMU_DISPLAY_1)

# Sound, on every QEMU target.
#
# `wav` rather than a host audio backend: a build machine may have no
# soundcard, no PulseAudio and no session bus, and a QEMU that fails to open
# one of those prints a warning per voice and carries on -- which is noise in
# every boot log for a feature most runs are not testing. Writing to a file
# works everywhere and is the only backend that can be *checked*: the audio
# test plays a tone and measures the zero crossings of what came out.
#
# Intel HDA, as on every real PC; AC'97 is the other driver:
#   make qemu QEMU_AUDIO='-audiodev wav,id=snd0,path=x.wav -device AC97,audiodev=snd0'
# To actually hear it: make qemu QEMU_AUDIO='-audiodev pa,id=snd0 -device intel-hda -device hda-output,audiodev=snd0'
QEMU_AUDIO ?= -audiodev wav,id=snd0,path=$(BUILD)/qemu-audio.wav -device intel-hda -device hda-output,audiodev=snd0

# A network card, on every QEMU target.
#
# Spelled out rather than left to QEMU's default NIC. The default exists and is
# an e1000 on this machine type today, which is exactly the sort of thing that
# is true until a QEMU release changes it -- and then the network silently stops
# being tested rather than failing loudly. Naming the device also means `make
# qemu` and `bootcheck -Net` are running the same hardware.
#
# User-mode networking: the guest gets 10.0.2.15 by DHCP, the host is 10.0.2.2,
# and no privileges are needed. A bridge or a tap would need root and would put
# the guest on the real network, which is not what a development boot wants.
#
# To point the driver at different hardware once there is a second one, override
# it: make qemu QEMU_NET='-netdev user,id=net0 -device rtl8139,netdev=net0'
# The guest's network, and a way in from the host.
#
# `-netdev user` is QEMU's NAT: the guest can reach the outside world and
# nothing outside can reach the guest, which is the safe default and exactly
# wrong when the thing you are testing is a server. SchOS has an httpd now, and
# a web server nobody can open is hard to believe in.
#
# hostfwd punches three holes, on the ports something is actually likely to be
# listening on. They bind 127.0.0.1 on purpose: the guest becomes reachable
# from *this* machine and not from the network this machine is on, which is a
# development convenience rather than a server somebody forgot about.
#
#   http://localhost:8080  -> guest port 80    (httpd's default)
#   http://localhost:8000  -> guest port 8000
#   http://localhost:8081  -> guest port 8080
#
# Port 80 on the host is not used: binding it needs root, and `make qemu`
# should not. Override the whole variable for anything else --
#   make qemu QEMU_NET='-netdev user,id=net0,hostfwd=tcp::9000-:9000 ...'
QEMU_HOSTFWD = hostfwd=tcp:127.0.0.1:8080-:80,hostfwd=tcp:127.0.0.1:8000-:8000,hostfwd=tcp:127.0.0.1:8081-:8080
QEMU_NET = -netdev user,id=net0,$(QEMU_HOSTFWD) -device e1000,netdev=net0

# An absolute pointing device, on an xHCI controller.
#
# A PS/2 mouse is relative, so inside a VM the guest cursor and the host's
# accumulate independently and drift apart -- they are simply never in the same
# place. usb-tablet reports where the pointer *is*, so the two coincide.
#
# EMPTY BY DEFAULT, and that is not an oversight. The driver binds the tablet
# and identifies it correctly, but no reports have yet been observed arriving
# on its interrupt endpoint -- so switching the default pointer to it would
# replace a cursor that drifts with one that does not move. Opt in while
# working on it:
#
#   make qemu QEMU_INPUT='-device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0'
#
# See kernel/drivers/usb/hid/usb_hid.c, tablet_report().
QEMU_INPUT ?=

# Boot the UEFI path under OVMF. The firmware ships with QEMU; the varstore
# is copied because it must be writable.
#
# i440fx, not q35: the kernel's IDE driver speaks to the legacy ports at
# 0x1f0, and q35 has no legacy IDE at all -- only AHCI. The root volume would
# simply not be there.
OVMF_CODE = $(BUILD)/OVMF_CODE.fd
OVMF_VARS = $(BUILD)/OVMF_VARS.fd
# OVMF, wherever this host keeps it.
#
# There is no common location: QEMU's own Windows build puts it beside the
# binary as edk2-x86_64-code.fd, Fedora ships edk2-ovmf into
# /usr/share/edk2/ovmf/OVMF_CODE.fd, Debian and Arch each differ again. Search
# rather than assume, and say something useful when nothing is found -- an
# unhelpful "cp: no such file" is a poor way to learn that a package is
# missing.
#
# `$(dir ...)` of the binary is its *bin* directory, so the share directory is
# one level above it -- `$(dir)/share` asked for `/usr/bin/share`, which exists
# nowhere. On the distributions below that went unnoticed, because the absolute
# paths after it matched anyway; on one that keeps nothing in /usr it meant the
# firmware was never found on a machine that had it, and the only way to build
# was to copy the file in by hand.
QEMU_BIN    = $(shell command -v $(QEMU) 2>/dev/null)
QEMU_PREFIX = $(patsubst %/bin/,%,$(dir $(QEMU_BIN)))
QEMU_SHARE  = $(QEMU_PREFIX)/share
OVMF_CODE_CANDIDATES = $(QEMU_SHARE)/qemu/edk2-x86_64-code.fd \
                       $(QEMU_SHARE)/edk2-x86_64-code.fd \
                       /usr/share/edk2/ovmf/OVMF_CODE.fd \
                       /usr/share/OVMF/OVMF_CODE.fd \
                       /usr/share/ovmf/x64/OVMF_CODE.fd \
                       /usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS_CANDIDATES = $(QEMU_SHARE)/qemu/edk2-i386-vars.fd \
                       $(QEMU_SHARE)/edk2-i386-vars.fd \
                       /usr/share/edk2/ovmf/OVMF_VARS.fd \
                       /usr/share/OVMF/OVMF_VARS.fd \
                       /usr/share/ovmf/x64/OVMF_VARS.fd \
                       /usr/share/qemu/edk2-i386-vars.fd

# Tested through the shell rather than with $(wildcard). On Windows, make is a
# native binary using Win32 file calls while `command -v` hands back an MSYS
# path like /c/Users/..., which $(wildcard) cannot see -- it silently returns
# nothing and the firmware looks missing on a machine that has it.
OVMF_CODE_SRC = $(shell for f in $(OVMF_CODE_CANDIDATES); do \
                  [ -f "$$f" ] && { echo "$$f"; break; }; done)
OVMF_VARS_SRC = $(shell for f in $(OVMF_VARS_CANDIDATES); do \
                  [ -f "$$f" ] && { echo "$$f"; break; }; done)

# The firmware and the disks, in one place. Every run target below boots the
# same way, because there is only one way to boot now: OVMF, the staged ESP as
# the first disk, the SchFS volume as the second. Keeping the argument list in
# a variable is not tidiness -- four copies of a pflash pair is how one of them
# ends up with a writable firmware image and nobody notices.
OVMF_DRIVES = -drive if=pflash,format=raw,unit=0,readonly=on,file=$(OVMF_CODE) \
              -drive if=pflash,format=raw,unit=1,file=$(OVMF_VARS) \
              -drive file=fat:rw:$(BUILD)/esp,index=0,media=disk,format=raw \
              -drive file=$(BUILD)/schfs.img,format=raw,index=1,media=disk

QEMU_ISO ?= schos.iso
GDBPORT ?= 26000
