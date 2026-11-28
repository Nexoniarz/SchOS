# SPDX-License-Identifier: GPL-2.0-or-later
#
# The applications that come with SchOS (app/README.md). Each folder here is
# one bundle, found by its Info.plist -- adding an application is adding a
# folder, with nothing to list in a Makefile:
#
#   app/<Name>/Info.plist          Contents/Info.plist
#   app/<Name>/Resources/          Contents/Resources/ (icons and the like)
#   app/<Name>/Sources/*.c         compiled and linked into Contents/MacOS/<Name>
#   app/<Name>/Sources/<Name>.sh   or: the program is this script
#   app/<Name>/Tests/              host tests, wired up in app/<Name>/app.mk
#   app/<Name>/app.mk              optional: rules only this application needs
#
# A compiled application draws through IcyusKit and talks to X through the
# image's libX11. The bundles are put together in /System/Applications by
# apps-install (packaging/install.mk).

APPS        := $(sort $(patsubst app/%/Info.plist,%,$(wildcard app/*/Info.plist)))
APP_SCRIPTS := $(foreach a,$(APPS),$(if $(wildcard app/$(a)/Sources/$(a).sh),$(a)))
APP_NATIVE  := $(filter-out $(APP_SCRIPTS),$(APPS))
APP_BINS    := $(foreach a,$(APP_NATIVE),$(BUILD)/app/$(a)/$(a))

# Link with only the staged libraries. A host compiler driver can inject
# glibc and build-machine runpaths even with -nostdlib.
APP_LD       = $(LD) -m elf_x86_64 -nostdlib
APP_X11      = $(XDEV)/usr/lib/libX11.so
APP_LIBC     = -L$(MUSLPREFIX)/lib -l:libc.so

# IcyusKit's soname matches the framework binary found on the apps' runpath.
$(IKIT_LIB): lib/IcyusKit/IcyusKit.c lib/IcyusKit/IcyusKit.h include/gfx/uifont.h ports/stb/stb_image.h $(XDEV_STAMP) $(MUSLPREFIX)/lib/libc.so app/app.mk
	@mkdir -p $(IKIT) $(BUILD)/lib
	$(DYNCC) -Iinclude -Iports/stb -isystem $(XDEV)/usr/include -fPIC -c $< -o $(BUILD)/lib/IcyusKit.o
	$(APP_LD) -shared -soname IcyusKit -o $@ $(BUILD)/lib/IcyusKit.o \
	    $(XDEV)/usr/lib/libXext.so $(APP_X11) --allow-shlib-undefined $(APP_LIBC)
	$(OBJCOPY) -S $@

# Every .c in Sources/ is the program. Headers are tracked through the .d files
# the compiler writes (-MMD), which the Makefile's find picks up.
define APP_RULE
$(BUILD)/app/$(1)/$(1): $(wildcard app/$(1)/Sources/*.c) include/schos/bundle.h
endef
$(foreach a,$(APP_NATIVE),$(eval $(call APP_RULE,$(a))))

$(APP_BINS): lib/IcyusKit/IcyusKit.h $(IKIT_LIB) $(XDEV_STAMP) $(MUSLPREFIX)/lib/libc.so app/app.mk
	@mkdir -p $(@D)
	$(foreach s,$(filter %.c,$^),$(DYNCC) -MMD -MP -Iinclude -Ilib/IcyusKit -isystem $(XDEV)/usr/include -fno-pic \
	    -c $(s) -o $(@D)/$(notdir $(basename $(s))).o &&) true
	$(APP_LD) -dynamic-linker /lib/ld-musl-x86_64.so.1 -rpath $(IKIT_DIR) -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o \
	    $(foreach s,$(filter %.c,$^),$(@D)/$(notdir $(basename $(s))).o) $(IKIT_LIB) \
	    $(APP_X11) --allow-shlib-undefined $(APP_LIBC) $(PORTEND)
	$(OBJCOPY) -S $@

.PHONY: apps
apps: $(APP_BINS)

include $(wildcard app/*/app.mk)
