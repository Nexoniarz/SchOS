# The source tree mirrors the paths installed by schos-base. Preserve
# permissions, timestamps and links as part of the package payload.
.PHONY: base-files-install etc-install
base-files-install:
	@mkdir -p "$(SYSROOT)/etc/schinit"
	@# Drop removed job manifests from a previously staged image.
	@rm -f "$(SYSROOT)/etc/schinit/"*.job
	@# The compiled-module loader SchOS had until 2026-11: its daemon, sleep
	@# hook and the Linux modules it loaded, from an image staged before then.
	@rm -rf "$(SYSROOT)/bin/ldlsd" "$(SYSROOT)/lib/modules" \
	    "$(SYSROOT)/usr/lib/systemd/system-sleep/ldls" "$(SYSROOT)/lib/firmware/rtl_nic"
	@cp -RPp "$(BASE_ROOT)/." "$(SYSROOT)/"
	@# Linux's drivers in LKL (ports/lkl), when it has been built: lkl-pci,
	@# the PCI IDs its drivers take, its boot job and gpu-probe. Building LKL
	@# is a separate step (`make -C ports/lkl`), so an image without it is
	@# still an image, just without these.
	@rm -rf "$(SYSROOT)/usr/bin/lkl-pci" "$(SYSROOT)/usr/lib/lkl"
	@rm -f "$(SYSROOT)/usr/bin/schdrv"
	@if [ -x "$(LKL_OBJ)/lkl-pci" ] && [ -f "$(LKL_OBJ)/modules.alias" ] && \
	    [ -f "$(LKL_OBJ)/modules.firmware" ]; then \
	    mkdir -p "$(SYSROOT)/usr/bin" "$(SYSROOT)/usr/lib/lkl" "$(SYSROOT)/var/log/lkl"; \
	    strip -o "$(SYSROOT)/usr/bin/lkl-pci" "$(LKL_OBJ)/lkl-pci"; \
	    cp -p "$(LKL_OBJ)/modules.alias" "$(SYSROOT)/usr/lib/lkl/modules.alias"; \
	    cp -p "$(LKL_OBJ)/modules.firmware" "$(SYSROOT)/usr/lib/lkl/modules.firmware"; \
	    install -m 755 ports/lkl/schdrv.sh "$(SYSROOT)/usr/bin/schdrv"; \
	    mkdir -p "$(SYSROOT)/etc/schos"; \
	    cp -p ports/lkl/drivers "$(SYSROOT)/etc/schos/drivers"; \
	    install -m 755 ports/lkl/host/gpu-probe.sh "$(SYSROOT)/usr/bin/gpu-probe"; \
	    cp -p ports/lkl/lkl-drivers.job "$(SYSROOT)/etc/schinit/lkl-drivers.job"; \
	    echo "installed lkl-pci: $$(grep -c '^alias' "$(LKL_OBJ)/modules.alias") PCI IDs of Linux drivers"; \
	else \
	    echo "lkl-pci not built (make -C ports/lkl): no Linux drivers in this image"; \
	fi
	@printf '%s\n' 'VERSION="$(SCHOS_RELEASE)"' 'VERSION_ID="$(SCHOS_RELEASE)"' \
	    'BUILD_ID="$(SCHOS_RELEASE)"' >> "$(SYSROOT)/etc/os-release"

apps-install: base-files-install $(BUILD)/BundleDemo.app/Contents/MacOS/BundleDemo $(APP_BINS) $(IKIT_LIB) lib/IcyusKit/Info.plist \
		$(foreach a,$(APPS),app/$(a)/Info.plist $(wildcard app/$(a)/Sources/$(a).sh)) \
		$(shell find app -path '*/Resources/*' -type f)
	@mkdir -p $(SYSROOT)/System/Applications $(SYSROOT)/usr/lib/schos/tests
	@mkdir -p $(SYSROOT)$(IKIT_DIR)/Headers $(SYSROOT)$(IKIT_DIR)/Resources
	@cp -p $(IKIT_LIB) $(SYSROOT)$(IKIT_DIR)/IcyusKit
	@cp -p lib/IcyusKit/IcyusKit.h $(SYSROOT)$(IKIT_DIR)/Headers/
	@cp -p lib/IcyusKit/Info.plist $(SYSROOT)$(IKIT_DIR)/Resources/
	@# One library, two names: the framework is where it lives, and the Unix
	@# name points there so an ordinary build finds it with -lIcyusKit.
	@mkdir -p $(SYSROOT)/usr/lib $(SYSROOT)/usr/include
	@ln -sf $(IKIT_DIR)/IcyusKit $(SYSROOT)/usr/lib/libIcyusKit.so
	@ln -sf $(IKIT_DIR)/Headers/IcyusKit.h $(SYSROOT)/usr/include/IcyusKit.h
	@# Each app/<Name> becomes /System/Applications/<Name>.app (app/app.mk):
	@# its Info.plist, its Resources, and in MacOS the program -- built, or
	@# the folder's script.
	@set -e; for app in $(APPS); do \
	    dst="$(SYSROOT)/System/Applications/$$app.app/Contents"; \
	    mkdir -p "$$dst/MacOS"; cp -p "app/$$app/Info.plist" "$$dst/Info.plist"; \
	    if [ -d "app/$$app/Resources" ]; then mkdir -p "$$dst/Resources"; cp -RPp "app/$$app/Resources/." "$$dst/Resources/"; fi; \
	    if [ -f "app/$$app/Sources/$$app.sh" ]; then cp -p "app/$$app/Sources/$$app.sh" "$$dst/MacOS/$$app"; \
	    else cp -p "$(BUILD)/app/$$app/$$app" "$$dst/MacOS/$$app"; fi; \
	done
	@cp -RPp $(BUILD)/BundleDemo.app $(SYSROOT)/usr/lib/schos/tests/
	@echo "installed $(words $(APPS)) application bundle(s) in /System/Applications"

etc-install: $(LOGO_ASCII) $(WALLPAPERS) $(UI_TTF) apps-install
	@mkdir -p $(SYSROOT)/usr/share/schos
	@cp -p $(LOGO_ASCII) $(SYSROOT)/usr/share/schos/logo.txt
	@# One place for each thing, and the FHS names as links to it
	@# (docs/plan/nextstep.md). The wallpapers are the system's, in
	@# /System/Library/DesktopPictures; /usr/share/backgrounds/schos, where
	@# every desktop's defaults point, is that folder under its other name, and
	@# KDE's picture is a link into it rather than a second copy. An older
	@# sysroot has a real folder of links there, which goes first: ln -sfn onto
	@# a folder would put the link inside it.
	@mkdir -p $(SYSROOT)/System/Library/DesktopPictures $(SYSROOT)/usr/share/backgrounds $(SYSROOT)/usr/share/wallpapers/SchOS/contents/images
	@cp -p $(WALLPAPERS) $(SYSROOT)/System/Library/DesktopPictures/
	@ln -sf graphite.jpg $(SYSROOT)/System/Library/DesktopPictures/default.jpg
	@b=$(SYSROOT)/usr/share/backgrounds/schos; if [ -d "$$b" ] && [ ! -L "$$b" ]; then rm -f "$$b"/*; rmdir "$$b"; fi
	@ln -sfn /System/Library/DesktopPictures $(SYSROOT)/usr/share/backgrounds/schos
	@ln -sf /System/Library/DesktopPictures/graphite.jpg $(SYSROOT)/usr/share/wallpapers/SchOS/contents/images/3840x2160.jpg
	@# SchOS's own typeface is the system's, in /System/Library/Fonts, which
	@# fontconfig searches (see etc/fonts/conf.d in the base package).
	@# Not linked from /usr/share/fonts as well: fontconfig would list it twice.
	@mkdir -p $(SYSROOT)/System/Library/Fonts
	@cp -p $(UI_TTF) $(SYSROOT)/System/Library/Fonts/
	@f=$(SYSROOT)/usr/share/fonts/instrument-sans; if [ -d "$$f" ]; then rm -f "$$f"/*; rmdir "$$f"; fi
	@# The device-name databases, where lspci and lsusb look for them: the
	@# hwdata package's directory. They were at /usr/share/usb.ids, which no
	@# tool searches, so lsusb printed numbers only.
	@mkdir -p $(SYSROOT)/usr/share/hwdata
	@rm -f $(SYSROOT)/usr/share/usb.ids
	@for f in usb.ids pci.ids; do [ -f dist/$$f ] && cp -p dist/$$f $(SYSROOT)/usr/share/hwdata/; done; true
	@# The licences travel with the image: SchOS's, xv6's, and NOTICE, which carries the
	@# third-party ones.
	@mkdir -p $(SYSROOT)/usr/share/licenses/schos
	@cp -p LICENSE LICENSE.MIT NOTICE $(SYSROOT)/usr/share/licenses/schos/

# The mount points. Created here rather than by init, because a mkdir on a
# fresh SchFS is a whole transaction -- a copy-on-write rewrite of the path to
# the root and an uberblock behind a cache flush -- and four of them were most
# of what remained of a 2.6 second first boot. Making them at image-build time
# costs nothing at all.
#
# Not committed as empty directories with a .gitkeep, because /sys and /run are
# not mounted over and the marker file would be visible in them.
# After lwIP is unpacked: `make -C ports` below unpacks it too, and the two
# unzips running at once under -j trip over each other.
# What the installer installs that is not the running system's files: the
# disk kernel and the loader (cmd/schinst). Copied only when they changed, so
# the sysroot stamp does not move for nothing.
.PHONY: schinst-install
schinst-install: $(DISK_KERNEL) $(BUILD)/uefi/BOOTX64.EFI boot/uefi/startup.nsh
	@mkdir -p $(SYSROOT)/usr/lib/schinst
	@cmp -s $(DISK_KERNEL) $(SYSROOT)/usr/lib/schinst/kernel || cp $(DISK_KERNEL) $(SYSROOT)/usr/lib/schinst/kernel
	@cmp -s $(BUILD)/uefi/BOOTX64.EFI $(SYSROOT)/usr/lib/schinst/BOOTX64.EFI || cp $(BUILD)/uefi/BOOTX64.EFI $(SYSROOT)/usr/lib/schinst/BOOTX64.EFI
	@cmp -s boot/uefi/startup.nsh $(SYSROOT)/usr/lib/schinst/startup.nsh || cp boot/uefi/startup.nsh $(SYSROOT)/usr/lib/schinst/startup.nsh

sysroot-install: $(addprefix $(SYSROOT)/bin/, $(CMDS)) $(SYSROOT)/lib/libdynhello.so etc-install schinst-install schwm-install | $(LWIPDIR)
	@mkdir -p $(addprefix $(SYSROOT)/, $(SYSROOT_DIRS))
ifdef WINHOST
	@echo "ports: skipped (Windows host) -- musl/mksh/toybox are used as already staged in $(SYSROOT)"
	@test -f $(SYSROOT)/bin/sh || { echo "ports: $(SYSROOT)/bin/sh is missing and cannot be built here; build ports on a Linux host once" >&2; exit 1; }
else
	$(MAKE) -C ports CC=gcc SYSROOT="$(abspath $(SYSROOT))"
endif

# A stamp whose timestamp advances only when the staged tree actually changes.
#
# make cannot depend on "the contents of a directory", and $(SYSROOT) is filled
# by two different builds (cmd/ from here, ports/ recursively), so the images
# below used to depend on the phony sysroot-install -- which meant every image
# was rebuilt on every invocation, whether or not a single byte had moved.
# That cost 100 seconds of a 108-second no-op build.
#
# Paths, modes, sizes and mtimes for files, plus the destinations of links.
# Reading and hashing every staged file
# would undo the point, and a build system that lies about a file whose mtime
# and size both stayed the same has bigger problems. The cmp-then-move keeps
# the stamp's mtime unchanged when the summary is unchanged, which is the
# whole trick -- writing it unconditionally would just move the problem.
$(BUILD)/sysroot.stamp: sysroot-install
	@mkdir -p $(BUILD)
	@find "$(SYSROOT)" \( -type f -printf 'f %p %m %s %T@\n' -o -type l -printf 'l %p %l\n' \) | sort > $@.new
	@cmp -s $@.new $@ || mv -f $@.new $@
	@rm -f $@.new
