# SPDX-License-Identifier: GPL-2.0-or-later
# LKL -- the Linux kernel built as a library, run inside an ordinary process.
# GPL-2.0, like Linux; see COPYING in the tree.
#
# What SchOS runs Linux's own drivers on. The drivers are built from source
# into a real Linux, and what SchOS keeps is the host side -- threads,
# memory, timers, and the way to the hardware (/dev/pci, /dev/netdev). See
# docs/architecture/linux-drivers.md and docs/plan/gpu.md.
#
# Not built by a plain `make`: it is a Linux build, about ten minutes.
# `make -C ports/lkl` builds it, and an image built afterwards carries
# lkl-pci, its boot job and schdrv (packaging/install.mk).
#
# The host needs gcc, bison, flex, bc and perl, for Linux's build, and a stock
# musl-gcc: the library and its programs are linked statically against musl
# and run on SchOS as Linux programs, through the Linux ABI the Alpine root
# uses. Not ports/musl: SchOS's own musl keeps the thread pointer in one
# global (its TLS patch), which a program with LKL's many threads cannot
# live with -- every thread was the same thread to pthread_self(), and the
# boot test deadlocked. On NixOS, with musl-gcc kept out of the shell (as a
# package it changes the host gcc's flags too):
#
#     make -C ports/lkl LKL_CC="$(nix-build --no-out-link '<nixpkgs>' -A musl.dev)/bin/musl-gcc -static"

include ../mk/port.mk

# Linux 6.12, as of 2026-09-28.
LKL_COMMIT := d0f76a77e8c2ca68bd7d96190b8da09040eab072
LKL_REPO   := https://github.com/lkl/linux.git

TARBALL := $(DISTDIR)/lkl-$(LKL_COMMIT).tar.gz
LKL_CC  ?= musl-gcc -static
OBJ     := $(PORTDIR)/obj

.PHONY: all download install clean distclean

all: $(OBJ)/lkl-pci $(OBJ)/modules.alias $(OBJ)/modules.firmware

# One commit, shallow: the whole history is gigabytes. GitHub's tarball
# endpoint refuses anonymous downloads often enough (HTTP 429) that git is
# the reliable way in.
$(TARBALL): | $(DISTDIR)
	rm -rf $(PORTDIR)/fetch
	mkdir -p $(PORTDIR)/fetch
	cd $(PORTDIR)/fetch && git init -q && \
	    git fetch -q --depth 1 $(LKL_REPO) $(LKL_COMMIT) && \
	    git archive --format=tar.gz --prefix=lkl-$(LKL_COMMIT)/ \
	        -o $(abspath $@) $(LKL_COMMIT)
	rm -rf $(PORTDIR)/fetch

download: $(TARBALL)

$(SRCDIR): $(TARBALL)
	rm -rf $@ $(PORTDIR)/lkl-$(LKL_COMMIT)
	mkdir -p $(PORTDIR)
	tar -xzf $< -C $(PORTDIR)
	for p in $(sort $(wildcard $(CURDIR)/patches/*.patch)); do \
	    patch -d $(PORTDIR)/lkl-$(LKL_COMMIT) -p1 < $$p || exit 1; \
	done
	mv $(PORTDIR)/lkl-$(LKL_COMMIT) $@
	touch $@             # tar left the archive's date, older than $(TARBALL)

# Only the library and the boot self-test. LKL's other tools (cptofs,
# lklfuse) use glibc's argp, which musl does not have.
# One rule for both, so a parallel make runs the Linux build once.
#
# The kernel is LKL's defconfig with schos.config merged over it: the
# drivers lkl-pci runs. A changed fragment rebuilds Linux. DOT_CONFIG: LKL's
# rule appends its host options (MMU among them) to $(OUTPUT)../../.config,
# which is the kernel's .config only when OUTPUT is inside the source tree.
$(OBJ)/.built: schos.config $(wildcard patches/*.patch) | $(SRCDIR)
	mkdir -p $(OBJ)
	cp schos.config $(SRCDIR)/arch/lkl/configs/schos.config
	rm -f $(OBJ)/.config $(OBJ)/kernel.config $(OBJ)/Makefile.conf
	$(MAKE) -C $(SRCDIR)/tools/lkl CC='$(LKL_CC)' HOSTCC=gcc \
	    MMU=1 KCONFIG='defconfig schos.config' DOT_CONFIG=$(OBJ)/.config \
	    OUTPUT=$(OBJ)/ $(OBJ)/liblkl.a $(OBJ)/tests/boot
	touch $@

# lkl-pci: Linux's driver for one PCI device, run in a process over
# /dev/pci (host/schos_pci.c, the PCI host; host/lkl-pci.c, the tool;
# host/firmware.c, /lib/firmware for Linux; host/netbridge.c, the card as a
# SchOS interface; host/autoattach.c, which devices get which driver).
LKL_PCI_SRC := host/lkl-pci.c host/schos_pci.c host/firmware.c \
	       host/netbridge.c host/autoattach.c
$(OBJ)/lkl-pci: $(LKL_PCI_SRC) $(wildcard host/*.h) $(OBJ)/.built
	$(LKL_CC) -O2 -g -Wall -Wno-unused-parameter \
	    -I$(OBJ)/include -I$(SRCDIR)/tools/lkl/include -Ihost \
	    -o $@ $(LKL_PCI_SRC) $(OBJ)/liblkl.a -lpthread -lrt

# The PCI IDs of the drivers built in, as modules.alias: lkl-pci -A boots
# Linux on no device and prints /proc/lkl_pci_aliases. It runs here, on the
# build machine -- the binary is static and needs no /dev/pci for this.
$(OBJ)/modules.alias: $(OBJ)/lkl-pci
	$(OBJ)/lkl-pci -A > $@.tmp
	@grep -q '^alias pci:' $@.tmp || { echo "lkl: no aliases from lkl-pci -A" >&2; exit 1; }
	mv $@.tmp $@

# The firmware each built-in driver can ask for (its MODULE_FIRMWARE lines,
# which Linux keeps for built-ins in modules.builtin.modinfo): "driver path".
# schdrv turns these into the packages to download.
$(OBJ)/modules.firmware: $(OBJ)/.built
	tr '\0' '\n' < $(OBJ)/modules.builtin.modinfo | \
	    sed -n 's/^\([A-Za-z0-9_-]*\)\.firmware=/\1 /p' | sort -u > $@.tmp
	mv $@.tmp $@

install:

clean:
	rm -rf $(PORTDIR)

distclean: clean
	rm -f $(TARBALL)
