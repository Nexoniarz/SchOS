/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef LKL_HOST_PCIUSER_H
#define LKL_HOST_PCIUSER_H
/*
 * /dev/pci, as include/dev/pciuser.h spells it. A copy, not an include: these
 * files build against LKL's headers and musl, not SchOS's kernel headers.
 */

struct pciuser_bar {
	unsigned long long base, size;
	unsigned int flags, pad;
};
#define PCIUSER_BAR_MMIO 0x01
#define PCIUSER_BAR_IO   0x02
struct pciuser_info {
	unsigned int index;
	unsigned char bus, slot, func, header_type;
	unsigned short vendor, device;
	unsigned char class, subclass, prog_if, revision;
	unsigned char irq, claimed, boot_display, pad;
	char driver[16];
	struct pciuser_bar bar[6];
};
struct pciuser_cfg { unsigned int index, offset, value, pad; };
struct pciuser_cfgw { unsigned int index, offset, size, value; };
struct pciuser_dma { unsigned long long size, uaddr, paddr; };

#define PCIIOC_COUNT              0x9000
#define PCIIOC_INFO               0x9001
#define PCIIOC_CLAIM              0x9002
#define PCIIOC_DMA                0x9004
#define PCIIOC_IRQ                0x9005
#define PCIIOC_CFG                0x9006
#define PCIIOC_CLAIM_BOOT_DISPLAY 0x9009
#define PCIIOC_CFG_WRITE          0x900A

#endif
