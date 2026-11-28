# -----------------------------------------------------------------------
# Ramdisk root (opt-in):  make RAMROOT=1
#
# Links a complete SCHFS image into the kernel and boots from it instead of
# the IDE disk, so the physical disk can be reformatted from a running system.
# Off by default because the image is linked into the kernel binary, and stage2
# loads that by PIO one sector at a time -- a kernel with a userland inside it
# takes visibly longer to boot than a 350 KB one.
#
# Sized to fit, not fixed. The image is what the root uses plus RAMDISK_SLACK
# blocks and an eighth, measured by building it once large; the kernel then
# grows the volume into half of the free memory at boot (kernel/dev/ramdisk.c),
# which is where `apk add` on the live system writes. It was a fixed 96 MB,
# 60 of it zeros carried in the kernel and twice over on the ISO, and room for
# 60 MB of packages whatever the machine had.
# -----------------------------------------------------------------------
RAMDISK_SLACK ?= 1024

# RAMDISK_NINODES used to live here, sizing mkfs's preallocated inode table.
# The ramdisk is a SchFS image now (see $(BUILD)/fs-ram.img) and SchFS allocates
# object ids as it goes, so there is no table to size and nothing to tune.

# Kept out of the ramdisk root.
#
# Empty right now, and the machinery is kept anyway, because this is a licensing
# rule before it is a size one: the ramdisk image is linked *into the kernel
# binary*, so anything staged in $(SYSROOT) when it is built becomes part of a
# distributable artifact. Anything that arrives in $(SYSROOT) under a licence that
# cannot be combined with GPL-2.0-or-later, or that simply is not ours to
# redistribute, belongs on this list rather than in someone's memory.
#
# This is not hypothetical: a 33 MB test payload once landed here and overflowed
# the 6 MB image, and mkfs's "increase FSSIZE" message then pointed at a constant
# that had nothing to do with it.
# usb.ids and pci.ids used to be on it, as 2 MB of a 6 MB image. They are
# Alpine's hwdata packages now: apk owns them, and a root missing files its
# database lists would be one apk had to repair.
RAMDISK_EXCLUDE =
RAMDISK_EXCLUDE_ARGS = $(foreach p,$(RAMDISK_EXCLUDE),--exclude $(p))

# An installation package in the live image, at the path the installer looks
# for it (cmd/schinst). Off: it was a second copy of the system, 140 MB that
# doubled the live kernel and the memory a live boot takes, and Setup does not
# need it -- it installs from /dev/liveimg, the image the kernel already holds
# (kernel/dev/ramdisk.c). `make iso ISO_SIP=1` still puts one in, for testing
# the package path; `make sip` builds one on its own.
ISO_SIP     ?= 0
RAMDISK_SIP  = $(if $(filter 1,$(ISO_SIP)),$(BUILD)/schos.sip)
RAMDISK_ADD  = $(if $(RAMDISK_SIP),--add $(RAMDISK_SIP):/usr/lib/schinst/schos.sip)
ISO_SIP_STAMP = $(BUILD)/iso-sip.state

AROOT_DIR   = $(BUILD)/aroot
ROOT_TREE   = $(AROOT_DIR)/root
ROOT_STAMP  = $(AROOT_DIR)/stamp
SCFF_LEVEL ?= 19
SCFF_CHUNK ?= 128
SCHFS_BLOCKS ?= 262144
AROOT_KEYS     = $(BUILD)/apk-keys
APK_STATIC     = $(BUILD)/ports/alpine/apk.static
ALPINE_MINI    = dist/alpine-minirootfs-3.24.3-x86_64.tar.gz
XPRISM_PORT    = ports/xprism
XPRISM_PAYLOAD ?= $(BUILD)/ports/xprism/payload.tar.gz
XPRISM_JOBS    ?= 8
XPRISM_PKGVER  = 26.11.02-r0
SCHOS_RELEASE := $(shell awk '$$2 == "SCHOS_VERSION" { gsub(/"/, "", $$3); print $$3 }' config/version.h)
SCHOS_PKGVER  ?= $(SCHOS_RELEASE)_git$(shell git log -1 --format=%cd --date=format:%Y%m%d%H%M 2>/dev/null || echo 0)-r0

LOGO_ASCII = docs/branding/Ascii/ascii_50.txt
WALLPAPERS = $(wildcard docs/branding/wallpapers/*.jpg)
UI_TTF     = $(wildcard docs/Website/icyus/fonts/static/InstrumentSans-*.ttf docs/Website/niveus/fonts/static/InstrumentSans-*.ttf)
SYSROOT_DIRS = dev proc sys run tmp root

# Boot logo source and output size.
LOGO_SRC = docs/branding/schos-mark-mask.png
LOGO_PX  = 128
