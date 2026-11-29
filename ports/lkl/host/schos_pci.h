/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LKL's PCI host on SchOS: one PCI device, reached through /dev/pci.
 *
 *     schos_pci_attach("00:03.0", 256 << 20, 0, name, sizeof name);
 *     lkl_init(&lkl_host_ops);
 *     lkl_start_kernel("mem=256M lkl_pci=%s", name);
 *
 * Call it before lkl_init(), once per device: one LKL drives them all, each
 * on a bus of its own (lkl_pci=NAME,NAME,...; patch 0007). It claims the
 * device from the SchOS kernel and puts its lkl_pci= name in `name`. The
 * first call also takes `ram` bytes of physically contiguous DMA memory and
 * installs this host in lkl_host_ops, so that LKL's RAM *is* that memory:
 * every page Linux owns then has a bus address, which is what a device needs
 * and what an IOMMU would otherwise provide. `ram` must match the mem= given
 * to LKL; later calls ignore it.
 *
 * `sel` is a PCI address ("00:03.0", "0000:00:03.0") or "vendor:device" in
 * hex ("8086:10d3"). With `boot_display`, the claim is
 * PCIIOC_CLAIM_BOOT_DISPLAY, which also retires the firmware framebuffer.
 *
 * Returns 0, or a negative errno with a message on stderr.
 */
#ifndef SCHOS_PCI_H
#define SCHOS_PCI_H

int schos_pci_attach(const char *sel, unsigned long ram, int boot_display,
		     char *name, int namecap);

/*
 * Give the device attached last an expansion ROM -- a VBIOS image -- for Linux's
 * pci_map_rom(), after attach and before lkl_start_kernel(). From a file, or
 * from the ACPI VFCT table SchOS publishes, which is where a laptop's
 * firmware leaves its GPUs' VBIOS. 0, or a negative errno.
 */
int schos_pci_set_rom(const void *image, unsigned long len);
int schos_pci_rom_from_vfct(void);

/* Print every PCI device: address, vendor:device, class, driver. */
int schos_pci_list(void);

/* What happened at the device since attach, for a probe tool's summary. */
struct schos_pci_stats {
	unsigned long irqs;          /* interrupts delivered to LKL */
	unsigned long cfg_refused;   /* config writes the kernel said no to */
	unsigned long dma_misses;    /* map_page outside LKL's RAM */
};
void schos_pci_stats(struct schos_pci_stats *out);

#endif
