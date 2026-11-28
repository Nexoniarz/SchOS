# SPDX-License-Identifier: GPL-2.0-or-later

SCHWM_BIN := $(BUILD)/projects/schwm/schwm

$(SCHWM_BIN): projects/schwm/main.c projects/schwm/schwm.mk $(XDEV_STAMP) $(MUSLPREFIX)/lib/libc.so
	@mkdir -p $(@D)
	$(DYNCC) -std=c17 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -fno-pic \
	    -isystem $(XDEV)/usr/include -c $< -o $(@D)/main.o
	$(APP_LD) -dynamic-linker /lib/ld-musl-x86_64.so.1 -o $@ \
	    $(MUSLPREFIX)/lib/crt1.o $(MUSLPREFIX)/lib/crti.o $(@D)/main.o \
	    $(APP_X11) --allow-shlib-undefined $(APP_LIBC) $(PORTEND)
	$(OBJCOPY) -S $@

.PHONY: schwm schwm-install
schwm: $(SCHWM_BIN)

schwm-install: $(SCHWM_BIN)
	@mkdir -p $(SYSROOT)/usr/bin
	@cp -p $(SCHWM_BIN) $(SYSROOT)/usr/bin/schwm
