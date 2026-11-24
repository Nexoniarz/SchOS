# Linux module and firmware sources for the LDLS staging targets.
LDLS_LINUX_ROOT ?= /
LDLS_LINUX_RELEASE ?= $(shell uname -r)
LDLS_LINUX_BTF ?= /sys/kernel/btf/vmlinux
LDLS_GPU ?= amdgpu
LDLS_KDIR ?= /run/current-system/kernel-modules/lib/modules/$(shell uname -r)/kernel
LDLS_FWDIR ?= /run/current-system/firmware
LDLS_R8169 = drivers/net/phy/mdio-bus drivers/net/phy/libphy \
             drivers/net/phy/mdio_devres drivers/net/phy/realtek/realtek \
             drivers/net/ethernet/realtek/r8169
