# Kernel object files — organized by subsystem
KERN_ARCH = $(addprefix $(BUILD)/kernel/arch/x86_64/, \
              acpi.o e820.o entry.o trapasm.o swtch.o \
              trap.o vm.o lapic.o ioapic.o mp.o watch.o ioperm.o hibasm.o)

KERN_CORE = $(addprefix $(BUILD)/kernel/core/, \
              main.o kalloc.o dma.o spinlock.o sleeplock.o string.o console.o \
              panic.o uaccess.o qr.o time.o ksym.o klog.o sbuf.o kmem.o power.o swap.o swapout.o hibernate.o pvec.o)

KERN_DEV  = $(addprefix $(BUILD)/kernel/dev/, \
              bio.o blkdev.o bootsplash.o cdev.o device.o disk.o fb.o ide.o input.o irq.o kbd.o keymap.o mouse.o \
              pci.o pciuser.o text.o ttf.o uart.o gfx.o vt.o ramdisk.o procfs.o \
              dbg.o netuser.o audio.o dmi.o pty.o kdev.o drm.o)

# Drivers for hardware that has to be *found* rather than assumed. Anything
# discovered by walking a bus belongs here; the fixed-address legacy devices
# (console, keyboard, PIT, the IDE ports) stay in dev/.
#
# drivers/<class>/<driver>/ -- one directory per driver, so a driver that grows
# a register header, a second source file or a firmware blob has somewhere to
# put it. Classes match include/dev/device.h's DEVCLASS_*. Everything flat was
# already eight files with four called usb_something, and each driver added made
# the directory harder to read. The compile rule uses `mkdir -p $(dir $@)`, so
# the depth costs nothing.
# Which of them are compiled in is config/drivers.conf: y or n per driver, y by
# default, overridable on the command line (make DRV_E1000=n). Only the drivers
# that nothing else calls can be left out; the rest are always linked.
-include config/drivers.conf
DRV_LIST = VGA_PCI VIRTIO_GPU E1000 RTL8139 R8169 AC97 HDA AHCI NVME
DRV_DEFAULT_R8169 = n
$(foreach d,$(DRV_LIST),$(eval DRV_$(d) ?= $(if $(DRV_DEFAULT_$(d)),$(DRV_DEFAULT_$(d)),y)))
$(foreach d,$(DRV_LIST),$(if $(filter y n,$(DRV_$(d))),,$(error config/drivers.conf: DRV_$(d) must be y or n, not '$(DRV_$(d))')))
DRV_DEFS = $(foreach d,$(DRV_LIST),$(if $(filter y,$(DRV_$(d))),-DCONFIG_DRV_$(d)=1))
KERN_DRIVERS  = $(BUILD)/kernel/drivers/registry.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/gpu/vga/vga_fb.o
KERN_DRIVERS += $(if $(filter y,$(DRV_VGA_PCI)),$(BUILD)/kernel/drivers/gpu/vga/vga_pci.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_VIRTIO_GPU)),$(BUILD)/kernel/drivers/gpu/virtio_gpu/virtio_gpu.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_E1000)),$(BUILD)/kernel/drivers/net/e1000/e1000.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_R8169)),$(BUILD)/kernel/drivers/net/r8169/r8169.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_RTL8139)),$(BUILD)/kernel/drivers/net/rtl8139/rtl8139.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_AC97)),$(BUILD)/kernel/drivers/audio/ac97.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_HDA)),$(BUILD)/kernel/drivers/audio/hda.o)
KERN_DRIVERS += $(BUILD)/kernel/drivers/bus/xhci/xhci.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/bus/ehci/ehci.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/bus/uhci/uhci.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/bus/ohci/ohci.o
KERN_DRIVERS += $(if $(filter y,$(DRV_AHCI)),$(BUILD)/kernel/drivers/storage/ahci/ahci.o)
KERN_DRIVERS += $(if $(filter y,$(DRV_NVME)),$(BUILD)/kernel/drivers/storage/nvme/nvme.o)
KERN_DRIVERS += $(BUILD)/kernel/drivers/usb/core/usb.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/usb/hid/usb_hid.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/usb/storage/usb_storage.o
KERN_DRIVERS += $(BUILD)/kernel/drivers/usb/hub/usb_hub.o

KERN_FS   = $(addprefix $(BUILD)/kernel/fs/, \
              exec.o file.o inode.o acl.o pagecache.o pipe.o procfs.o devfs.o sysfs.o lock.o)

# SchFS. The format lives in lib/schfs, the very source the host tools and
# the Linux driver compile, so the kernel and mkschfs cannot disagree about the
# on-disk format: there is one implementation, found and fixed on the host
# where a test takes a second. kernel/fs/schfs is only what joins it to SchOS.
KERN_FS  += $(addprefix $(BUILD)/lib/schfs/, \
              btree.o space.o vol.o obj.o objw.o attr.o maint.o)
KERN_FS  += $(addprefix $(BUILD)/kernel/fs/schfs/, kmount.o vfs.o)

# FAT12/16/32 with long names, for the disks every other system can read.
KERN_FS  += $(BUILD)/kernel/fs/fat/fat.o

# Sockets. Unix domain only for now; an IP stack becomes more files here
# rather than a reshaping of what is already written.
KERN_NET  = $(addprefix $(BUILD)/kernel/net/, \
              unix.o net.o inet.o netlink.o route.o)

# lwIP: the TCP/IP stack, BSD-3-clause, unpacked by ports/lwip into
# build/ports/lwip/src. It is compiled straight into the kernel rather than
# built as a library, because there is nothing to link it into otherwise -- and
# because the alternative, a second build system inside ports/, would need the
# kernel's exact flags anyway.
#
# The file list is explicit rather than a wildcard. lwIP ships IPv6, 6LoWPAN,
# PPP, SLIP, DNS-SD and a dozen apps in the same tree, and building what is not
# configured produces either dead code or a link error naming a port function
# that was never meant to exist here.
LWIPDIR   = $(BUILD)/ports/lwip/src/src
KERN_NET += $(addprefix $(BUILD)/lwip/core/, \
              init.o def.o mem.o memp.o netif.o pbuf.o raw.o stats.o sys.o \
              tcp.o tcp_in.o tcp_out.o timeouts.o udp.o ip.o inet_chksum.o \
              dns.o)
KERN_NET += $(addprefix $(BUILD)/lwip/core/ipv4/, \
              acd.o dhcp.o etharp.o icmp.o ip4.o ip4_addr.o ip4_frag.o)
KERN_NET += $(addprefix $(BUILD)/lwip/netif/, ethernet.o)
KERN_NET += $(addprefix $(BUILD)/kernel/net/lwip/, sys_arch.o netif_eth.o)

# uACPI: the AML interpreter, MIT, unpacked by ports/uacpi into
# build/ports/uacpi/src and compiled into the kernel like lwIP. kernel/acpi/
# is the host side of it -- memory, locks, I/O, the SCI -- and what the kernel
# uses it for: PCI interrupt routing, the power button and S5.
UACPIDIR  = $(BUILD)/ports/uacpi/src
KERN_ACPI = $(addprefix $(BUILD)/uacpi/, \
              default_handlers.o event.o interpreter.o io.o mutex.o \
              namespace.o notify.o opcodes.o opregion.o osi.o registers.o \
              resources.o shareable.o sleep.o stdlib.o tables.o types.o \
              uacpi.o utilities.o)
KERN_ACPI += $(addprefix $(BUILD)/kernel/acpi/, host.o aml.o i2c_hid.o)

# zstd's decoder, for SCFF -- the compressed live root (include/fs/scff.h).
# Unpacked by ports/zstd into build/ports/zstd/src and compiled into the kernel
# like uACPI; kernel/scff/ is the host side of it.
ZSTDDIR   = $(BUILD)/ports/zstd/src/lib
KERN_ZSTD = $(addprefix $(BUILD)/zstd/, \
              common/entropy_common.o common/error_private.o \
              common/fse_decompress.o common/zstd_common.o common/xxhash.o \
              common/debug.o decompress/huf_decompress.o \
              decompress/zstd_ddict.o decompress/zstd_decompress.o \
              decompress/zstd_decompress_block.o)
KERN_ZSTD += $(BUILD)/kernel/scff/scff.o

# GMMOS, what runs after a panic, and its micro drivers. See include/gmmos/gmmos.h.
KERN_GMMOS = $(addprefix $(BUILD)/kernel/gmmos/, gmmos.o hidkeys.o ps2.o i2c.o xhci.o)

KERN_PROC = $(addprefix $(BUILD)/kernel/proc/, \
              proc.o mapname.o)

KERN_SYS  = $(addprefix $(BUILD)/kernel/sys/, \
              syscall.o sys_proc.o sys_fs.o sys_mem.o sys_net.o \
              sys_time.o sys_sig.o sys_compat.o sys_poll.o sys_event.o linux_abi.o)

# vectors.o lives alongside trapasm in the arch dir
KERN_ARCH += $(BUILD)/kernel/arch/x86_64/vectors.o

KERNOBJS = $(KERN_ARCH) $(KERN_CORE) $(KERN_DEV) $(KERN_DRIVERS) \
           $(KERN_FS) $(KERN_NET) $(KERN_ACPI) $(KERN_ZSTD) $(KERN_GMMOS) \
           $(KERN_PROC) $(KERN_SYS)
# entry.o must be first in link order; remove it from KERNOBJS for the rule
KERN_NOENTRY = $(filter-out $(BUILD)/kernel/arch/x86_64/entry.o, $(KERNOBJS))
