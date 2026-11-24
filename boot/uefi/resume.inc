/* SPDX-License-Identifier: GPL-2.0-or-later
 * ---------------------------------------------------------------------------
 * Resuming from hibernation
 *
 * The kernel wrote memory into a swap area and turned the machine off
 * (kernel/core/hibernate.c, include/arch/hibimage.h). This finds that image,
 * puts every page back where it was, and jumps into the kernel's resume entry.
 *
 * It is the loader's job rather than a second kernel's, as Windows does it and
 * Linux does not, for the reasons hibernation is unreliable on Linux laptops:
 *
 *  - The firmware reads the disk. Whatever it booted from it can read, with
 *    its own drivers; there is no resume= to get wrong, no initramfs that has
 *    to know the swap partition, and no early kernel driver that has to work
 *    before the real one does.
 *  - An image is only resumed into the kernel that wrote it (the build ID in
 *    the kernel file's ELF note) and on the same firmware (the sum over its
 *    own memory). Anything else -- an updated kernel, a firmware update, a
 *    changed setup screen -- and the image is set aside and the machine boots
 *    normally. The filesystems were written back before the image was taken,
 *    so that loses the session and nothing else.
 *  - The image is marked used before the jump. A resume that dies part-way
 *    is not tried again; the next start is a normal boot.
 *  - Every run of pages has a checksum, checked as it is read. A disk that
 *    gives back something else is a normal boot, not a machine that resumes
 *    into corrupt memory.
 *
 * Runs are mostly LZ4-compressed (include/core/lz4.h): one is read whole,
 * decompressed, checked, and its pages copied where they go. A run that did
 * not compress is read straight there.
 *
 * Putting the pages back is what loading the kernel already does (claim_span,
 * the trampoline): every page of the image whose home is free memory is
 * claimed and read straight home; one whose home is the firmware's boot-time
 * memory -- free after ExitBootServices, not before -- is read into a buffer
 * elsewhere and copied home by the trampoline, after the firmware has gone.
 * ------------------------------------------------------------------------- */

#include "../../include/arch/hibimage.h"
#include "../../include/core/lz4.h"

/* The firmware's own memory, summed: what an image records, and what has to
 * be the same for one to be resumed. Taken first thing, before the loader
 * reserves anything of its own (the console font is reserved memory). */
static UINT64
fw_map_sum(void)
{
    UINTN size, key, dsize;
    UINT32 dver;
    if (EFI_ERROR(map_read(&size, &key, &dsize, &dver)) || !dsize)
        return 0;
    UINT64 s = HIB_SUM_INIT;
    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(mapbuf + off);
        switch (d->Type) {
        case EfiReservedMemoryType:
        case EfiRuntimeServicesCode:
        case EfiRuntimeServicesData:
        case EfiUnusableMemory:
        case EfiACPIReclaimMemory:
        case EfiACPIMemoryNVS:
        case EfiMemoryMappedIO:
        case EfiMemoryMappedIOPortSpace:
        case EfiPalCode: {
            UINT64 rec[3] = { d->Type, d->PhysicalStart, d->NumberOfPages };
            s = hib_sum(s, rec, sizeof rec);
            break;
        }
        }
    }
    return s;
}

static UINT64 fw_sum_now;

static EFI_BLOCK_IO_PROTOCOL *hib_bio;
static struct hib_header hib_hdr;
static UINT8 hib_page[4096] __attribute__((aligned(4096)));

static int
bio_rw(EFI_BLOCK_IO_PROTOCOL *b, UINT64 byteoff, void *buf, UINTN bytes, int write)
{
    UINT32 bs = b->Media->BlockSize;
    EFI_STATUS st = write
        ? b->WriteBlocks(b, b->Media->MediaId, byteoff / bs, bytes, buf)
        : b->ReadBlocks(b, b->Media->MediaId, byteoff / bs, bytes, buf);
    return !EFI_ERROR(st);
}

/* The image's swap area becomes a swap area again: what makes a resume happen
 * at most once. 1 when that is on the disk. */
static int
hib_spoil(void)
{
    if (!bio_rw(hib_bio, 0, hib_page, 4096, 0))
        return 0;
    copy(hib_page + 4086, "SWAPSPACE2", 10);
    if (!bio_rw(hib_bio, 0, hib_page, 4096, 1))
        return 0;
    if (hib_bio->FlushBlocks)
        hib_bio->FlushBlocks(hib_bio);
    return 1;
}

/* A firmware booting quickly connects only the device it boots from: a swap
 * area on another disk -- the NVMe drive, when the machine started from a USB
 * stick -- has no Block I/O yet. Connect every PCI mass-storage controller
 * (class 01), and nothing else: connecting the rest can mean the firmware
 * starting network drivers, which is seconds for nothing. */
#define EFI_PCI_IO_PROTOCOL_GUID \
    { 0x4CF5B200, 0x68B8, 0x4CA5, { 0x9E, 0xEC, 0xB2, 0x3E, 0x3F, 0x50, 0x02, 0x9A } }
typedef struct {
    void *PollMem, *PollIo, *MemRead, *MemWrite, *IoRead, *IoWrite;
    EFI_STATUS (*PciRead)(void *This, UINTN Width, UINT32 Offset, UINTN Count, void *Buffer);
} PCI_IO_HEAD;

static void
connect_storage(void)
{
    EFI_GUID pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
    EFI_HANDLE *h = 0;
    UINTN n = 0;
    if (EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &pci_guid, 0, &n, &h)) || !h)
        return;
    for (UINTN i = 0; i < n; i++) {
        PCI_IO_HEAD *pci = 0;
        UINT32 cls = 0;
        if (EFI_ERROR(BS->HandleProtocol(h[i], &pci_guid, (void **)&pci)) || !pci ||
            EFI_ERROR(pci->PciRead(pci, 2 /* Uint32 */, 8, 1, &cls)))
            continue;
        if ((cls >> 24) == 0x01)
            BS->ConnectController(h[i], 0, 0, 1);
    }
    BS->FreePool(h);
}

static int hib_find_once(void);

static int
hib_find(void)
{
    if (hib_find_once())
        return 1;
    connect_storage();
    return hib_find_once();
}

static int
hib_find_once(void)
{
    EFI_GUID bio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_HANDLE *h = 0;
    UINTN n = 0;
    if (EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &bio_guid, 0, &n, &h)) || !h)
        return 0;
    for (UINTN i = 0; i < n; i++) {
        EFI_BLOCK_IO_PROTOCOL *b = 0;
        if (EFI_ERROR(BS->HandleProtocol(h[i], &bio_guid, (void **)&b)) || !b || !b->Media)
            continue;
        EFI_BLOCK_IO_MEDIA *m = b->Media;
        if (!m->MediaPresent || !m->BlockSize || 4096 % m->BlockSize ||
            (m->LastBlock + 1) * m->BlockSize < 65536)
            continue;
        if (!bio_rw(b, 0, hib_page, 4096, 0))
            continue;
        if (!mem_eq(hib_page + 4086, HIB_SWAP_MAGIC, 10))
            continue;
        struct hib_header *hh = (struct hib_header *)hib_page;
        if (hh->magic != HIB_MAGIC || hh->version != HIB_VERSION || hh->size != sizeof *hh)
            continue;
        copy(&hib_hdr, hh, sizeof hib_hdr);
        UINT64 want = hib_hdr.header_sum;
        hib_hdr.header_sum = 0;
        if (hib_sum(HIB_SUM_INIT, &hib_hdr, sizeof hib_hdr) != want)
            continue;
        hib_hdr.header_sum = want;
        if (m->ReadOnly)
            continue;               /* cannot be marked used: never resumed */
        hib_bio = b;
        BS->FreePool(h);
        return 1;
    }
    BS->FreePool(h);
    return 0;
}

/* The build ID in the kernel file's PT_NOTE, compared with the image's. */
#define PT_NOTE 4
static int
hib_same_kernel(EFI_HANDLE image)
{
    EFI_FILE_PROTOCOL *file = open_kernel(image);
    struct elf64_ehdr eh;
    UINTN n = sizeof eh;
    int same = 0;
    if (EFI_ERROR(file->SetPosition(file, 0)) || EFI_ERROR(file->Read(file, &n, &eh)) ||
        n != sizeof eh)
        goto out;
    for (UINT16 i = 0; i < eh.e_phnum && !same; i++) {
        struct elf64_phdr ph;
        UINTN m = sizeof ph;
        if (EFI_ERROR(file->SetPosition(file, eh.e_phoff + (UINT64)i * eh.e_phentsize)) ||
            EFI_ERROR(file->Read(file, &m, &ph)) || m != sizeof ph)
            break;
        if (ph.p_type != PT_NOTE || ph.p_filesz > sizeof hib_page || ph.p_filesz < 16)
            continue;
        m = (UINTN)ph.p_filesz;
        if (EFI_ERROR(file->SetPosition(file, ph.p_offset)) ||
            EFI_ERROR(file->Read(file, &m, hib_page)) || m != ph.p_filesz)
            continue;
        for (UINTN o = 0; o + 12 <= m; ) {
            UINT32 namesz = *(UINT32 *)(hib_page + o), descsz = *(UINT32 *)(hib_page + o + 4);
            UINT32 type = *(UINT32 *)(hib_page + o + 8);
            UINTN name = o + 12, desc = name + ((namesz + 3) & ~3u);
            if (desc + descsz > m)
                break;
            if (type == 3 && namesz == 4 && mem_eq(hib_page + name, "GNU", 4) &&
                descsz == hib_hdr.build_id_len && descsz <= sizeof hib_hdr.build_id &&
                mem_eq(hib_page + desc, hib_hdr.build_id, descsz))
                same = 1;
            o = desc + ((descsz + 3) & ~3u);
        }
    }
out:
    file->Close(file);
    return same;
}

/* Bitmaps over page frames, in pool memory. */
static UINT8 *tmap, *cmap;      /* in the image; claimed (read straight home) */
static UINT64 hib_maxpfn;
#define BIT(m, p)     (((m)[(p) >> 3] >> ((p) & 7)) & 1)
#define SETBIT(m, p)  ((m)[(p) >> 3] |= (UINT8)(1 << ((p) & 7)))

static struct hib_run *hib_runs;
static UINT8 hib_zbuf[HIB_RUN_MAX * 4096] __attribute__((aligned(4096)));
static UINT8 hib_ubuf[HIB_RUN_MAX * 4096] __attribute__((aligned(4096)));

struct copyent { UINT64 dst, src, len; };
static struct copyent *hib_list;
static UINTN hib_nlist, hib_listcap;

static void
hib_say(const char *why)
{
    serial_puts("schos: the saved session cannot be resumed: ");
    serial_puts(why);
    serial_puts("\r\n");
    if (SPLASH_UP) {
        ui_progress_label(why);
        BS->Stall(2500000);
    }
}

/* Read [slot, slot + npages) of the swap area into dst. */
static int
hib_read_slots(UINT64 slot, UINT64 npages, UINT8 *dst)
{
    while (npages) {
        UINT64 k = npages > 256 ? 256 : npages;            /* a megabyte */
        if (!bio_rw(hib_bio, slot * 4096, dst, (UINTN)(k * 4096), 0))
            return 0;
        slot += k;
        dst += k * 4096;
        npages -= k;
    }
    return 1;
}

/* Past the point of no return -- memory has been claimed and overwritten --
 * a failure spoils the image and restarts the machine, which then boots
 * normally. */
static void __attribute__((noreturn))
hib_fail(const char *why)
{
    hib_spoil();
    hib_say(why);
    BS->Stall(1000000);
    ST->RuntimeServices->ResetSystem(EfiResetCold, 0, 0, 0);
    for (;;)
        __asm__ volatile("hlt");
}

/* A buffer for n pages whose home, from frame pfn, is the firmware's memory:
 * listed for the trampoline to copy home after ExitBootServices. */
static UINT8 *
hib_stage(UINT64 pfn, UINT64 n, int need_low)
{
    if (need_low && ((pfn + n) << 12) > 0x100000000ULL)
        hib_fail("it needs memory above 4 GB this processor cannot map early");
    EFI_PHYSICAL_ADDRESS buf = 0xFFFFFFFFULL;
    EFI_STATUS st = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, (UINTN)n, &buf);
    if (EFI_ERROR(st) && !need_low) {
        buf = 0;
        st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData, (UINTN)n, &buf);
    }
    if (EFI_ERROR(st) || hib_nlist >= hib_listcap)
        hib_fail("no memory to stage it in");
    /* Merge with the previous entry when both ends continue it. */
    if (hib_nlist && hib_list[hib_nlist - 1].dst + hib_list[hib_nlist - 1].len == (pfn << 12) &&
        hib_list[hib_nlist - 1].src + hib_list[hib_nlist - 1].len == buf) {
        hib_list[hib_nlist - 1].len += n << 12;
    } else {
        hib_list[hib_nlist].dst = pfn << 12;
        hib_list[hib_nlist].src = buf;
        hib_list[hib_nlist].len = n << 12;
        hib_nlist++;
    }
    return (UINT8 *)(UINTN)buf;
}

static void tramp_go_list(UINT64 entry, UINT64 fb, struct copyent *list, UINTN n)
    __attribute__((noreturn));
static void build_boot_tables(void);
static void write_handoff_block(UINT64 rsdp, UINT64 smbios);

/* Returns only when there is no image, or one that was set aside before
 * anything was changed. */
static void
try_resume(EFI_HANDLE image)
{
    if (!hib_find())
        return;
    serial_puts("schos: a hibernated session was found\r\n");

    if (!hib_same_kernel(image)) {
        hib_spoil();
        hib_say("the kernel has changed since it was saved");
        return;
    }
    if (hib_hdr.fw_sum != fw_sum_now) {
        hib_spoil();
        hib_say("the firmware has changed since it was saved");
        return;
    }

    /* The table. */
    UINTN tbytes = (UINTN)(hib_hdr.table_pages * 4096);
    EFI_PHYSICAL_ADDRESS tpa = 0xFFFFFFFFULL;
    if (EFI_ERROR(BS->AllocatePages(AllocateMaxAddress, EfiLoaderData,
                                    (UINTN)hib_hdr.table_pages, &tpa))) {
        hib_say("no memory for its table");
        return;
    }
    hib_runs = (struct hib_run *)(UINTN)tpa;
    if (!hib_read_slots(hib_hdr.table_slot, hib_hdr.table_pages, (UINT8 *)hib_runs) ||
        hib_sum(HIB_SUM_INIT, hib_runs, tbytes) != hib_hdr.table_sum) {
        hib_spoil();
        hib_say("its table does not read back correctly");
        return;
    }

    for (UINT64 i = 0; i < hib_hdr.nruns; i++)
        if (!hib_runs[i].npages || hib_runs[i].npages > HIB_RUN_MAX ||
            hib_runs[i].clen > hib_runs[i].npages * 4096u) {
            hib_spoil();
            hib_say("its table is not one this loader reads");
            return;
        }

    hib_maxpfn = 0;
    for (UINT64 i = 0; i < hib_hdr.nruns; i++)
        if (hib_runs[i].pfn + hib_runs[i].npages > hib_maxpfn)
            hib_maxpfn = hib_runs[i].pfn + hib_runs[i].npages;
    UINTN mbytes = (UINTN)(hib_maxpfn / 8 + 1);
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, mbytes, (void **)&tmap)) ||
        EFI_ERROR(BS->AllocatePool(EfiLoaderData, mbytes, (void **)&cmap))) {
        hib_say("no memory for its page maps");
        return;
    }
    zero(tmap, mbytes);
    zero(cmap, mbytes);
    UINT64 ntarget = 0;
    for (UINT64 i = 0; i < hib_hdr.nruns; i++)
        for (UINT64 p = hib_runs[i].pfn; p < hib_runs[i].pfn + hib_runs[i].npages; p++)
            if (!BIT(tmap, p)) {
                SETBIT(tmap, p);
                ntarget++;
            }

    /* The places this loader itself will need after the firmware has gone:
     * the hand-off block and the page tables. Below the kernel; an image does
     * not use them, but say so if one ever does. */
    for (UINT64 p = 0; p < 0x40 && p < hib_maxpfn; p++)
        if (BIT(tmap, p)) {
            hib_spoil();
            hib_say("it uses the memory this loader hands over in");
            return;
        }

    /* Where every page goes, against the memory map now: free memory is
     * claimed and read straight into; the firmware's boot-time memory and this
     * loader's own are staged; anything else -- runtime services, ACPI, a
     * hole -- means this is not the machine, or not the memory, it was. */
    UINTN size, key, dsize;
    UINT32 dver;
    if (EFI_ERROR(map_read(&size, &key, &dsize, &dver)) || !dsize) {
        hib_say("no memory map");
        return;
    }
    static UINT8 snap[MAPBUF_BYTES];
    copy(snap, mapbuf, size);
    UINT64 covered = 0;
    int bad = 0;
    for (UINTN off = 0; off + dsize <= size && !bad; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(snap + off);
        UINT64 a = d->PhysicalStart >> 12, b = a + d->NumberOfPages;
        if (a >= hib_maxpfn)
            continue;
        if (b > hib_maxpfn) b = hib_maxpfn;
        int ok = d->Type == EfiConventionalMemory || d->Type == EfiBootServicesCode ||
                 d->Type == EfiBootServicesData || d->Type == EfiLoaderCode ||
                 d->Type == EfiLoaderData || d->Type == EfiReservedMemoryType;
        for (UINT64 p = a; p < b; p++) {
            if (!BIT(tmap, p))
                continue;
            if (!ok) { bad = 1; break; }
            covered++;
        }
        if (bad || d->Type != EfiConventionalMemory)
            continue;
        /* Claim each stretch of the image's pages in this free range. */
        for (UINT64 p = a; p < b; ) {
            if (!BIT(tmap, p)) { p++; continue; }
            UINT64 q = p;
            while (q < b && BIT(tmap, q))
                q++;
            EFI_PHYSICAL_ADDRESS at = p << 12;
            if (!EFI_ERROR(BS->AllocatePages(AllocateAddress, EfiLoaderData,
                                             (UINTN)(q - p), &at)))
                for (UINT64 k = p; k < q; k++)
                    SETBIT(cmap, k);
            p = q;
        }
    }
    if (bad || covered != ntarget) {
        hib_spoil();
        hib_say("the memory it needs is not free memory on this machine now");
        return;
    }
    /* Reserved memory is only ever the console font this loader reserved in
     * the boot that wrote the image -- and it is not reserved now. A page of
     * the image in memory reserved now is something else's. */
    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(snap + off);
        if (d->Type != EfiReservedMemoryType)
            continue;
        UINT64 a = d->PhysicalStart >> 12, b = a + d->NumberOfPages;
        for (UINT64 p = a; p < b && p < hib_maxpfn; p++)
            if (BIT(tmap, p)) {
                hib_spoil();
                hib_say("it overlaps memory the firmware reserves");
                return;
            }
    }

    /* The staged stretches, counted, so the list is allocated once -- now,
     * after every free page of the image was claimed, so that it and the
     * buffers below can only land outside the image. */
    /* Each staged stretch of a run is one entry (runs are at most
     * HIB_RUN_MAX pages); counted the old way, which is more than enough. */
    UINTN nseg = 0;
    for (UINT64 i = 0; i < hib_hdr.nruns; i++) {
        struct hib_run *r = &hib_runs[i];
        UINT64 len = 0;
        for (UINT64 k = 0; k <= r->npages; k++) {
            if (k < r->npages && !BIT(cmap, r->pfn + k)) {
                len++;
                continue;
            }
            if (len)
                nseg += (UINTN)(len / 256 + 1);
            len = 0;
        }
    }
    hib_listcap = nseg + 1;
    EFI_PHYSICAL_ADDRESS lpa = 0xFFFFFFFFULL;
    if (EFI_ERROR(BS->AllocatePages(AllocateMaxAddress, EfiLoaderData,
                                    (UINTN)((hib_listcap * sizeof(struct copyent) + 4095) / 4096),
                                    &lpa))) {
        hib_say("no memory for its copy list");
        return;
    }
    hib_list = (struct copyent *)(UINTN)lpa;
    hib_nlist = 0;

    /* The framebuffer, in the mode the image was taken in: the kernel draws
     * where it drew before. */
    {
        EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
        EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
        BS->LocateProtocol(&gop_guid, 0, (void **)&gop);
        gop = pick_gop(gop);
        if (gop && gop->Mode && gop->Mode->Info &&
            (gop->Mode->Info->HorizontalResolution != hib_hdr.fb_width ||
             gop->Mode->Info->VerticalResolution != hib_hdr.fb_height)) {
            for (UINT32 m = 0; m < gop->Mode->MaxMode; m++) {
                EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mi;
                if (query_mode(gop, m, &mi) && mi.HorizontalResolution == hib_hdr.fb_width &&
                    mi.VerticalResolution == hib_hdr.fb_height) {
                    gop->SetMode(gop, m);
                    break;
                }
            }
        }
        struct ui_fb uifb;
        if (gop && gop_framebuffer(gop, &uifb)) {
            handoff.base = gop->Mode->FrameBufferBase;
            handoff.size = gop->Mode->FrameBufferSize;
            handoff.width = uifb.width;
            handoff.height = uifb.height;
            handoff.stride = uifb.stride;
            handoff.format = gop_pixel_format(gop->Mode->Info);
            if (ST && ST->ConOut)
                ST->ConOut->ClearScreen(ST->ConOut);
            ui_init(&uifb);
            ui_splash(0);
            SPLASH_UP = ui_active();
        }
    }

    /* Read it. */
    ui_progress_begin("Resuming SchOS", (ui_u32)(hib_hdr.npages ? hib_hdr.npages : 1));
    UINT64 done = 0;
    int need_low = !gb_pages();
    for (UINT64 i = 0; i < hib_hdr.nruns; i++) {
        struct hib_run *r = &hib_runs[i];
        UINT64 s = HIB_SUM_INIT;
        if (r->clen) {
            UINT64 ns = (r->clen + 4095) / 4096;
            if (!hib_read_slots(r->slot, ns, hib_zbuf))
                hib_fail("the disk would not read it");
            if (lz4_decompress(hib_zbuf, r->clen, hib_ubuf, (UINTN)r->npages * 4096) !=
                (long)(r->npages * 4096))
                hib_fail("it does not read back the way it was written");
            s = hib_sum(s, hib_ubuf, (UINTN)r->npages * 4096);
        }
        for (UINT64 k = 0; k < r->npages; ) {
            int c = BIT(cmap, r->pfn + k);
            UINT64 e = k;
            while (e < r->npages && BIT(cmap, r->pfn + e) == c)
                e++;
            UINT8 *dst = c ? (UINT8 *)(UINTN)((r->pfn + k) << 12)
                           : hib_stage(r->pfn + k, e - k, need_low);
            if (r->clen) {
                copy(dst, hib_ubuf + k * 4096, (UINTN)((e - k) << 12));
            } else {
                if (!hib_read_slots(r->slot + k, e - k, dst))
                    hib_fail("the disk would not read it");
                s = hib_sum(s, dst, (e - k) << 12);
            }
            done += e - k;
            k = e;
        }
        ui_progress_tick((ui_u32)done);
        if (s != r->sum)
            hib_fail("it does not read back the way it was written");
    }

    /* Used, before anything else can go wrong. */
    if (!hib_spoil())
        hib_fail("its swap area cannot be written to");

    kern_lo = 0x1000000;
    tramp_reserve();
    if (BIT(tmap, tramp_page >> 12) || (low_pds && BIT(tmap, low_pds >> 12)))
        hib_fail("the loader's last page is inside the image");

    UINT64 rsdp = find_rsdp();
    UINT64 smbios = find_smbios();
    ui_progress_label("Starting the saved session");
    serial_puts("schos: image read; starting the saved session\r\n");

    EFI_STATUS st = map_read(&size, &key, &dsize, &dver);
    if (EFI_ERROR(st)) die(L"GetMemoryMap failed", st);
    st = BS->ExitBootServices(image, key);
    if (EFI_ERROR(st)) {
        st = map_read(&size, &key, &dsize, &dver);
        if (EFI_ERROR(st)) die(L"GetMemoryMap failed on retry", st);
        st = BS->ExitBootServices(image, key);
        if (EFI_ERROR(st)) die(L"ExitBootServices failed", st);
    }
    __asm__ volatile("cli");

    write_handoff_block(rsdp, smbios);
    build_boot_tables();
    tramp_go_list(hib_hdr.resume_entry, handoff.base, hib_list, hib_nlist);
}

/* tramp_go(), with a copy list that lives elsewhere: an image's can be far
 * longer than the trampoline page holds. */
static void
tramp_go_list(UINT64 entry, UINT64 fb, struct copyent *list, UINTN n)
{
    UINT8 *page = (UINT8 *)(UINTN)tramp_page;
    copy(page, schos_tramp, (UINTN)(schos_tramp_end - schos_tramp));
    typedef void __attribute__((sysv_abi)) tramp_fn(void *, UINT64, UINT64,
                                                    UINT64, UINT64, UINT64);
    tramp_fn *go = (tramp_fn *)page;
    go(list, n, entry, fb, PML4_ADDR, tramp_page + 4096);
    for (;;)
        __asm__ volatile("hlt");
}
