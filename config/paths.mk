# Source paths and local build output.
BUILD       = build
BASE_ROOT   = packaging/base/root
# Linux in LKL, built by `make -C ports/lkl`; installed when it is there.
LKL_OBJ     = $(BUILD)/ports/lkl/obj
DISK_KERNEL = $(BUILD)/kernel-disk/kernel
STAGED_ROOT = packaging/staging
SYSROOT     = $(STAGED_ROOT)
