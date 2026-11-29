// SPDX-License-Identifier: GPL-2.0-or-later
//
// LKL's PCI host on SchOS. See schos_pci.h for how it is used.
//
// LKL's PCI layer (arch/lkl/drivers/pci.c) asks its host for ten things,
// struct lkl_dev_pci_ops; LKL's own host for them is VFIO
// (tools/lkl/lib/vfio_pci.c), and this is the same set over /dev/pci
// (include/dev/pciuser.h in the SchOS tree):
//
//   config space   PCIIOC_CFG and PCIIOC_CFG_WRITE. The kernel refuses writes
//                  to the BARs and to MSI/MSI-X, so BAR sizing -- Linux
//                  writes ones and reads back the mask -- is answered here,
//                  and the MSI capabilities are taken out of the list Linux
//                  walks: the kernel has already pointed the device's MSI at
//                  its own vector, and Linux sees an INTx device.
//   BARs           mmap of /dev/pci at the BAR's physical address. The
//                  pointer is handed to Linux as the resource itself, and this
//                  host's ioremap/iomem_access recognise it, so readl() is
//                  one load and a 256 MB VRAM aperture is one mapping --
//                  LKL's own iomem table caps a region at 16 MB.
//   DMA            no IOMMU, so LKL's RAM is a block of physically contiguous
//                  memory from PCIIOC_DMA, and a bus address is
//                  paddr + (vaddr - base). In LKL's MMU mode (which DRM
//                  needs) that block is LKL's "physical" memory: its
//                  shmem_mmap maps pages of it wherever Linux says, by
//                  mmap of /dev/pci at the block's physical address.
//   expansion ROM  emulated, from a VBIOS image the host supplies
//                  (schos_pci_rom_from_vfct: the ACPI VFCT table SchOS
//                  publishes), because LKL has no ACPI to find it in and an
//                  APU has no ROM to read. Linux's pci_map_rom() gets it.
//   interrupts     a thread blocks in read() on /dev/pci, raises LKL's IRQ,
//                  waits for the driver to clear the device's interrupt
//                  status (INTx is level-triggered) and re-arms with write().

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <lkl.h>
#include <lkl_host.h>

#include "schos_pci.h"

#include "pciuser.h"

// --- the devices ---------------------------------------------------------------

struct lkl_pci_dev {
	char name[16];               // the lkl_pci= name: its address, 0000:bb:ss.f
	int fd, irqfd;
	struct pciuser_info info;
	uint32_t bar_orig[6];        // the BAR registers as the kernel left them
	int bar_sizing[6];           // Linux wrote ones; answer with the mask
	uint32_t rom_orig;
	// Bytes of the capability list to show differently, so MSI and MSI-X
	// are skipped: offset -> value. 0x34 and each kept capability's next.
	int nover;
	struct { uint8_t off, val; } over[48];
	void *bar_map[6];
	// The emulated expansion ROM: a VBIOS image, and what the BAR at 0x30
	// reads as -- an address no device has, the size while Linux sizes it.
	uint8_t *rom;
	unsigned long rom_len, rom_size;
	int rom_sizing;
	uint32_t rom_bar;
	int irq;
	volatile int quit;
	lkl_thread_t irq_thread;
};

// Every device this LKL drives (lkl_pci=a,b,c; patch 0007: a bus each).
#define MAXDEV 16
static struct lkl_pci_dev devs[MAXDEV];
static int ndev;

// LKL's RAM: one block of DMA memory, shared by all of them -- DMA memory is
// the process's, not a device's, and with no IOMMU any device may be given
// any address in it. ram_va is where this process got it; lkl_va where LKL
// sees it (the same, unless LKL has an MMU and maps it at
// CONFIG_LKL_MEMORY_START itself). ramfd: /dev/pci, for mapping it.
static uint8_t *ram_va, *lkl_va;
static int ramfd = -1;
static uint64_t ram_pa;
static unsigned long ram_size;
static int ram_given;

static struct schos_pci_stats stats;

static void *(*lkl_page_alloc)(unsigned long);
static void *(*lkl_ioremap_orig)(long, int);
static int (*lkl_iomem_access_orig)(const volatile void *, void *, int, int);

static uint32_t cfg32(struct lkl_pci_dev *d, unsigned int off)
{
	struct pciuser_cfg c = { .index = d->info.index, .offset = off & 0xFC };
	if (ioctl(d->fd, PCIIOC_CFG, &c) < 0)
		return 0xFFFFFFFF;
	return c.value;
}

static uint8_t cfg8(struct lkl_pci_dev *d, unsigned int off)
{
	return cfg32(d, off) >> ((off & 3) * 8);
}

// Walk the capability list once and decide what Linux sees of it.
static void hide_msi(struct lkl_pci_dev *d)
{
	uint8_t at, prev = 0x34;     // the byte that points at `at`
	int guard;

	if (!(cfg32(d, 0x04) & (0x10u << 16)))   // status: capability list
		return;
	at = cfg8(d, 0x34) & 0xFC;
	for (guard = 0; at >= 0x40 && guard < 48; guard++) {
		uint8_t id = cfg8(d, at), next = cfg8(d, at + 1) & 0xFC;
		if (id == 0x05 || id == 0x11) {
			// Skip it: whatever pointed here now points past it.
			int i;
			for (i = 0; i < d->nover; i++)
				if (d->over[i].off == prev)
					break;
			if (i == d->nover)
				d->nover++;
			d->over[i].off = prev;
			d->over[i].val = next;
		} else {
			prev = at + 1;
		}
		at = next;
	}
}

// --- config space -------------------------------------------------------------

#define ROM_FAKE_BASE 0xFEF00000u    // the ROM BAR's address; never decoded

static int bar_slot(int where)
{
	return (where >= 0x10 && where < 0x28) ? (where - 0x10) / 4 : -1;
}

// What a BAR register reads as while Linux is sizing it.
static uint32_t bar_mask(struct lkl_pci_dev *d, int slot)
{
	uint32_t orig = d->bar_orig[slot];
	uint64_t size = d->info.bar[slot].size;

	if (d->info.bar[slot].base && size) {
		if (orig & 1)                                  // I/O
			return (uint32_t)(~(size - 1)) | (orig & 0x3);
		return (uint32_t)(~(size - 1)) | (orig & 0xF);
	}
	// The upper half of a 64-bit BAR: the slot below it says how big.
	if (slot > 0 && (d->bar_orig[slot - 1] & 0x7) == 0x4 &&
	    d->info.bar[slot - 1].size)
		return (uint32_t)(~(d->info.bar[slot - 1].size - 1) >> 32);
	return 0;
}

static uint32_t read_dword(struct lkl_pci_dev *d, unsigned int off)
{
	int slot = bar_slot(off);
	uint32_t v;

	if (slot >= 0)
		return d->bar_sizing[slot] ? bar_mask(d, slot) : d->bar_orig[slot];
	if (off == 0x30) {
		if (!d->rom)
			return d->rom_orig;
		if (d->rom_sizing)
			return (uint32_t)~(d->rom_size - 1) & 0xFFFFF800u;
		return d->rom_bar;
	}
	v = cfg32(d, off);
	for (int i = 0; i < d->nover; i++)
		if ((d->over[i].off & 0xFC) == off) {
			int sh = (d->over[i].off & 3) * 8;
			v = (v & ~(0xFFu << sh)) | ((uint32_t)d->over[i].val << sh);
		}
	return v;
}

static int schos_pci_read(struct lkl_pci_dev *d, int where, int size, void *val)
{
	uint32_t v;

	if (where >= 0x100) {        // no extended config space through mechanism #1
		memset(val, 0xFF, size);
		return size;
	}
	v = read_dword(d, where & 0xFC) >> ((where & 3) * 8);
	switch (size) {
	case 1: *(uint8_t *)val = v; break;
	case 2: *(uint16_t *)val = v; break;
	case 4: *(uint32_t *)val = v; break;
	default: return 0;
	}
	return size;
}

static int schos_pci_write(struct lkl_pci_dev *d, int where, int size, void *val)
{
	uint32_t v = size == 1 ? *(uint8_t *)val :
		     size == 2 ? *(uint16_t *)val : *(uint32_t *)val;
	int slot = bar_slot(where);
	struct pciuser_cfgw w;

	if (where >= 0x100)
		return size;
	if (slot >= 0) {
		// Ones are sizing; anything else is putting it back, or a move
		// the kernel would refuse. The device stays where it is.
		if (size == 4)
			d->bar_sizing[slot] = (v == 0xFFFFFFFF ||
					       (v & ~0xFu) == 0xFFFFFFF0u);
		return size;
	}
	if (where >= 0x30 && where < 0x34) {
		// The real ROM is not moved; the emulated one only remembers.
		if (d->rom && where == 0x30 && size == 4) {
			d->rom_sizing = (v & 0xFFFFF800u) == 0xFFFFF800u;
			if (!d->rom_sizing)
				d->rom_bar = ROM_FAKE_BASE | (v & 1);
		}
		return size;
	}
	w.index = d->info.index;
	w.offset = where;
	w.size = size;
	w.value = v;
	if (ioctl(d->fd, PCIIOC_CFG_WRITE, &w) < 0)
		stats.cfg_refused++;
	return size;
}

// --- BARs -----------------------------------------------------------------------

static void *schos_resource_alloc(struct lkl_pci_dev *d, unsigned long size, int i)
{
	void *p;

	if (i == 6)                  // PCI_ROM_RESOURCE: the emulated ROM
		return d->rom;
	if (i < 0 || i > 5 || !(d->info.bar[i].flags & PCIUSER_BAR_MMIO))
		return NULL;
	if (d->bar_map[i])
		return d->bar_map[i];
	if (size > d->info.bar[i].size)
		size = d->info.bar[i].size;
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd,
		 (off_t)d->info.bar[i].base);
	if (p == MAP_FAILED) {
		fprintf(stderr, "schos-pci: BAR%d (%llu KB at 0x%llx): mmap: %s\n",
			i, d->info.bar[i].size >> 10, d->info.bar[i].base,
			strerror(errno));
		return NULL;
	}
	d->bar_map[i] = p;
	return p;
}

static int in_bar(const volatile void *addr, int size)
{
	uintptr_t a = (uintptr_t)addr;

	for (int k = 0; k < ndev; k++) {
		struct lkl_pci_dev *d = &devs[k];
		for (int i = 0; i < 6; i++) {
			uintptr_t b = (uintptr_t)d->bar_map[i];
			if (b && a >= b && a + size <= b + d->info.bar[i].size)
				return 1;
		}
		if (d->rom && a >= (uintptr_t)d->rom &&
		    a + size <= (uintptr_t)d->rom + d->rom_size)
			return 1;
	}
	return 0;
}

static void *schos_ioremap(long addr, int size)
{
	if (in_bar((void *)addr, size))
		return (void *)addr;
	return lkl_ioremap_orig ? lkl_ioremap_orig(addr, size) : NULL;
}

static int schos_iomem_access(const volatile void *addr, void *res, int size,
			      int write)
{
	if (!in_bar(addr, size))
		return lkl_iomem_access_orig ?
		       lkl_iomem_access_orig(addr, res, size, write) : -1;
	switch (size) {
	case 1:
		if (write) *(volatile uint8_t *)addr = *(uint8_t *)res;
		else *(uint8_t *)res = *(volatile uint8_t *)addr;
		break;
	case 2:
		if (write) *(volatile uint16_t *)addr = *(uint16_t *)res;
		else *(uint16_t *)res = *(volatile uint16_t *)addr;
		break;
	case 4:
		if (write) *(volatile uint32_t *)addr = *(uint32_t *)res;
		else *(uint32_t *)res = *(volatile uint32_t *)addr;
		break;
	case 8:
		if (write) *(volatile uint64_t *)addr = *(uint64_t *)res;
		else *(uint64_t *)res = *(volatile uint64_t *)addr;
		break;
	default:
		return -1;
	}
	return 0;
}

// --- DMA ---------------------------------------------------------------------------

static void *schos_page_alloc(unsigned long size)
{
	// The first page_alloc is LKL's RAM (arch/lkl/mm/bootmem.c).
	if (!ram_given && ram_va) {
		if (size > ram_size) {
			fprintf(stderr, "schos-pci: LKL wants %lu MB of RAM, %lu MB "
				"was set aside -- give the same mem=\n",
				size >> 20, ram_size >> 20);
			return NULL;
		}
		ram_given = 1;
		lkl_va = ram_va;
		return ram_va;
	}
	return lkl_page_alloc ? lkl_page_alloc(size) : NULL;
}

// LKL with an MMU: its physical memory is the DMA block.
static void schos_shmem_init(unsigned long size)
{
	if (size > ram_size)
		fprintf(stderr, "schos-pci: LKL wants %lu MB of RAM, %lu MB was "
			"set aside -- give the same mem=\n", size >> 20,
			ram_size >> 20);
}

static void *schos_shmem_mmap(void *addr, unsigned long pg_off,
			      unsigned long size, enum lkl_prot prot)
{
	void *p;

	(void)prot;
	if (pg_off + size > ram_size)
		return NULL;
	p = mmap(addr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_SHARED | MAP_FIXED, ramfd, (off_t)(ram_pa + pg_off));
	if (p == MAP_FAILED) {
		fprintf(stderr, "schos-pci: mapping LKL RAM +0x%lx at %p: %s\n",
			pg_off, addr, strerror(errno));
		return NULL;
	}
	if (pg_off == 0 && size == ram_size && !lkl_va)
		lkl_va = p;              // bootmem: the whole of it, once
	return p;
}

static unsigned long long schos_map_page(struct lkl_pci_dev *d, void *vaddr,
					 unsigned long size)
{
	uint8_t *p = vaddr;

	(void)d;
	if (lkl_va && p >= lkl_va && p + size <= lkl_va + ram_size)
		return ram_pa + (uint64_t)(p - lkl_va);
	stats.dma_misses++;
	fprintf(stderr, "schos-pci: DMA from %p (%lu bytes), outside LKL's RAM\n",
		vaddr, size);
	return 0;
}

static void schos_unmap_page(struct lkl_pci_dev *d, unsigned long long h,
			     unsigned long size)
{
	(void)d; (void)h; (void)size;
}

// --- interrupts ----------------------------------------------------------------------

static void irq_thread(void *arg)
{
	struct lkl_pci_dev *d = arg;
	struct timespec ms = { 0, 1000 * 1000 };
	unsigned long long n;

	while (!d->quit) {
		if (read(d->irqfd, &n, sizeof n) != sizeof n) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "schos-pci: interrupt read: %s\n",
				strerror(errno));
			return;
		}
		stats.irqs++;
		lkl_trigger_irq(d->irq);
		// INTx stays asserted until the driver clears the cause at the
		// device; status bit 3 says whether it has. With MSI it is
		// never set and this falls straight through.
		for (int i = 0; i < 1000 && (cfg32(d, 0x04) & (0x08u << 16)); i++) {
			nanosleep(&ms, NULL);
			if (i % 10 == 9)
				lkl_trigger_irq(d->irq);
		}
		if (write(d->irqfd, &n, sizeof n) < 0)
			fprintf(stderr, "schos-pci: re-arm: %s\n", strerror(errno));
	}
}

static int schos_irq_init(struct lkl_pci_dev *d, int irq)
{
	int idx = d->info.index;

	d->irqfd = open("/dev/pci", O_RDWR);
	if (d->irqfd < 0 || ioctl(d->irqfd, PCIIOC_IRQ, &idx) < 0) {
		fprintf(stderr, "schos-pci: PCIIOC_IRQ: %s\n", strerror(errno));
		return -1;
	}
	d->irq = irq;
	d->irq_thread = lkl_host_ops.thread_create(irq_thread, d);
	return d->irq_thread ? 0 : -1;
}

static int schos_msi_init(struct lkl_pci_dev *d, int type, int nvec, int *irqs)
{
	(void)d; (void)type; (void)nvec; (void)irqs;
	return -1;                   // hidden from Linux; see hide_msi()
}

static void schos_msi_teardown(struct lkl_pci_dev *d, int type)
{
	(void)d; (void)type;
}

// --- attach -------------------------------------------------------------------------

static struct lkl_pci_dev *schos_pci_add(const char *name, void *kernel_ram,
					 unsigned long size)
{
	if (!lkl_va || (uint8_t *)kernel_ram < lkl_va ||
	    (uint8_t *)kernel_ram + size > lkl_va + ram_size)
		fprintf(stderr, "schos-pci: LKL's RAM is not the DMA block; "
			"DMA will fail\n");
	for (int i = 0; i < ndev; i++)
		if (!strcmp(devs[i].name, name))
			return &devs[i];
	return NULL;
}

static void schos_pci_remove(struct lkl_pci_dev *d)
{
	d->quit = 1;
}

static struct lkl_dev_pci_ops schos_pci_ops = {
	.add = schos_pci_add,
	.remove = schos_pci_remove,
	.irq_init = schos_irq_init,
	.msi_init = schos_msi_init,
	.msi_teardown = schos_msi_teardown,
	.read = schos_pci_read,
	.write = schos_pci_write,
	.resource_alloc = schos_resource_alloc,
	.map_page = schos_map_page,
	.unmap_page = schos_unmap_page,
};

static int matches(const struct pciuser_info *in, const char *sel)
{
	unsigned int a, b, c, dom;

	if (sscanf(sel, "%x:%x:%x.%x", &dom, &a, &b, &c) == 4 ||
	    (dom = 0, sscanf(sel, "%x:%x.%x", &a, &b, &c) == 3))
		return in->bus == a && in->slot == b && in->func == c;
	if (sscanf(sel, "%x:%x", &a, &b) == 2)
		return in->vendor == a && in->device == b;
	return 0;
}

// LKL's RAM, and this host in lkl_host_ops: once, with the first device.
static int setup_ram(unsigned long ram)
{
	struct pciuser_dma dma;

	ramfd = open("/dev/pci", O_RDWR | O_CLOEXEC);
	if (ramfd < 0) {
		fprintf(stderr, "schos-pci: /dev/pci: %s\n", strerror(errno));
		return -errno;
	}
	memset(&dma, 0, sizeof dma);
	dma.size = ram;
	if (ioctl(ramfd, PCIIOC_DMA, &dma) < 0) {
		int e = errno;
		fprintf(stderr, "schos-pci: %lu MB of DMA memory for LKL's RAM: %s\n",
			ram >> 20, strerror(e));
		return -e;
	}
	ram_va = (uint8_t *)(uintptr_t)dma.uaddr;
	ram_pa = dma.paddr;
	ram_size = ram;

	lkl_page_alloc = lkl_host_ops.page_alloc;
	lkl_host_ops.page_alloc = schos_page_alloc;
	lkl_ioremap_orig = lkl_host_ops.ioremap;
	lkl_host_ops.ioremap = schos_ioremap;
	lkl_iomem_access_orig = lkl_host_ops.iomem_access;
	lkl_host_ops.iomem_access = schos_iomem_access;
	lkl_host_ops.shmem_init = schos_shmem_init;
	lkl_host_ops.shmem_mmap = schos_shmem_mmap;
	lkl_host_ops.pci_ops = &schos_pci_ops;
	fprintf(stderr, "schos-pci: LKL RAM %lu MB at physical 0x%llx\n",
		ram >> 20, (unsigned long long)ram_pa);
	return 0;
}

int schos_pci_attach(const char *sel, unsigned long ram, int boot_display,
		     char *name, int namecap)
{
	struct lkl_pci_dev *d;
	int n = 0, i, e;

	if (ndev == MAXDEV) {
		fprintf(stderr, "schos-pci: %d devices is the most one LKL takes\n",
			MAXDEV);
		return -ENOSPC;
	}
	if (ramfd < 0 && (e = setup_ram(ram)) < 0)
		return e;
	d = &devs[ndev];
	memset(d, 0, sizeof *d);
	d->fd = open("/dev/pci", O_RDWR | O_CLOEXEC);
	if (d->fd < 0) {
		fprintf(stderr, "schos-pci: /dev/pci: %s\n", strerror(errno));
		return -errno;
	}
	if (ioctl(d->fd, PCIIOC_COUNT, &n) < 0)
		return -errno;
	for (i = 0; i < n; i++) {
		d->info.index = i;
		if (ioctl(d->fd, PCIIOC_INFO, &d->info) == 0 && matches(&d->info, sel))
			break;
	}
	if (i == n) {
		fprintf(stderr, "schos-pci: no PCI device %s\n", sel);
		close(d->fd);
		return -ENODEV;
	}
	if (ioctl(d->fd, boot_display ? PCIIOC_CLAIM_BOOT_DISPLAY : PCIIOC_CLAIM,
		  &i) < 0) {
		e = errno;
		fprintf(stderr, "schos-pci: claiming %02x:%02x.%x (driver %s): %s\n",
			d->info.bus, d->info.slot, d->info.func,
			d->info.driver[0] ? d->info.driver : "none", strerror(e));
		close(d->fd);
		return -e;
	}
	ioctl(d->fd, PCIIOC_INFO, &d->info);      // the claim changes `driver`

	for (i = 0; i < 6; i++)
		d->bar_orig[i] = cfg32(d, 0x10 + 4 * i);
	d->rom_orig = cfg32(d, 0x30);
	hide_msi(d);
	snprintf(d->name, sizeof d->name, "%04x:%02x:%02x.%x", 0, d->info.bus,
		 d->info.slot, d->info.func);
	ndev++;

	snprintf(name, namecap, "%s", d->name);
	fprintf(stderr, "schos-pci: %s %04x:%04x claimed%s\n", d->name,
		d->info.vendor, d->info.device,
		d->nover ? "; MSI hidden, the kernel routes it" : "");
	return 0;
}

int schos_pci_set_rom(const void *image, unsigned long len)
{
	struct lkl_pci_dev *d = &devs[ndev - 1];
	unsigned long size = 2048;

	if (!ndev || !len)
		return -EINVAL;
	while (size < len)
		size <<= 1;
	d->rom = calloc(1, size);    // the ROM BAR spans a power of two
	if (!d->rom)
		return -ENOMEM;
	memcpy(d->rom, image, len);
	d->rom_len = len;
	d->rom_size = size;
	d->rom_bar = ROM_FAKE_BASE;
	return 0;
}

// The VFCT table: an ACPI header, a UUID, the offset of the first image, and
// images, each a header naming its PCI function and vendor:device and then
// the VBIOS. Layout from Linux's amdgpu_acpi_vfct_bios().
int schos_pci_rom_from_vfct(void)
{
	struct lkl_pci_dev *d = &devs[ndev - 1];
	FILE *f;

	if (!ndev)
		return -EINVAL;
	f = fopen("/sys/firmware/acpi/tables/VFCT", "rb");
	static uint8_t t[4 << 20];
	size_t n;
	uint32_t off;

	if (!f)
		return -ENOENT;
	n = fread(t, 1, sizeof t, f);
	fclose(f);
	if (n < 36 + 16 + 8)
		return -EINVAL;
	memcpy(&off, t + 36 + 16, 4);              // VBIOSImageOffset
	while (off + 28 <= n) {
		uint32_t bus, dev, fn, len;
		uint16_t ven, did;
		memcpy(&bus, t + off, 4);
		memcpy(&dev, t + off + 4, 4);
		memcpy(&fn, t + off + 8, 4);
		memcpy(&ven, t + off + 12, 2);
		memcpy(&did, t + off + 14, 2);
		memcpy(&len, t + off + 24, 4);         // ImageLength
		if (!len || off + 28 + len > n)
			break;
		if (bus == d->info.bus && dev == d->info.slot && fn == d->info.func &&
		    ven == d->info.vendor && did == d->info.device) {
			fprintf(stderr, "schos-pci: VBIOS from ACPI VFCT, %u KB\n",
				len >> 10);
			return schos_pci_set_rom(t + off + 28, len);
		}
		off += 28 + len;
	}
	return -ENODEV;
}

int schos_pci_list(void)
{
	struct pciuser_info in;
	int fd = open("/dev/pci", O_RDWR), n = 0;

	if (fd < 0 || ioctl(fd, PCIIOC_COUNT, &n) < 0) {
		fprintf(stderr, "schos-pci: /dev/pci: %s\n", strerror(errno));
		return -1;
	}
	for (int i = 0; i < n; i++) {
		in.index = i;
		if (ioctl(fd, PCIIOC_INFO, &in) < 0)
			continue;
		printf("%02x:%02x.%x %04x:%04x class %02x%02x driver=%s%s\n",
		       in.bus, in.slot, in.func, in.vendor, in.device, in.class,
		       in.subclass, in.driver[0] ? in.driver : "none",
		       in.boot_display ? " boot-display" : "");
	}
	close(fd);
	return 0;
}

void schos_pci_stats(struct schos_pci_stats *out)
{
	*out = stats;
}
