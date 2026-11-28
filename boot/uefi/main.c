// SPDX-License-Identifier: GPL-2.0-or-later
//
// SchOS UEFI loader.
//
// The BIOS path and this one meet at a contract, not at shared code: see
// boot/README.md. This loader's whole job is to arrive at that contract from
// the other direction.
//
//   1. find the kernel on the volume this image was loaded from
//   2. load its ELF PT_LOAD segments to their physical addresses
//   3. record the framebuffer where kernel/dev/vga.c looks for it
//   4. translate the UEFI memory map into the E820 entries
//      kernel/arch/x86_64/e820.c already parses
//   5. ExitBootServices
//   6. build the page tables the kernel's 64-bit entry expects, and jump
//
// Step 6 is why kernel/arch/x86_64/entry.S grew a `sch64_header`. The
// multiboot entry is 32-bit code that climbs into long mode itself; the
// firmware has already put us there, and dropping back down only to climb out
// again is a mode switch whose failure mode is a triple fault with no console.
// The kernel publishes its 64-bit entry instead, and this jumps straight to it.
//
// Nothing here allocates after ExitBootServices, and nothing calls a firmware
// service after it either -- there are none. Everything the jump needs is
// computed before.

#include "efi.h"
#include "../../include/arch/schboot.h"
#include "../common/ui.h"
#include "../../include/gfx/theme.h"

// Where the kernel expects to find things comes from schboot.h, included
// above: the hand-off is one contract and both loaders write the same one.
#define E820_MAXENTRIES  SCHBOOT_E820_MAX
#define E820_USABLE      1
#define E820_RESERVED    2
#define E820_ACPI        3
#define E820_NVS         4

#define KERNEL_PATH      L"\\schos\\kernel"
#define KERNEL_PATH_ALT  L"\\kernel"

// Page tables are built here, exactly where mboot_entry builds them, so the
// kernel's entry sees the state it was written for.
//
// **These are a contract, not this file's choice.** kernel/arch/x86_64/entry.S
// builds its own bootstrap tables at the same two addresses and loads cr3 with
// 0x1000 by name. Moving them here alone was tried, on the theory that
// hardcoded low memory is a poor assumption under UEFI: the machine
// triple-faulted one instruction after the jump, twice, for two different
// reasons -- and would have needed the kernel's assembly to agree even once
// both were fixed. If it ever does move, it moves in both files at once.
#define PML4_ADDR  0x1000
#define PDPT_ADDR  0x2000

#define PTE_P   0x001
#define PTE_W   0x002
#define PTE_PS  0x080

struct e820entry {
    UINT64 base;
    UINT64 length;
    UINT32 type;
    UINT32 acpi_ext;
} __attribute__((packed));

// ELF64, only what is needed to place segments.
struct elf64_ehdr {
    UINT8  e_ident[16];
    UINT16 e_type, e_machine;
    UINT32 e_version;
    UINT64 e_entry, e_phoff, e_shoff;
    UINT32 e_flags;
    UINT16 e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf64_phdr {
    UINT32 p_type, p_flags;
    UINT64 p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};

#define PT_LOAD 1

static EFI_SYSTEM_TABLE  *ST;
static EFI_HANDLE        SELF;        /* this image */
static EFI_HANDLE        BOOT_VOL;    /* the volume it was loaded from */
static EFI_BOOT_SERVICES *BS;

// ---------------------------------------------------------------------------
// Console. Enough to say what went wrong, and no more.
// ---------------------------------------------------------------------------

static void mirrors_show(void);   /* see "the other displays", further down */
static void describe_gop(EFI_GRAPHICS_OUTPUT_PROTOCOL *g, const CHAR16 *tag);
static void explain_range(UINT64 lo, UINT64 hi);
static EFI_STATUS map_read(UINTN *size, UINTN *key, UINTN *dsize, UINT32 *dver);
#define MAPBUF_BYTES 262144
static UINT8 mapbuf[MAPBUF_BYTES];

/* Once the splash is up, nothing may write to the console.
 *
 * ConOut on a graphical firmware renders text into the same framebuffer the
 * splash is drawn in, so every diagnostic after that point is scribbled across
 * it -- which is exactly what a screenshot showed: our mark centred, and
 * firmware text over the top of it from the left edge.
 *
 * The diagnostics are worth keeping, so they go to COM1 directly instead. That
 * is legal before ExitBootServices, costs nothing, and is where they were being
 * read from anyway.
 */
static int SPLASH_UP;

/* Set by the boot menu; handed to the kernel through the same flag byte the
 * BIOS loader writes, so a verbose boot means the same thing either way. */
static int VERBOSE_BOOT;

// Remote debugging, off unless somebody picks it out of the boot menu -- and
// the entry that picks it only exists in a build made with DEBUG=1. See
// SCHBOOT_DEBUG_FLAG in include/arch/schboot.h for why the consent is asked for at
// this particular moment.
static int DEBUG_BOOT;
static EFI_GRAPHICS_OUTPUT_PROTOCOL *unrestored_gop;

/* Firmware may still own the fixed low-memory hand-off while we are running. */
static struct {
    UINT64 base, size, font;
    UINT32 width, height, stride, format, font_len;
} handoff;

static void
serial_putc(char c)
{
    /* Bounded, for the same reason the BIOS loader's is: a machine with no
     * serial port reads 0xFF from the status register forever. */
    for (int i = 0; i < 100000; i++) {
        UINT8 st;
        /* Through DX, not an immediate: the immediate form of in/out only
         * encodes ports 0-255, and COM1's registers are at 0x3F8. */
        __asm__ volatile("inb %1, %0" : "=a"(st) : "d"((UINT16)0x3FD));
        if (st & 0x20)
            break;
    }
    __asm__ volatile("outb %0, %1" : : "a"((UINT8)c), "d"((UINT16)0x3F8));
}

/* The menus, on the serial line.
 *
 * The three screens below paint into the framebuffer, which is the right place
 * for them on a machine with a screen and nowhere at all on one driven over a
 * serial cable. That is how this loader is usually driven, and f8_window()
 * already went out of its way to support it -- it accepts 'o' as well as F8
 * precisely because "a serial console sends no scan codes at all". So the
 * prompt invited a serial user in, drew them a menu they could not see, and
 * then blocked for ever on a key they had no way to choose.
 *
 * Straight to COM1 rather than through print(): print() goes to ConOut until
 * the splash is up, and ConOut on a machine with graphics draws its text over
 * the menu that was just painted there.
 *
 * A machine with no COM1 reads 0xFF from the status register, serial_putc()
 * gives up after its bounded wait, and the write goes nowhere. So this costs
 * nothing where it is useless and is the whole interface where it is not. */
static void
serial_puts(const char *s)
{
    for (; *s; s++) {
        if (*s == '\n')
            serial_putc('\r');
        serial_putc(*s);
    }
}

/* One item, as the selected line or not. The marker is the same width either
 * way, so the list does not shift sideways as the selection moves.
 *
 * `numbered` is not decoration: the number is shown exactly where it is a key
 * you can press. The boot menu takes 1-5; the resolution list takes only W/S
 * and Enter, and is longer than nine entries -- numbering it printed ':', ';',
 * '<' past the ninth, which is a character nobody can type offering to select
 * something. */
static void
serial_item(const char *const *items, int i, int sel, int numbered)
{
    serial_puts(i == sel ? "  > " : "    ");
    if (numbered && i < 9) {
        char n[4];
        n[0] = (char)('1' + i);
        n[1] = '.';
        n[2] = ' ';
        n[3] = 0;
        serial_puts(n);
    } else if (numbered) {
        serial_puts("   ");          /* keep the column */
    }
    /* The label, and its detail in brackets. Items carry both, with a newline
     * between and a leading \001 where a group begins: the screen uses those
     * for layout and a serial line has no use for either. */
    const char *t = items[i];
    if (t[0] == 1)
        t++;
    for (; *t && *t != '\n'; t++)
        serial_putc(*t);
    if (*t == '\n') {
        serial_puts("  (");
        for (t++; *t; t++)
            serial_putc(*t);
        serial_putc(')');
    }
    serial_puts("\n");
}

static void
serial_menu(const char *title, const char *const *items, int n, int sel,
            const char *hint, int numbered)
{
    serial_puts("\n-- ");
    serial_puts(title);
    serial_puts(" --\n");
    for (int i = 0; i < n; i++)
        serial_item(items, i, sel, numbered);
    serial_puts(hint);
    serial_puts("\n");
}

/* Diagnostics: only on a verbose boot.
 *
 * These four lines say where the framebuffer is, where the kernel went and
 * where the ACPI tables are. Worth having when a machine will not boot, and
 * worth nothing on the thousand boots that work -- and they are the first
 * thing on the serial line every time, so they set the tone for everything
 * after. vprint() is print() with that decision built in. */
static void vprint(const CHAR16 *s);
static void vprint_hex(UINT64 v);

static void
print(const CHAR16 *s)
{
    if (!s)
        return;

    if (SPLASH_UP) {
        for (int i = 0; s[i]; i++)
            serial_putc((char)(s[i] & 0x7F));
        return;
    }
    if (ST && ST->ConOut)
        ST->ConOut->OutputString(ST->ConOut, (CHAR16 *)s);
}

// A number in the base a person reads sizes in. `u64_to_dec` is further down
// and works on char; this is the CHAR16 the firmware console wants.
static void
print_dec(UINT64 v)
{
    CHAR16 tmp[24], out[25];
    int n = 0, i = 0;

    if (v == 0) tmp[n++] = L'0';
    while (v && n < 23) { tmp[n++] = (CHAR16)(L'0' + (v % 10)); v /= 10; }
    while (n > 0) out[i++] = tmp[--n];
    out[i] = 0;
    print(out);
}

static void
print_hex(UINT64 v)
{
    CHAR16 buf[19];
    const CHAR16 *digits = L"0123456789abcdef";
    buf[0] = L'0'; buf[1] = L'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = digits[(v >> ((15 - i) * 4)) & 0xf];
    buf[18] = 0;
    print(buf);
}

static void
vprint(const CHAR16 *s)
{
    if (VERBOSE_BOOT)
        print(s);
}

static void
vprint_hex(UINT64 v)
{
    if (VERBOSE_BOOT)
        print_hex(v);
}

// A failure here cannot be recovered from and must not be silent: without this
// the firmware simply returns to its boot menu and the user is told nothing.
static EFI_STATUS
die(const CHAR16 *msg, EFI_STATUS st)
{
    print(L"schos: "); print(msg);
    print(L" (status "); print_hex(st); print(L")\r\n");
    print(L"schos: halted.\r\n");

    /* Say it on the screen too, if there is one.
     *
     * Once the splash is up, print() goes to the serial port and nowhere else.
     * That is right for a development machine and useless on a laptop, which
     * has no serial port -- a loader that failed after drawing the splash left
     * a black screen and the firmware's own cursor, with the explanation going
     * to a wire nobody was holding. A dead machine that says why is worth the
     * dozen lines. */
    if (ui_active()) {
        char line[96];
        int i = 0;
        for (const char *q = "Cannot start SchOS: "; *q && i < (int)sizeof line - 1; q++)
            line[i++] = *q;
        for (int j = 0; msg[j] && i < (int)sizeof line - 1; j++)
            line[i++] = (msg[j] >= 0x20 && msg[j] < 0x7F) ? (char)msg[j] : '?';
        line[i] = 0;

        char code[32];
        i = 0;
        for (const char *q = "EFI status 0x"; *q && i < (int)sizeof code - 1; q++)
            code[i++] = *q;
        /* Low nibbles are enough to identify the error and keep this short;
         * EFI_NOT_FOUND is 0x0E with the high bit set. */
        const char *hex = "0123456789ABCDEF";
        for (int sh = 12; sh >= 0; sh -= 4)
            if (i < (int)sizeof code - 1)
                code[i++] = hex[(st >> sh) & 0xF];
        code[i] = 0;

        /* Clear a band first. Without it the message lands on top of the
         * logo, which is exactly the moment legibility matters most. */
        int mid = (int)ui_height() / 2;
        ui_fill_rect(0, mid - 20, (int)ui_width(), 100, SCH_BG);
        ui_text_centered(mid,      line, 0xE8EAEEu);
        ui_text_centered(mid + 24, code, 0xB9BEC7u);
        ui_text_centered(mid + 56, "Halted -- power off or reset", 0x8A9099u);
    }

    for (;;)
        __asm__ volatile("hlt");
}

static void
zero(void *p, UINTN n)
{
    UINT8 *b = (UINT8 *)p;
    while (n--) *b++ = 0;
}

static void
copy(void *dst, const void *src, UINTN n)
{
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--) *d++ = *s++;
}

// ---------------------------------------------------------------------------
// Reading the kernel off the ESP
// ---------------------------------------------------------------------------

// The volume this loader came off, kept so that anything else read at boot is
// read from the same place the kernel was. Set by open_kernel().
static EFI_FILE_PROTOCOL *boot_root;

// Where the firmware put this loader, for load_elf() to check the kernel is
// not about to be copied over it. Set by open_boot_volume().
static UINT64 self_base, self_size;

// Opened before the display is touched, because what is on the volume decides
// some of what the display does -- see nomirror in mirrors_find().
static void
open_boot_volume(EFI_HANDLE image)
{
    EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li = 0;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
    EFI_STATUS st;

    // The volume this loader was itself loaded from, rather than a search of
    // every filesystem: booting one installation's kernel from another's ESP
    // is not a thing to do by accident.
    st = BS->HandleProtocol(image, &li_guid, (void **)&li);
    if (EFI_ERROR(st)) die(L"cannot get LOADED_IMAGE", st);
    BOOT_VOL = li->DeviceHandle;
    self_base = (UINT64)(UINTN)li->ImageBase;
    self_size = li->ImageSize;

    st = BS->HandleProtocol(li->DeviceHandle, &fs_guid, (void **)&fs);
    if (EFI_ERROR(st)) die(L"boot volume has no filesystem", st);

    st = fs->OpenVolume(fs, &boot_root);
    if (EFI_ERROR(st)) die(L"cannot open the boot volume", st);
}

// Is there a file of this name on the boot volume? Used for the switches that
// have to be answerable before there is any way to ask a person.
static int
boot_file_exists(const CHAR16 *path)
{
    EFI_FILE_PROTOCOL *f = 0;

    if (!boot_root)
        return 0;
    if (EFI_ERROR(boot_root->Open(boot_root, &f, (CHAR16 *)path,
                                  EFI_FILE_MODE_READ, 0)) || !f)
        return 0;
    f->Close(f);
    return 1;
}

// --- a boot entry of its own ------------------------------------------------
//
// Setup copies this loader onto the disk's EFI system partition but cannot
// write the firmware's boot list -- the kernel has no runtime services -- so a
// freshly installed machine booted it only through the firmware's fallback:
// after every removable drive and the network had been tried and given up on.
// In VMware that was a minute of "No Media" before every boot.
//
// So the loader does it, the first time it starts from a fixed disk: a Boot####
// variable named "SchOS" pointing at the file it was loaded from, first in
// BootOrder. What shim's fallback.efi does on Linux. Never from removable media
// -- the ISO and a USB stick must not take over a machine's boot order -- and
// never when \schos\noentry exists, for anyone who would rather not.
//
// An entry is ours if it is called "SchOS" and ends in the same file path; the
// device part is the firmware's to write as it likes, and some rewrite it.

typedef struct { UINT8 Type, SubType; UINT8 Len[2]; } DP_NODE;

static UINTN
dp_len(const DP_NODE *n)      // the whole path, end node included
{
    const UINT8 *p = (const UINT8 *)n;
    UINTN total = 0;
    for (int guard = 0; guard < 64; guard++) {
        const DP_NODE *d = (const DP_NODE *)(p + total);
        UINTN l = (UINTN)d->Len[0] | (UINTN)d->Len[1] << 8;
        if (l < 4)
            return 0;
        total += l;
        if (d->Type == 0x7F && d->SubType == 0xFF)
            return total;
    }
    return 0;
}

static int
mem_eq(const void *a, const void *b, UINTN n)
{
    const UINT8 *x = a, *y = b;
    for (UINTN i = 0; i < n; i++)
        if (x[i] != y[i])
            return 0;
    return 1;
}

static void
boot_var_name(CHAR16 *out, UINT16 n)   // "Boot####", capital hex
{
    static const char hex[] = "0123456789ABCDEF";
    const char *b = "Boot";
    for (int i = 0; i < 4; i++) out[i] = (CHAR16)b[i];
    for (int i = 0; i < 4; i++) out[4 + i] = (CHAR16)hex[(n >> (12 - 4 * i)) & 0xF];
    out[8] = 0;
}

static const CHAR16 ENTRY_NAME[] = L"SchOS";

// Is the load option in `opt` (sz bytes) ours: our name, ending in our file path?
static int
option_is_ours(const UINT8 *opt, UINTN sz, const UINT8 *file, UINTN flen)
{
    if (sz < 6 + sizeof ENTRY_NAME)
        return 0;
    UINTN plen = (UINTN)opt[4] | (UINTN)opt[5] << 8;
    const CHAR16 *desc = (const CHAR16 *)(opt + 6);
    UINTN i = 0;
    while (6 + 2 * (i + 1) <= sz && desc[i]) i++;
    if (i != sizeof ENTRY_NAME / 2 - 1 || !mem_eq(desc, ENTRY_NAME, sizeof ENTRY_NAME - 2))
        return 0;
    UINTN poff = 6 + 2 * (i + 1);
    if (poff + plen > sz || plen < flen)
        return 0;
    return mem_eq(opt + poff + plen - flen, file, flen);
}

static void
register_boot_entry(EFI_HANDLE image)
{
    EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_GUID bio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
    EFI_GUID gv = EFI_GLOBAL_VARIABLE_GUID;
    EFI_RUNTIME_SERVICES *rt = ST->RuntimeServices;
    UINT32 attr = EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                  EFI_VARIABLE_RUNTIME_ACCESS;
    EFI_LOADED_IMAGE_PROTOCOL *li = 0;
    EFI_BLOCK_IO_PROTOCOL_HEAD *bio = 0;
    DP_NODE *dev = 0;

    if (boot_file_exists(L"\\schos\\noentry"))
        return;
    if (EFI_ERROR(BS->HandleProtocol(image, &li_guid, (void **)&li)) || !li || !li->FilePath)
        return;
    if (EFI_ERROR(BS->HandleProtocol(li->DeviceHandle, &bio_guid, (void **)&bio)) || !bio ||
        !bio->Media || bio->Media->RemovableMedia || bio->Media->ReadOnly)
        return;
    if (EFI_ERROR(BS->HandleProtocol(li->DeviceHandle, &dp_guid, (void **)&dev)) || !dev)
        return;

    UINTN dlen = dp_len(dev), flen = dp_len((const DP_NODE *)li->FilePath);
    if (dlen < 4 || flen < 4)
        return;
    dlen -= 4;                                  // the device path's own end node

    // The load option: attributes, path length, description, path.
    UINTN plen = dlen + flen, olen = 4 + 2 + sizeof ENTRY_NAME + plen;
    UINT8 *opt = 0;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, olen, (void **)&opt)) || !opt)
        return;
    *(UINT32 *)opt = 1;                         // LOAD_OPTION_ACTIVE
    opt[4] = (UINT8)plen; opt[5] = (UINT8)(plen >> 8);
    for (UINTN i = 0; i < sizeof ENTRY_NAME; i++) opt[6 + i] = ((const UINT8 *)ENTRY_NAME)[i];
    UINT8 *path = opt + 6 + sizeof ENTRY_NAME;
    for (UINTN i = 0; i < dlen; i++) path[i] = ((const UINT8 *)dev)[i];
    for (UINTN i = 0; i < flen; i++) path[dlen + i] = ((const UINT8 *)li->FilePath)[i];

    // BootOrder, and whether one of its entries is already ours.
    UINT16 order[128], buf16[2048 / 2];
    UINTN osz = sizeof order;
    UINTN n_order = 0;
    if (!EFI_ERROR(rt->GetVariable(L"BootOrder", &gv, 0, &osz, order)))
        n_order = osz / 2;
    int mine = -1;
    CHAR16 name[9];
    for (UINTN i = 0; i < n_order && mine < 0; i++) {
        UINTN sz = sizeof buf16;
        boot_var_name(name, order[i]);
        if (!EFI_ERROR(rt->GetVariable(name, &gv, 0, &sz, buf16)) &&
            option_is_ours((const UINT8 *)buf16, sz, (const UINT8 *)li->FilePath, flen))
            mine = (int)order[i];
    }
    if (mine >= 0 && n_order && order[0] == (UINT16)mine) {
        BS->FreePool(opt);
        return;                                 // already there, already first
    }
    if (mine < 0) {
        // A number nothing uses.
        for (UINT32 k = 0; k < 0x1000 && mine < 0; k++) {
            UINTN sz = sizeof buf16;
            boot_var_name(name, (UINT16)k);
            if (rt->GetVariable(name, &gv, 0, &sz, buf16) == EFI_NOT_FOUND)
                mine = (int)k;
        }
        if (mine < 0) { BS->FreePool(opt); return; }
        boot_var_name(name, (UINT16)mine);
        if (EFI_ERROR(rt->SetVariable(name, &gv, attr, olen, opt))) {
            BS->FreePool(opt);
            return;
        }
    }
    BS->FreePool(opt);

    // Ours first, the rest in their order.
    UINT16 neworder[129];
    UINTN m = 0;
    neworder[m++] = (UINT16)mine;
    for (UINTN i = 0; i < n_order && m < 129; i++)
        if (order[i] != (UINT16)mine)
            neworder[m++] = order[i];
    rt->SetVariable(L"BootOrder", &gv, attr, m * 2, neworder);
}


struct kernel_image {
    EFI_FILE_PROTOCOL *file;
    UINT64 base, size;
};

static EFI_STATUS
file_read_at(EFI_FILE_PROTOCOL *file, UINT64 offset, void *data, UINTN size)
{
    EFI_STATUS st = file->SetPosition(file, offset);
    if (EFI_ERROR(st))
        return st;
    UINTN got = size;
    st = file->Read(file, &got, data);
    return EFI_ERROR(st) ? st : got == size ? EFI_SUCCESS : EFI_LOAD_ERROR;
}

static EFI_STATUS
kernel_read(const struct kernel_image *kernel, UINT64 offset, void *data, UINTN size)
{
    if (offset > kernel->size || size > kernel->size - offset)
        return EFI_LOAD_ERROR;
    return file_read_at(kernel->file, kernel->base + offset, data, size);
}

static int
kernel_phdrs_ok(const struct kernel_image *kernel, const struct elf64_ehdr *eh)
{
    return eh->e_phentsize >= sizeof(struct elf64_phdr) &&
           eh->e_phoff <= kernel->size &&
           (UINT64)eh->e_phnum * eh->e_phentsize <= kernel->size - eh->e_phoff;
}

static struct kernel_image
open_kernel(void)
{
    EFI_FILE_PROTOCOL *root = boot_root, *file = 0;
    EFI_STATUS st;

    st = root->Open(root, &file, (CHAR16 *)KERNEL_PATH, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st))
        st = root->Open(root, &file, (CHAR16 *)KERNEL_PATH_ALT,
                        EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(st))
        return (struct kernel_image){ file, 0, ~0ULL };

    // A chainloader can launch us from the ISO filesystem. The build locates
    // the contiguous kernel inside the FAT image and checks it byte-for-byte.
    struct { UINT64 magic, offset, size; } extent;
    st = root->Open(root, &file, L"\\boot\\kernel.extent", EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) die(L"no kernel on the boot volume", st);
    st = file_read_at(file, 0, &extent, sizeof extent);
    file->Close(file);
    if (EFI_ERROR(st) || extent.magic != 0x31304f5349484353ULL ||
        extent.size < sizeof(struct elf64_ehdr))
        die(L"invalid ISO kernel extent", EFI_LOAD_ERROR);

    st = root->Open(root, &file, L"\\boot\\efiboot.img", EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st)) die(L"cannot open the ISO's EFI boot image", st);
    UINT64 image_size = 0;
    if (EFI_ERROR(file->SetPosition(file, ~0ULL)) ||
        EFI_ERROR(file->GetPosition(file, &image_size)) ||
        extent.offset > image_size || extent.size > image_size - extent.offset)
        die(L"ISO kernel extent exceeds the EFI boot image", EFI_LOAD_ERROR);
    print(L"schos: loading the kernel from the ISO boot image\r\n");
    return (struct kernel_image){ file, extent.offset, extent.size };
}

// ---------------------------------------------------------------------------
// The console typeface
//
// See SCHBOOT_FONT_ADDR in include/arch/schboot.h for why this is the loader's job
// and not the kernel's. Everything here is best-effort: a machine with no
// console.ttf on its ESP boots with the font in the kernel image, which is
// the same font, and says nothing about it.
// ---------------------------------------------------------------------------

#define FONT_PATH     L"\\schos\\console.ttf"
#define FONT_PATH_ALT L"\\console.ttf"

// Four megabytes. Large enough for any single-weight TrueType face -- the one
// in the kernel image is 112 KB -- and small enough that a wrong file cannot
// eat the machine's memory before the kernel has any.
#define FONT_MAX (4u * 1024u * 1024u)

static void
load_console_font(void)
{
    EFI_FILE_PROTOCOL *file = 0;
    EFI_STATUS st;
    UINT64 size = 0;
    EFI_PHYSICAL_ADDRESS at;
    UINTN read;

    if (!boot_root)
        return;

    st = boot_root->Open(boot_root, &file, (CHAR16 *)FONT_PATH,
                         EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st))
        st = boot_root->Open(boot_root, &file, (CHAR16 *)FONT_PATH_ALT,
                             EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file)
        return;                  /* no console.ttf; the built-in one stands */

    // The size, without EFI_FILE_INFO and its GUID: seek past the end and ask
    // where that landed. The specification requires SetPosition beyond EOF to
    // clamp to the end, which is exactly the number wanted.
    if (EFI_ERROR(file->SetPosition(file, 0xFFFFFFFFFFFFFFFFULL)) ||
        EFI_ERROR(file->GetPosition(file, &size)) ||
        EFI_ERROR(file->SetPosition(file, 0))) {
        file->Close(file);
        return;
    }

    if (size < 4096 || size > FONT_MAX) {
        vprint(L"schos: console.ttf is an implausible size; ignoring it\r\n");
        file->Close(file);
        return;
    }

    // Below 4 GB, because the kernel reaches this through its direct map and
    // that is how far the direct map goes -- a font above it would need an
    // ioremap the console cannot do before there is a console.
    //
    // Reserved rather than loader data: EfiLoaderData becomes E820_USABLE in
    // the handoff, on the argument that the loader's own pages are the
    // kernel's the moment it runs. True of the loader; not true of this.
    at = 0xFFFFFFFFULL;
    st = BS->AllocatePages(AllocateMaxAddress, EfiReservedMemoryType,
                           (UINTN)((size + 0xFFF) / 0x1000), &at);
    if (EFI_ERROR(st)) {
        vprint(L"schos: no memory for console.ttf; using the built-in font\r\n");
        file->Close(file);
        return;
    }

    read = (UINTN)size;
    st = file->Read(file, &read, (void *)(UINTN)at);
    file->Close(file);
    if (EFI_ERROR(st) || read != size) {
        vprint(L"schos: console.ttf would not read; using the built-in font\r\n");
        return;                  /* the pages stay reserved; harmless */
    }

    handoff.font = at;
    handoff.font_len = (UINT32)size;

    vprint(L"schos: console font "); vprint_hex((UINT32)size);
    vprint(L" bytes at "); vprint_hex((UINT32)at); vprint(L"\r\n");
}

/* ---------------------------------------------------------------------------
 * Where the kernel goes, while the firmware is still using it
 *
 * The kernel is placed at fixed physical addresses, 1 MB up to about 34 MB
 * with the RAM disk inside it, and nothing promises that range is free while
 * boot services run. On OVMF most of it is; on an HP all-in-one from 2012 it
 * was not, and the loader used to say "could not reserve" and write the
 * kernel there anyway -- over the firmware's own data, with the firmware
 * still running on it. The machine froze at the start of the loading bar.
 *
 * So: every free page of the range is claimed first, which also stops the
 * firmware handing any of it out as a staging buffer. A segment wholly on
 * claimed pages is read straight home. One that is not is read into a buffer
 * anywhere else and copied home in place_staged(), after ExitBootServices,
 * when boot-services memory is the loader's to overwrite.
 * ------------------------------------------------------------------------- */
#define NCLAIM 64
static struct { UINT64 lo, hi; } claims[NCLAIM];
static UINTN nclaim;

#define NLATER 16
static struct { UINT64 dst, src, len; } later[NLATER];
static UINTN nlater;

static void
claim_span(UINT64 lo, UINT64 hi)
{
    UINTN size, key, dsize;
    UINT32 dver;
    int foreign = 0;

    if (EFI_ERROR(map_read(&size, &key, &dsize, &dver)) || !dsize)
        return;
    /* A copy, because every AllocatePages below changes the map. */
    static UINT8 snap[MAPBUF_BYTES];
    copy(snap, mapbuf, size);

    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(snap + off);
        UINT64 a = d->PhysicalStart, b = a + d->NumberOfPages * 4096;
        if (b <= lo || a >= hi)
            continue;
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        if (d->Type != EfiConventionalMemory) {
            /* Boot-services memory is free once the firmware exits; anything
             * else under the kernel outlives it, and is worth saying. */
            if (d->Type != EfiBootServicesCode && d->Type != EfiBootServicesData)
                foreign = 1;
            continue;
        }
        EFI_PHYSICAL_ADDRESS at = a;
        if (nclaim < NCLAIM &&
            !EFI_ERROR(BS->AllocatePages(AllocateAddress, EfiLoaderData,
                                         (UINTN)((b - a) / 4096), &at))) {
            claims[nclaim].lo = a;
            claims[nclaim].hi = b;
            nclaim++;
        }
    }

    if (foreign) {
        print(L"schos: warning: firmware memory that outlives it lies under the kernel:\r\n");
        explain_range(lo, hi);
    }
    /* This loader, or the stack it runs on, inside the range would be copied
     * over by place_staged() -- the firmware chose both, and there is no
     * recovering from it here. Said, so a machine that dies there says why. */
    UINT64 sp = (UINT64)(UINTN)&size;
    if ((self_base < hi && self_base + self_size > lo) || (sp >= lo && sp < hi))
        print(L"schos: warning: the loader itself sits where the kernel goes\r\n");
}

/* Whether every page of [lo, hi) is one claim_span() took. */
static int
claim_covers(UINT64 lo, UINT64 hi)
{
    while (lo < hi) {
        UINTN i;
        for (i = 0; i < nclaim; i++)
            if (claims[i].lo <= lo && lo < claims[i].hi)
                break;
        if (i == nclaim)
            return 0;
        lo = claims[i].hi;
    }
    return 1;
}

/* ---------------------------------------------------------------------------
 * The last jump, from somewhere the kernel cannot land
 *
 * The staged segments are copied home after ExitBootServices -- and this
 * loader is still running then, on code, a stack and a copy list the firmware
 * placed wherever it liked. On an HP all-in-one some of that was inside the
 * kernel's range, so the copy overwrote the loader while it ran: the screen
 * said "Placing the kernel" and the machine reset, a triple fault, with
 * "Starting the kernel" never drawn.
 *
 * So the copy and the jump run from one page of their own, below the kernel's
 * lowest address and so outside anything it occupies: this routine at the start of it,
 * the copy list after it, a stack at the end. It is position independent --
 * every address it uses arrives in a register -- so it runs wherever it is
 * copied. It switches to the loader's page tables (which map all memory 1:1)
 * and its own stack first, so nothing it needs afterwards is anywhere the
 * copies can reach. The buffers being copied *from* are outside the kernel's
 * range too: claim_span() took every free page inside it.
 *
 *   rdi  copy list: { dst, src, len } x n     rsi  n
 *   rdx  kernel entry                         rcx  framebuffer, for rbx
 *   r8   page tables                          r9   stack top
 *
 * RBX carries the framebuffer address into kmain and must never be 1 -- that
 * value marks an application processor in entry64high. A physical address or
 * zero cannot collide. (The jump this replaces was inline asm, where leaving
 * rbx out of the clobbers once let clang put the jump target in it; written
 * out in full here, every register is spelled.)
 * ------------------------------------------------------------------------- */
__asm__(
    ".text\n"
    ".globl schos_tramp\n"
    ".globl schos_tramp_end\n"
    "schos_tramp:\n"
    "    mov  %r9, %rsp\n"
    "    mov  %r8, %cr3\n"
    "    mov  %rdx, %r10\n"
    "    mov  %rcx, %rbx\n"
    "    mov  %rdi, %r11\n"
    "    mov  %rsi, %r9\n"
    "    cld\n"
    "1:  test %r9, %r9\n"
    "    jz   2f\n"
    "    mov  0(%r11), %rdi\n"
    "    mov  8(%r11), %rsi\n"
    "    mov  16(%r11), %rcx\n"
    "    rep  movsb\n"
    "    add  $24, %r11\n"
    "    dec  %r9\n"
    "    jmp  1b\n"
    "2:  jmp  *%r10\n"
    "schos_tramp_end:\n");

extern const UINT8 schos_tramp[], schos_tramp_end[];

#define TRAMP_LIST  256          /* the copy list's offset in the page */
static EFI_PHYSICAL_ADDRESS tramp_page;
static UINT64 kern_lo;           /* the kernel's lowest address; set by load_elf() */
static EFI_PHYSICAL_ADDRESS low_pds;    /* see gb_pages() */

/* Whether the CPU can map a gigabyte with one PDPT entry: CPUID 0x80000001,
 * EDX bit 26. Every AMD CPU this runs on can, and so can every Intel one
 * since Haswell -- but Intel's desktop parts before that cannot, and on them
 * the PS bit in a PDPT entry is reserved. The first access through such a
 * table is a page fault whose handler faults the same way: "Placing and
 * starting the kernel" on an Ivy Bridge i3, then a reset.
 *
 * Without them the low four gigabytes are mapped in 2 MB pages instead,
 * through four page directories below the kernel. Below it because the
 * kernel never allocates from there, and the other CPUs start through these
 * same tables (entry32mp loads 0x1000) long after this loader is gone. Four
 * gigabytes because that is all that is touched before kvmalloc() builds the
 * kernel's own map: the trampoline page is below the kernel, and the staged
 * segments are kept below 4 GB on such a CPU. */
static int
gb_pages(void)
{
    UINT32 eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(0x80000000u), "c"(0));
    if (eax < 0x80000001u)
        return 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(0x80000001u), "c"(0));
    return (edx >> 26) & 1;
}

/* Before ExitBootServices: the page, below the kernel and above the first
 * megabyte -- the hand-off block and the page tables are written down there
 * after the firmware exits. Loader *code*, not data: a firmware that maps
 * data pages no-execute (OVMF does) would fault on the first instruction. */
static void
tramp_reserve(void)
{
    EFI_PHYSICAL_ADDRESS a = kern_lo - 1;
    if (EFI_ERROR(BS->AllocatePages(AllocateMaxAddress, EfiLoaderCode, 1, &a)) ||
        a < 0x100000)
        die(L"no page below 16 MB for the final jump", 0);
    tramp_page = a;

    if (!gb_pages()) {
        a = kern_lo - 1;
        if (EFI_ERROR(BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, 4, &a)) ||
            a < 0x100000)
            die(L"no room below the kernel for its page tables", 0);
        low_pds = a;
        vprint(L"schos: no 1 GB pages; mapping with 2 MB pages\r\n");
    }
}

/* After ExitBootServices, and the last thing this loader does. */
static void __attribute__((noreturn))
tramp_go(UINT64 entry, UINT64 fb)
{
    UINT8 *page = (UINT8 *)(UINTN)tramp_page;
    copy(page, schos_tramp, (UINTN)(schos_tramp_end - schos_tramp));
    copy(page + TRAMP_LIST, later, nlater * sizeof later[0]);

    // sysv_abi: the registers above are System V's argument order. This
    // loader is compiled for UEFI, which is the *Microsoft* convention (rcx,
    // rdx, r8, r9, then the stack), and without the attribute the first try
    // loaded the framebuffer address into rsp and a kernel address into cr3.
    typedef void __attribute__((sysv_abi)) tramp_fn(void *, UINT64, UINT64,
                                                    UINT64, UINT64, UINT64);
    tramp_fn *go = (tramp_fn *)page;
    go(page + TRAMP_LIST, nlater, entry, fb, PML4_ADDR, tramp_page + 4096);
    for (;;)
        __asm__ volatile("hlt");
}

// Load PT_LOAD segments to p_paddr. Physical addresses, not virtual: the
// kernel is linked at 0xffff800001000000 but must be *placed* at 0x1000000, and
// p_paddr is where the linker script says each segment belongs.
static UINT64
load_elf(const struct kernel_image *kernel)
{
    struct elf64_ehdr eh;
    EFI_STATUS st = kernel_read(kernel, 0, &eh, sizeof eh);
    if (EFI_ERROR(st)) die(L"cannot read the ELF header", st);

    if (eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L'  || eh.e_ident[3] != 'F')
        die(L"kernel is not an ELF file", 0);
    if (eh.e_ident[4] != 2)                 // ELFCLASS64
        die(L"kernel is not 64-bit", 0);

    if (!kernel_phdrs_ok(kernel, &eh))
        die(L"invalid ELF program headers", EFI_LOAD_ERROR);

    UINT64 lowest = ~0ULL, highest = 0;
    UINT64 lowest_paddr = ~0ULL, span_hi = 0;
    UINT8 *first = 0;            /* the lowest segment's bytes, wherever they are */

    // Two passes' worth of information from one: the loop below both loads and
    // reports, so the bar tracks bytes actually written rather than a segment
    // count that says nothing about how long each takes.
    UINT64 total = 0, done = 0;
    for (UINT16 i = 0; i < eh.e_phnum; i++) {
        struct elf64_phdr ph;
        st = kernel_read(kernel, eh.e_phoff + (UINT64)i * eh.e_phentsize,
                         &ph, sizeof ph);
        if (EFI_ERROR(st)) die(L"cannot read a program header", st);
        if (ph.p_type == PT_LOAD && ph.p_memsz) {
            if (ph.p_filesz > ph.p_memsz || ph.p_offset > kernel->size ||
                ph.p_filesz > kernel->size - ph.p_offset ||
                ph.p_memsz > ~0ULL - 0xfff ||
                ph.p_paddr > ~0ULL - 0xfff - ph.p_memsz)
                die(L"invalid kernel load segment", EFI_LOAD_ERROR);
            total += ph.p_memsz;
            if (ph.p_paddr < lowest_paddr) lowest_paddr = ph.p_paddr;
            if (ph.p_paddr + ph.p_memsz > span_hi) span_hi = ph.p_paddr + ph.p_memsz;
        }
    }
    ui_progress_begin("Loading the system", (ui_u32)(total ? total : 1));

    if (span_hi)
        claim_span(lowest_paddr & ~0xfffULL, (span_hi + 0xfff) & ~0xfffULL);
    kern_lo = lowest_paddr & ~0xfffULL;

    for (UINT16 i = 0; i < eh.e_phnum; i++) {
        struct elf64_phdr ph;
        st = kernel_read(kernel, eh.e_phoff + (UINT64)i * eh.e_phentsize,
                         &ph, sizeof ph);
        if (EFI_ERROR(st)) die(L"cannot read a program header", st);

        if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;

        // Where this segment's bytes go now: home, when every page of it is
        // ours, and a buffer anywhere else when it is not -- see claim_span()
        // for why writing home regardless froze an HP all-in-one.
        EFI_PHYSICAL_ADDRESS at  = ph.p_paddr & ~0xfffULL;
        EFI_PHYSICAL_ADDRESS end = (ph.p_paddr + ph.p_memsz + 0xfff) & ~0xfffULL;
        UINT8 *dst = (UINT8 *)(UINTN)ph.p_paddr;
        if (!claim_covers(at, end)) {
            EFI_PHYSICAL_ADDRESS buf = 0;
            UINTN pages = (UINTN)((ph.p_memsz + 0xfff) / 0x1000);
            if (nlater == NLATER)
                die(L"too many kernel segments to stage", 0);
            // Below 4 GB if possible, and always without 1 GB pages, where
            // that is all the final jump has mapped; see gb_pages().
            buf = 0xFFFFFFFFULL;
            st = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &buf);
            if (EFI_ERROR(st) && gb_pages()) {
                buf = 0;
                st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &buf);
            }
            if (EFI_ERROR(st))
                die(L"no memory to stage a kernel segment in", st);
            vprint(L"schos: staging "); vprint_hex(ph.p_paddr);
            vprint(L" at "); vprint_hex(buf); vprint(L"\r\n");
            later[nlater].dst = ph.p_paddr;
            later[nlater].src = buf;
            later[nlater].len = ph.p_memsz;
            nlater++;
            dst = (UINT8 *)(UINTN)buf;
        }
        if (ph.p_paddr == lowest_paddr)
            first = dst;

        // A megabyte at a time, so the bar moves through a 30 MB segment
        // instead of sitting at its start: on a machine that stops here, where
        // it stopped is the only clue there is. Old firmware's USB stacks are
        // also happier with reads that size than with one of 30 MB.
        UINT64 left = ph.p_filesz, off = 0;
        while (left) {
            UINTN n = (UINTN)(left < 0x100000 ? left : 0x100000);
            st = kernel_read(kernel, ph.p_offset + off, dst + off, n);
            if (EFI_ERROR(st)) die(L"short read loading a segment", st);
            off += n;
            left -= n;
            ui_progress_tick((ui_u32)(done + off));
        }
        // .bss: present in memsz, absent from filesz, and the kernel assumes
        // it is zeroed.
        if (ph.p_memsz > ph.p_filesz)
            zero(dst + ph.p_filesz, (UINTN)(ph.p_memsz - ph.p_filesz));

        done += ph.p_memsz;
        ui_progress_tick((ui_u32)done);

        if (ph.p_paddr < lowest)  lowest = ph.p_paddr;
        if (ph.p_paddr + ph.p_memsz > highest) highest = ph.p_paddr + ph.p_memsz;
    }

    if (highest == 0) die(L"kernel has no loadable segments", 0);

    // Find the 64-bit entry the kernel publishes, by scanning the first 16 KB
    // of what was just loaded -- the same way the BIOS loader finds the
    // multiboot header. A magic in the image beats a symbol table: no ELF
    // symbol parsing, and no fixed offset to drift.
    UINT8 *img = first ? first : (UINT8 *)(UINTN)lowest;
    for (UINTN off = 0; off + sizeof(struct sch64_header) <= 16384; off += 8) {
        struct sch64_header *h = (struct sch64_header *)(img + off);
        if (h->magic0 == SCH64_MAGIC0 && h->magic1 == SCH64_MAGIC1)
            return h->entry;
    }

    die(L"kernel has no SCH64 header -- too old for this loader", 0);
    return 0;
}

// ---------------------------------------------------------------------------
// Framebuffer
// ---------------------------------------------------------------------------


// Offer a resolution choice, briefly. The UEFI half of the same feature the
// BIOS loader has -- see boot/bios/stage2.S.
//
// Different mechanism, same reasoning. GOP has no mode numbers worth
// hardcoding: the firmware publishes however many modes the hardware can do,
// and which index means what varies by machine. So this walks them, and the
// menu is built from what is actually there rather than from a table.
//
// A second and a half, then it boots on its own. This was four seconds and that
// was too long: it is paid on every unattended boot, and adding four seconds to
// every start to offer a menu nobody usually wants makes the common case worse
// to serve the rare one.


// A key, or 0 if nothing was typed within `ms` milliseconds. Stall is the
// simplest clock available before boot services go away, and polling in 10 ms
// steps is far below anything a person can notice.


// Read a decimal number, echoing it. Ends on Enter (CR, or LF over a serial
// console). Non-digits are ignored rather than aborting, so a stray keystroke
// does not silently truncate the number.

// Pick a GOP mode. Returns the mode number to set, or the current one.
/* ---------------------------------------------------------------------------
 * The boot menu: the same one the BIOS loader shows, on the same panel.
 *
 * Resolution is a row in here rather than a prompt of its own before it. Two
 * questions asked at two different moments by two different mechanisms is what
 * made the two firmwares feel like different programs.
 *
 * This is the half of it the UEFI side can do properly: GOP sets a mode at any
 * point before ExitBootServices, so the framebuffer exists first and the
 * chooser can be drawn in it. The BIOS side cannot -- see boot/bios/stage2.S.
 * ------------------------------------------------------------------------- */

static void
u64_to_dec(UINT64 v, char *out, int cap)
{
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v && n < 23) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    int i = 0;
    while (n > 0 && i < cap - 1) out[i++] = tmp[--n];
    out[i] = 0;
}

/* --- pointers, and one place to wait for input ------------------------------
 *
 * The boot manager is operated by keyboard, mouse, touchpad or touchscreen, and
 * every screen waits through here so that all of them behave the same way.
 *
 * Both pointer protocols are polled rather than waited on: the loop is already
 * polling the keyboard, and an event per device would mean a wait-for-any call
 * that most firmware implements badly. A machine with no pointer simply never
 * shows a cursor.
 */
#define MAX_PTR 4
static EFI_SIMPLE_POINTER_PROTOCOL   *PTR_REL[MAX_PTR];
static EFI_ABSOLUTE_POINTER_PROTOCOL *PTR_ABS[MAX_PTR];
static int PTR_NREL, PTR_NABS;
static int PTR_X, PTR_Y, PTR_DOWN;
static int PTR_RESCANS, PTR_TICKS;
static int PTR_ACTIVE;      /* a real event has arrived; until then there is no cursor */
static void u64_to_dec(UINT64 v, char *out, int cap);

#define EV_NONE   0
#define EV_KEY    1
#define EV_HOVER  2     /* the pointer moved onto a key: *item */
#define EV_CLICK  3     /* a key was clicked: *item */

#define PE_MOVED  1
#define PE_DOWN   2
#define PE_UP     4     /* wheel */
#define PE_DOWNW  8

/* Bind every driver to every controller.
 *
 * The firmware connects only what it needs to boot: the devices that carry a
 * console, and the disks. A USB mouse or tablet is neither, so on most
 * machines its driver has not been started and no pointer protocol exists yet.
 * Doing it here, when the menu opens, costs a second or so on a real machine
 * and nothing on a boot that never shows a menu. */
static void
connect_all(void)
{
    EFI_HANDLE *h = 0;
    UINTN n = 0;

    if (EFI_ERROR(BS->LocateHandleBuffer(0 /* AllHandles */, 0, 0, &n, &h)) || !h)
        return;
    for (UINTN i = 0; i < n; i++)
        BS->ConnectController(h[i], 0, 0, 1);
    BS->FreePool(h);
}

static void
pointers_find(void)
{
    EFI_GUID g1 = EFI_SIMPLE_POINTER_PROTOCOL_GUID;
    EFI_GUID g2 = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    EFI_HANDLE *h = 0;
    UINTN n = 0;

    if (!EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &g1, 0, &n, &h)) && h) {
        for (UINTN i = 0; i < n && PTR_NREL < MAX_PTR; i++) {
            void *p = 0;
            if (!EFI_ERROR(BS->HandleProtocol(h[i], &g1, &p)) && p) {
                EFI_SIMPLE_POINTER_PROTOCOL *sp = p;
                int seen = 0;
                for (int k = 0; k < PTR_NREL; k++)
                    if (PTR_REL[k] == sp) seen = 1;
                if (!seen) {
                    sp->Reset(sp, 0);
                    PTR_REL[PTR_NREL++] = sp;
                }
            }
        }
        BS->FreePool(h);
    }
    h = 0; n = 0;
    if (!EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &g2, 0, &n, &h)) && h) {
        for (UINTN i = 0; i < n && PTR_NABS < MAX_PTR; i++) {
            void *p = 0;
            if (!EFI_ERROR(BS->HandleProtocol(h[i], &g2, &p)) && p) {
                EFI_ABSOLUTE_POINTER_PROTOCOL *ap = p;
                int seen = 0;
                for (int k = 0; k < PTR_NABS; k++)
                    if (PTR_ABS[k] == ap) seen = 1;
                if (!seen) {
                    ap->Reset(ap, 0);
                    PTR_ABS[PTR_NABS++] = ap;
                }
            }
        }
        BS->FreePool(h);
    }
    if (PTR_X == 0 && PTR_Y == 0)
        PTR_X = PTR_Y = -1;             /* centred on first use, when the size is known */
}

static int
pointer_poll(void)
{
    int ev = 0, w = (int)ui_width(), h = (int)ui_height();
    int down = PTR_DOWN;

    for (int i = 0; i < PTR_NREL; i++) {
        EFI_SIMPLE_POINTER_STATE st;
        if (EFI_ERROR(PTR_REL[i]->GetState(PTR_REL[i], &st)))
            continue;
        int dx = st.RelativeMovementX, dy = st.RelativeMovementY;
        /* A little acceleration: the counts are the device's, not pixels, and
         * a fast flick has to be able to cross a 4K panel. */
        if (dx > 6 || dx < -6) dx *= 2;
        if (dy > 6 || dy < -6) dy *= 2;
        if (dx || dy) {
            PTR_X += dx; PTR_Y += dy;
            ev |= PE_MOVED;
        }
        if (st.RelativeMovementZ)
            ev |= st.RelativeMovementZ < 0 ? PE_UP : PE_DOWNW;
        down = st.LeftButton;
    }
    for (int i = 0; i < PTR_NABS; i++) {
        EFI_ABSOLUTE_POINTER_STATE st;
        EFI_ABSOLUTE_POINTER_MODE *m = PTR_ABS[i]->Mode;
        if (EFI_ERROR(PTR_ABS[i]->GetState(PTR_ABS[i], &st)) || !m)
            continue;
        UINT64 rx = m->AbsoluteMaxX - m->AbsoluteMinX;
        UINT64 ry = m->AbsoluteMaxY - m->AbsoluteMinY;
        if (rx && ry) {
            PTR_X = (int)(((st.CurrentX - m->AbsoluteMinX) * (UINT64)(w - 1)) / rx);
            PTR_Y = (int)(((st.CurrentY - m->AbsoluteMinY) * (UINT64)(h - 1)) / ry);
            ev |= PE_MOVED;
        }
        down = (int)(st.ActiveButtons & 1);
    }

    if (PTR_X < 0) PTR_X = 0;
    if (PTR_Y < 0) PTR_Y = 0;
    if (PTR_X >= w) PTR_X = w - 1;
    if (PTR_Y >= h) PTR_Y = h - 1;
    if (down && !PTR_DOWN)
        ev |= PE_DOWN;
    PTR_DOWN = down;
    return ev;
}

/* Wait for a key, a click on a key, or the pointer moving onto one.
 *
 * The cursor is shown whenever a pointer device is present: hiding it until
 * something moved left a machine whose pointer sends no events to the
 * loader with nothing on screen to say a pointer was even looked for.
 *
 * `budget` is a countdown in milliseconds that survives across calls: a
 * caller that returns here after a hover continues the same ten seconds
 * instead of being given a fresh ten. NULL waits for ever.
 */
static int
wait_event(EFI_INPUT_KEY *key, int *item, UINTN *budget)
{
    int have = PTR_NREL + PTR_NABS;
    int last = -2;

    if (PTR_X < 0) {
        PTR_X = (int)ui_width() / 2;
        PTR_Y = (int)ui_height() / 2;
    }
    if (have)
        PTR_ACTIVE = 1;
    ui_cursor(PTR_X, PTR_Y, PTR_ACTIVE);
    for (;;) {
        if (ST->ConIn && !EFI_ERROR(ST->ConIn->ReadKeyStroke(ST->ConIn, key)))
            return EV_KEY;
        /* USB devices appear some time after their controller is connected,
         * and the menu is already on screen by then: look again, twice a
         * second for the first ten. */
        if (PTR_RESCANS < 20 && ++PTR_TICKS >= 250) {
            PTR_TICKS = 0;
            PTR_RESCANS++;
            pointers_find();
            have = PTR_NREL + PTR_NABS;
            if (have && !PTR_ACTIVE) {
                PTR_ACTIVE = 1;
                ui_cursor(PTR_X, PTR_Y, 1);
            }
        }
        if (have) {
            int e = pointer_poll();
            if ((e & (PE_MOVED | PE_DOWN)) && !PTR_ACTIVE)
                PTR_ACTIVE = 1;
            if (e & PE_MOVED || ((e & PE_DOWN) && PTR_ACTIVE))
                ui_cursor(PTR_X, PTR_Y, PTR_ACTIVE);
            if (e & (PE_UP | PE_DOWNW)) {
                key->UnicodeChar = 0;
                key->ScanCode = (e & PE_UP) ? 0x01 : 0x02;
                return EV_KEY;
            }
            int hit = ui_menu_hit(PTR_X, PTR_Y);
            if ((e & PE_DOWN) && hit >= 0) {
                *item = hit;
                return EV_CLICK;
            }
            if ((e & PE_MOVED) && hit >= 0 && hit != last) {
                last = hit;
                *item = hit;
                return EV_HOVER;
            }
            if (hit < 0)
                last = -2;
        }
        if (budget) {
            if (*budget < 2)
                return EV_NONE;
            *budget -= 2;
        }
        BS->Stall(2000);
    }
}

/* A message and a button. Any key or a click dismisses it. */
static void
notice(const char *title, const char *const *lines, int n, const char *button,
       const char *hint)
{
    EFI_INPUT_KEY key;
    int item = 0;

    ui_notice(title, lines, n, button, hint);
    mirrors_show();
    for (;;) {
        int e = wait_event(&key, &item, 0);
        if (e == EV_KEY || e == EV_CLICK)
            return;
    }
}

static void
res_row(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, char *out, int cap)
{
    char wa[24], ha[24];
    u64_to_dec(gop->Mode->Info->HorizontalResolution, wa, sizeof wa);
    u64_to_dec(gop->Mode->Info->VerticalResolution, ha, sizeof ha);

    int i = 0;
    for (const char *p = "Resolution: "; *p && i < cap - 1; p++) out[i++] = *p;
    for (char *p = wa; *p && i < cap - 1; p++)                   out[i++] = *p;
    if (i < cap - 1)                                             out[i++] = 'x';
    for (char *p = ha; *p && i < cap - 1; p++)                    out[i++] = *p;
    for (const char *p = "\nChange the screen size"; *p && i < cap - 1; p++)
        out[i++] = *p;
    out[i] = 0;
}

/* The loader and kernel use packed 32-bit pixels. A padded scanline is
 * valid, so check its byte length rather than assuming width * 4. */
static UINT32
gop_pixel_format(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi)
{
    const UINT32 *mask = mi->PixelInformation;
    if (mi->PixelFormat == PixelBitMask &&
        mask[1] == 0x0000FF00 && mask[3] == 0xFF000000) {
        if (mask[0] == 0x00FF0000 && mask[2] == 0x000000FF)
            return PixelBlueGreenRedReserved8BitPerColor;
        if (mask[0] == 0x000000FF && mask[2] == 0x00FF0000)
            return PixelRedGreenBlueReserved8BitPerColor;
    }
    return mi->PixelFormat;
}

static int
mode_usable(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi)
{
    return mi && gop_pixel_format(mi) <= PixelBlueGreenRedReserved8BitPerColor &&
           mi->HorizontalResolution && mi->HorizontalResolution <= 0xFFFF &&
           mi->VerticalResolution && mi->VerticalResolution <= 0xFFFF &&
           mi->PixelsPerScanLine >= mi->HorizontalResolution &&
           mi->PixelsPerScanLine <= 0xFFFFFFFFu / 4;
}

static int
gop_framebuffer(const EFI_GRAPHICS_OUTPUT_PROTOCOL *g, struct ui_fb *fb)
{
    if (!g || g == unrestored_gop || !g->Mode || g->Mode->SizeOfInfo < sizeof(*g->Mode->Info) ||
        !mode_usable(g->Mode->Info))
        return 0;
    const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = g->Mode->Info;
    UINT64 base = g->Mode->FrameBufferBase, size = g->Mode->FrameBufferSize;
    UINT32 stride = mi->PixelsPerScanLine * 4;
    if (!base || size > ~base || (UINT64)stride * mi->VerticalResolution > size)
        return 0;
    if (fb)
        *fb = (struct ui_fb){ (ui_u8 *)(UINTN)base, mi->HorizontalResolution,
                              mi->VerticalResolution, stride };
    return 1;
}

/* QueryMode returns an allocation. Keep a copy before SetMode can change the
 * active mode or invalidate a firmware driver's internal pointers. */
static int
query_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *g, UINT32 mode,
           EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info)
{
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = 0;
    UINTN size = 0;
    if (!g->QueryMode || EFI_ERROR(g->QueryMode(g, mode, &size, &mi)) || !mi)
        return 0;
    int valid = size >= sizeof(*mi);
    if (valid)
        copy(info, mi, sizeof(*mi));
    BS->FreePool(mi);
    return valid && mode_usable(info) &&
           info->HorizontalResolution >= 640 && info->VerticalResolution >= 480;
}

/* --- the resolution list ---------------------------------------------------
 *
 * Every mode the firmware offers that we can actually draw in, plus a row for
 * typing one. A list rather than the single cycling row it replaced: cycling
 * is fine for two options and useless for twenty-odd, which is what a real
 * machine advertises.
 */
#define RES_MAX 24

static char     RES_TEXT[RES_MAX + 1][24];
static UINT32   RES_MODE[RES_MAX];
static int      RES_N;

static void
res_build(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    RES_N = 0;
    for (UINT32 i = 0; i < gop->Mode->MaxMode && RES_N < RES_MAX; i++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mi;
        if (!query_mode(gop, i, &mi))
            continue;

        /* Skip a size already listed: the firmware offers the same geometry
         * several times over with different internals, and a menu with
         * 1280x1024 in it three times is a menu nobody trusts. */
        char buf[24];
        char wa[12], ha[12];
        u64_to_dec(mi.HorizontalResolution, wa, sizeof wa);
        u64_to_dec(mi.VerticalResolution, ha, sizeof ha);
        int k = 0;
        for (char *q = wa; *q; q++) buf[k++] = *q;
        buf[k++] = 'x';
        for (char *q = ha; *q; q++) buf[k++] = *q;
        buf[k] = 0;

        int dup = 0;
        for (int j = 0; j < RES_N; j++) {
            int e = 1;
            for (int c = 0; c < 24; c++) {
                if (RES_TEXT[j][c] != buf[c]) { e = 0; break; }
                if (!buf[c]) break;
            }
            if (e) { dup = 1; break; }
        }
        if (dup)
            continue;

        for (int c = 0; c <= k; c++)
            RES_TEXT[RES_N][c] = buf[c];
        RES_MODE[RES_N] = i;
        RES_N++;
    }

    const char *custom = "Type a size...";
    int c = 0;
    for (const char *q = custom; *q; q++) RES_TEXT[RES_N][c++] = *q;
    RES_TEXT[RES_N][c] = 0;
}

/* Read a decimal number on the panel, echoing it as it is typed. */
static UINT32
res_read_number(const char *prompt)
{
    UINT32 v = 0;
    char shown[32];

    for (;;) {
        int i = 0;
        for (const char *q = prompt; *q && i < 24; q++) shown[i++] = *q;
        char num[12];
        u64_to_dec(v, num, sizeof num);
        for (char *q = num; *q && i < 30; q++) shown[i++] = *q;
        shown[i] = 0;

        const char *rows[1] = { shown };
        ui_notice("Custom resolution", rows, 1, "Accept", "digits, Enter to accept");
        mirrors_show();

        EFI_INPUT_KEY key;
        int item = 0, e;
        do
            e = wait_event(&key, &item, 0);
        while (e == EV_HOVER);
        if (e == EV_CLICK)
            return v;
        if (key.UnicodeChar == L'\r' || key.UnicodeChar == L'\n')
            return v;
        if (key.UnicodeChar >= L'0' && key.UnicodeChar <= L'9')
            v = v * 10 + (UINT32)(key.UnicodeChar - L'0');
        if (key.UnicodeChar == 8 && v)          /* backspace */
            v /= 10;
    }
}



/* Set a mode, and keep it only if the firmware's own account of it adds up.
 *
 * A GOP can accept a mode and then describe it in a way the display does not
 * scan out: a row length that is not the one being shown, or an aperture too
 * small for the rows it claims. Drawn into anyway, that is the picture sheared
 * into dotted lines, or a logo repeated across the screen, both of which a
 * desktop with an NVIDIA card showed at sizes other than 800x600. The numbers
 * cannot prove a mode is right, but they can prove one is wrong, and a wrong
 * one is refused here, in the menu, where there is still a screen to say so on.
 */
/* "Keep this resolution?", drawn in the new mode, and Enter within ten
 * seconds to keep it -- the question every desktop asks after a mode change,
 * for the same reason. The numbers the firmware reports for a mode are no
 * proof the screen shows it: AMD's GOP on a Ryzen APU and on the ASUS TUF
 * "sets" the smaller modes without leaving the panel's native timing, and
 * reports a row length that is the mode's rather than the panel's. Every
 * check above passes and the picture comes out as three or four squashed
 * copies side by side. Nobody can read the question on a screen like that,
 * so nobody presses Enter, and the old mode comes back on its own. */
static int
mode_confirmed(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    struct ui_fb uifb;
    EFI_INPUT_KEY key;
    const char *msg[2] = { "Keep this resolution?",
                           "If you can read this, press Enter" };

    if (!gop_framebuffer(gop, &uifb))
        return 0;
    ui_init(&uifb);
    ui_notice("Resolution", msg, 2, "Keep", "going back in 10 seconds");

    if (ST->ConIn)
        while (!EFI_ERROR(ST->ConIn->ReadKeyStroke(ST->ConIn, &key)))
            ;                   /* the key that chose the mode is not an answer */
    UINTN left = 10000;                 /* one countdown, however many hovers */
    for (;;) {
        int item = 0;
        int e = wait_event(&key, &item, &left);
        if (e == EV_NONE)
            break;
        if (e == EV_CLICK)
            return 1;
        if (e == EV_KEY)
            return key.UnicodeChar == L'\r' || key.UnicodeChar == L'\n';
    }
    return 0;
}

static int
mode_set_checked(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, UINT32 mode)
{
    struct ui_fb before, after;
    if (!gop_framebuffer(gop, &before))
        return 0;
    UINT32 was = gop->Mode->Mode;
    UINT32 format = gop_pixel_format(gop->Mode->Info);
    if (mode == was)
        return 1;

    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION want;
    if (!gop->SetMode || !query_mode(gop, mode, &want))
        return 0;

    EFI_STATUS result = gop->SetMode(gop, mode);
    if (EFI_ERROR(result) && gop_framebuffer(gop, &after) &&
        gop->Mode->Mode == was && gop_pixel_format(gop->Mode->Info) == format &&
        after.base == before.base && after.stride == before.stride &&
        after.width == before.width && after.height == before.height)
        return 0;
    if (!EFI_ERROR(result) && gop_framebuffer(gop, 0) &&
        gop->Mode->Mode == mode &&
        gop->Mode->Info->HorizontalResolution == want.HorizontalResolution &&
        gop->Mode->Info->VerticalResolution == want.VerticalResolution &&
        mode_confirmed(gop))
        return 1;

    describe_gop(gop, L"schos: mode not kept, going back:");
    if (EFI_ERROR(gop->SetMode(gop, was)) || !gop_framebuffer(gop, &after) ||
        gop->Mode->Mode != was || gop_pixel_format(gop->Mode->Info) != format ||
        after.stride != before.stride || after.width != before.width ||
        after.height != before.height) {
        unrestored_gop = gop;
        ui_init(0);
        print(L"schos: firmware did not restore the previous mode\r\n");
    }
    return 0;
}

/* Said on the screen that is still working, then back to the menu. */
static void
res_refused(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    struct ui_fb uifb;
    const char *msg[1] = { "Not kept -- back to the size before" };

    if (!gop_framebuffer(gop, &uifb))
        return;
    ui_init(&uifb);
    notice("Resolution", msg, 1, "OK", "any key to go back");
}

static void
res_choose(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    int sel = 0;
    int echoed = -1;
    static const char hint[] =
        "W/S or arrows to choose, Enter to apply, Esc or Q to go back";

    for (;;) {
        struct ui_fb uifb;
        if (!gop_framebuffer(gop, &uifb))
            return;
        ui_init(&uifb);

        res_build(gop);

        const char *items[RES_MAX + 1];
        for (int i = 0; i <= RES_N; i++)
            items[i] = RES_TEXT[i];

        if (sel > RES_N) sel = RES_N;
        ui_menu("Resolution", items, RES_N + 1, sel, hint);

        if (echoed < 0)
            serial_menu("Resolution", items, RES_N + 1, sel, hint, 0);
        echoed = sel;
        mirrors_show();

        for (;;) {
            EFI_INPUT_KEY key;
            int item = -1, act = 0;
            int e = wait_event(&key, &item, 0);

            if (e == EV_HOVER || e == EV_CLICK) {
                if (item != sel) {
                    sel = item;
                    ui_menu_select(sel);
                    serial_item(items, sel, sel, 0);
                    mirrors_show();
                }
                act = e == EV_CLICK;
            } else {
                CHAR16 c = key.UnicodeChar;
                /* Q as well as Esc, for the same reason f8_window() accepts
                 * 'o' as well as F8: on a serial line a lone ESC byte is
                 * indistinguishable from the start of an escape sequence, so
                 * the terminal driver holds it back waiting for the rest and
                 * it never arrives as a key. Esc is the obvious thing to
                 * press on a screen and unreachable on a cable. */
                if (key.ScanCode == 0x17 || c == 27 || c == L'q' || c == L'Q')
                    return;
                int to = sel;
                if (key.ScanCode == 0x01 || c == L'w' || c == L'W')
                    to = (sel + RES_N) % (RES_N + 1);
                else if (key.ScanCode == 0x02 || c == L's' || c == L'S')
                    to = (sel + 1) % (RES_N + 1);
                else if (c == L'\r' || c == L'\n')
                    act = 1;
                if (to != sel) {
                    sel = to;
                    ui_menu_select(sel);
                    serial_item(items, sel, sel, 0);
                    mirrors_show();
                }
            }
            if (!act)
                continue;

            if (sel < RES_N) {
                if (!mode_set_checked(gop, RES_MODE[sel])) {
                    res_refused(gop);
                    return;
                }
                return;
            }
            /* Typed. Matched against the same filtered list, so a size that
             * would shear cannot be reached by typing it either. */
            UINT32 w = res_read_number("Width:  ");
            UINT32 h = res_read_number("Height: ");
            for (UINT32 i = 0; i < gop->Mode->MaxMode; i++) {
                EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mi;
                if (!query_mode(gop, i, &mi))
                    continue;
                if (mi.HorizontalResolution == w && mi.VerticalResolution == h) {
                    if (!mode_set_checked(gop, i)) {
                        res_refused(gop);
                        return;
                    }
                    return;
                }
            }
            /* Nothing matched. Saying so beats silently keeping the old mode
             * and letting the user wonder whether the key registered. */
            const char *msg[1] = { "No such mode -- keeping this one" };
            notice("Resolution", msg, 1, "OK", "any key to go back");
            return;
        }
    }
}

static UINT32 build_e820(const UINT8 *mapbuf, UINTN mapsize, UINTN descsize,
                         struct e820entry *out);

/* Both defined below, next to the hand-off code they belong to. The system
 * information panel reads the same two facts the kernel will be handed, on
 * purpose: a panel with its own idea of what counts as usable memory, or its
 * own ACPI search, would be a second implementation to keep in step. */
static UINT32 efi_type_to_e820(UINT32 t);
static UINT64 find_rsdp(void);

/* CPU brand string, from CPUID leaves 0x80000002..4. Forty-eight bytes of
 * ASCII split across twelve registers, usually with leading spaces on Intel
 * parts, so it is trimmed on the way out. A CPU that does not implement the
 * extended leaves reports a maximum below 0x80000004, and there is nothing to
 * substitute -- saying "unknown" is better than printing whatever registers
 * happened to hold. */
static void
cpu_brand(char *out, int cap)
{
    UINT32 eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(0x80000000u));
    if (eax < 0x80000004u) {
        int i = 0;
        for (const char *q = "unknown"; *q && i < cap - 1; q++) out[i++] = *q;
        out[i] = 0;
        return;
    }

    char raw[49];
    int n = 0;
    for (UINT32 leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                                 : "a"(leaf));
        UINT32 regs[4] = { eax, ebx, ecx, edx };
        for (int r = 0; r < 4; r++)
            for (int b = 0; b < 4; b++)
                raw[n++] = (char)((regs[r] >> (b * 8)) & 0xFF);
    }
    raw[48] = 0;

    const char *src = raw;
    while (*src == ' ') src++;
    int i = 0;
    while (*src && i < cap - 1) out[i++] = *src++;
    while (i > 0 && out[i - 1] == ' ') i--;
    out[i] = 0;
}

/* Total conventional memory, in MB, from the UEFI memory map.
 *
 * This is a *look*, not the hand-off: GetMemoryMap is called again at exit
 * because any allocation between here and there invalidates the map key, and
 * calling it once for both purposes is how a loader gets EFI_INVALID_PARAMETER
 * from ExitBootServices long after the mistake. The count is deliberately of
 * the types the kernel will treat as usable, so it matches what the system
 * later reports rather than what the firmware owns. */
// The firmware's memory map, read into the one buffer there is.
//
// There used to be two of these, each with its own guess at how big a memory
// map gets -- 32 KB where it mattered and 16 KB here -- and both guesses were
// wrong on real hardware. The one here was the worse of the two, because it
// did not fail loudly: GetMemoryMap answered EFI_BUFFER_TOO_SMALL, this
// returned zero, and the System Information screen reported **0 MB usable** on
// a machine with sixteen gigabytes in it.
//
// So: one buffer, one function, and the size comes from the firmware rather
// than from an estimate. A call with a zero size fails on purpose and fills in
// what is needed; it allocates nothing, so a caller that needs the map key for
// ExitBootServices still has a valid one.
static EFI_STATUS
map_read(UINTN *size, UINTN *key, UINTN *dsize, UINT32 *dver)
{
    EFI_STATUS st;

    *size = 0;
    st = BS->GetMemoryMap(size, (EFI_MEMORY_DESCRIPTOR *)mapbuf,
                          key, dsize, dver);
    if (st == EFI_BUFFER_TOO_SMALL && *size > sizeof mapbuf)
        return st;               /* the caller decides how loudly to complain */

    *size = sizeof mapbuf;
    return BS->GetMemoryMap(size, (EFI_MEMORY_DESCRIPTOR *)mapbuf,
                            key, dsize, dver);
}

/* Who owns [lo, hi), when it was not ours to take.
 *
 * claim_span() calls this when something under the kernel outlives the
 * firmware. Which thing decides whether it matters: boot-services memory is
 * the firmware's until ExitBootServices and the kernel's after it, while
 * runtime services or ACPI tables under the kernel are a machine that will
 * corrupt itself. So every descriptor in the range that is not free, and not
 * the loader's own, is named. */
static void
explain_range(UINT64 lo, UINT64 hi)
{
    UINTN size, key, dsize;
    UINT32 dver;

    if (EFI_ERROR(map_read(&size, &key, &dsize, &dver)) || !dsize)
        return;
    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(mapbuf + off);
        UINT64 a = d->PhysicalStart, b = a + d->NumberOfPages * 4096;
        /* Free memory, and what claim_span() just took, are not in the way. */
        if (b <= lo || a >= hi || d->Type == EfiConventionalMemory ||
            d->Type == EfiLoaderData)
            continue;
        print(L"schos:   type "); print_dec(d->Type);
        print(L" at "); print_hex(a); print(L".."); print_hex(b);
        print(L"\r\n");
    }
}

static UINT64
memory_mb(void)
{
    UINTN size = 0, mapkey = 0, dsize = 0;
    UINT32 dver = 0;
    UINT64 pages = 0;

    if (EFI_ERROR(map_read(&size, &mapkey, &dsize, &dver)))
        return 0;

    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(mapbuf + off);
        if (efi_type_to_e820(d->Type) == E820_USABLE)
            pages += d->NumberOfPages;
    }
    return (pages * 4096u) / (1024u * 1024u);
}

/* Narrow a CHAR16 string into ASCII for the panel. The firmware vendor is the
 * only UTF-16 string on this screen; anything outside ASCII becomes '?' rather
 * than being silently dropped, so a name that does not fit still looks like a
 * name. */
static void
narrow(const CHAR16 *src, char *out, int cap)
{
    int i = 0;
    if (src)
        while (src[i] && i < cap - 1) {
            CHAR16 c = src[i];
            out[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
            i++;
        }
    out[i] = 0;
}

/* The system information screen.
 *
 * Everything here is read at the moment it is shown rather than captured at
 * startup: the resolution can have been changed by the row above it, and a
 * panel that still reports the mode the machine booted with is worse than no
 * panel. */
static void
sys_info(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    char vendor[40], cpu[52], mode[32], mem[24], fw[24], spec[24], acpi[24];

    narrow(ST->FirmwareVendor, vendor, sizeof vendor);
    cpu_brand(cpu, sizeof cpu);

    {
        char w[16], h[16];
        u64_to_dec(gop->Mode->Info->HorizontalResolution, w, sizeof w);
        u64_to_dec(gop->Mode->Info->VerticalResolution, h, sizeof h);
        int i = 0;
        for (char *q = w; *q && i < (int)sizeof mode - 1; q++) mode[i++] = *q;
        if (i < (int)sizeof mode - 1) mode[i++] = 'x';
        for (char *q = h; *q && i < (int)sizeof mode - 1; q++) mode[i++] = *q;
        mode[i] = 0;
    }

    {
        char n[24];
        u64_to_dec(memory_mb(), n, sizeof n);
        int i = 0;
        for (char *q = n; *q && i < (int)sizeof mem - 1; q++) mem[i++] = *q;
        for (const char *q = " MB usable"; *q && i < (int)sizeof mem - 1; q++)
            mem[i++] = *q;
        mem[i] = 0;
    }

    /* The firmware's own revision, and the UEFI revision it implements. These
     * disagree often and the difference matters when reading a bug report:
     * one names the build, the other names the contract. */
    {
        char hi[16], lo[16];
        u64_to_dec(ST->FirmwareRevision >> 16, hi, sizeof hi);
        u64_to_dec(ST->FirmwareRevision & 0xFFFF, lo, sizeof lo);
        int i = 0;
        for (char *q = hi; *q && i < (int)sizeof fw - 1; q++) fw[i++] = *q;
        if (i < (int)sizeof fw - 1) fw[i++] = '.';
        for (char *q = lo; *q && i < (int)sizeof fw - 1; q++) fw[i++] = *q;
        fw[i] = 0;
    }
    {
        /* EFI_TABLE_HEADER is { UINT64 Signature; UINT32 Revision; ... }, so
         * Revision is at offset 8. At offset 4 this read the upper half of the
         * "IBI SYST" signature and displayed it as "21587.2286". */
        UINT32 rev = *(UINT32 *)(ST->Hdr + 8);
        char hi[16], lo[16];
        u64_to_dec(rev >> 16, hi, sizeof hi);
        u64_to_dec((rev & 0xFFFF) / 10, lo, sizeof lo);
        int i = 0;
        for (char *q = hi; *q && i < (int)sizeof spec - 1; q++) spec[i++] = *q;
        if (i < (int)sizeof spec - 1) spec[i++] = '.';
        for (char *q = lo; *q && i < (int)sizeof spec - 1; q++) spec[i++] = *q;
        spec[i] = 0;
    }

    /* Whether ACPI was found, because its absence is not cosmetic: no RSDP
     * means no MADT, no IOAPIC and no SMP, and that has already been debugged
     * once from the far end. */
    {
        const char *v = find_rsdp() ? "present" : "NOT FOUND";
        int i = 0;
        for (const char *q = v; *q && i < (int)sizeof acpi - 1; q++) acpi[i++] = *q;
        acpi[i] = 0;
    }

    static const char *const labels[] = {
        "Firmware", "Firmware revision", "UEFI revision",
        "Processor", "Memory", "Display", "ACPI",
    };
    const char *values[7];
    values[0] = vendor;
    values[1] = fw;
    values[2] = spec;
    values[3] = cpu;
    values[4] = mem;
    values[5] = mode;
    values[6] = acpi;

    ui_panel("System Information", labels, values, 7, "Any key to go back");

    serial_puts("\n-- System Information --\n");
    for (int i = 0; i < 7; i++) {
        serial_puts("  ");
        serial_puts(labels[i]);
        serial_puts("  ");
        serial_puts(values[i]);
        serial_puts("\n");
    }
    serial_puts("Any key to go back\n");
    mirrors_show();

    EFI_INPUT_KEY key;
    int item = 0;
    for (;;) {
        int e = wait_event(&key, &item, 0);
        if (e == EV_KEY || e == EV_CLICK)
            return;
    }
}

/* --- other systems ------------------------------------------------------------
 *
 * A boot manager that can only boot itself is a menu with one item. Other
 * operating systems on this machine leave their loader at a known path on an
 * EFI system partition, and chain-loading one is the firmware's own
 * LoadImage and StartImage: no ExitBootServices of ours is involved, and if the
 * other loader gives control back the menu is still here.
 *
 * Only paths that are well known are probed. Walking every directory of every
 * volume would find more and would also find things that are not an operating
 * system, and a boot menu that lists a firmware updater is not an improvement.
 */
#define MAX_OTHERS 6

static const struct { const CHAR16 *path; const char *name; } KNOWN_LOADERS[] = {
    { L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",     "Windows Boot Manager" },
    { L"\\EFI\\ubuntu\\shimx64.efi",               "Ubuntu" },
    { L"\\EFI\\debian\\shimx64.efi",               "Debian" },
    { L"\\EFI\\fedora\\shimx64.efi",               "Fedora" },
    { L"\\EFI\\arch\\grubx64.efi",                 "Arch Linux" },
    { L"\\EFI\\opensuse\\grubx64.efi",             "openSUSE" },
    { L"\\EFI\\systemd\\systemd-bootx64.efi",      "systemd-boot" },
    { L"\\EFI\\refind\\refind_x64.efi",            "rEFInd" },
    { L"\\EFI\\BOOT\\BOOTX64.EFI",                 "Another EFI loader" },
};

static struct {
    EFI_HANDLE     vol;
    const CHAR16  *path;
    char           text[96];            /* "name\ndetail", as the menu wants it */
} OTHERS[MAX_OTHERS];
static int OTHER_N;

static void
others_find(void)
{
    EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_HANDLE *h = 0;
    UINTN n = 0;

    OTHER_N = 0;
    if (EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &fs_guid, 0, &n, &h)) || !h)
        return;

    for (UINTN i = 0; i < n && OTHER_N < MAX_OTHERS; i++) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
        EFI_FILE_PROTOCOL *root = 0;
        if (EFI_ERROR(BS->HandleProtocol(h[i], &fs_guid, (void **)&fs)) || !fs)
            continue;
        if (EFI_ERROR(fs->OpenVolume(fs, &root)) || !root)
            continue;

        for (UINTN k = 0; k < sizeof KNOWN_LOADERS / sizeof KNOWN_LOADERS[0] &&
                          OTHER_N < MAX_OTHERS; k++) {
            /* Our own volume is probed too -- SchOS shares the ESP with
             * Windows on a laptop -- but the fallback path there is this
             * loader, and offering to start ourselves again is no help. */
            if (h[i] == BOOT_VOL && k == sizeof KNOWN_LOADERS / sizeof KNOWN_LOADERS[0] - 1)
                continue;
            EFI_FILE_PROTOCOL *f = 0;
            if (EFI_ERROR(root->Open(root, &f, (CHAR16 *)KNOWN_LOADERS[k].path,
                                     EFI_FILE_MODE_READ, 0)) || !f)
                continue;
            f->Close(f);

            int o = OTHER_N++;
            OTHERS[o].vol  = h[i];
            OTHERS[o].path = KNOWN_LOADERS[k].path;
            int c = 0;
            for (const char *q = KNOWN_LOADERS[k].name; *q && c < 40; q++)
                OTHERS[o].text[c++] = *q;
            OTHERS[o].text[c++] = '\n';
            for (const char *q = "Start it from "; *q; q++)
                OTHERS[o].text[c++] = *q;
            char pn[48];
            narrow(KNOWN_LOADERS[k].path, pn, sizeof pn);
            for (const char *q = pn; *q && c < (int)sizeof OTHERS[o].text - 1; q++)
                OTHERS[o].text[c++] = *q;
            OTHERS[o].text[c] = 0;
        }
        root->Close(root);
    }
    BS->FreePool(h);
}

/* Start another loader. The device path for LoadImage is the volume's own path
 * with one more node on the end naming the file: copy the volume's nodes up to
 * its terminator, append a file-path node, and terminate again. */
static void
chain_load(int o)
{
    EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    static UINT8 dp[512];
    UINT8 *vol = 0;
    UINTN len = 0;

    if (EFI_ERROR(BS->HandleProtocol(OTHERS[o].vol, &dp_guid, (void **)&vol)) || !vol)
        return;

    for (;;) {
        UINTN nl = (UINTN)vol[len + 2] | ((UINTN)vol[len + 3] << 8);
        if (nl < 4 || len + nl > sizeof dp - 64)
            return;
        if (vol[len] == 0x7F && vol[len + 1] == 0xFF)   /* End of Entire Path */
            break;
        len += nl;
    }
    copy(dp, vol, len);

    UINTN chars = 0;
    while (OTHERS[o].path[chars])
        chars++;
    UINTN nl = 4 + (chars + 1) * 2;
    if (len + nl + 4 > sizeof dp)
        return;
    dp[len] = 4; dp[len + 1] = 4;                       /* media, file path */
    dp[len + 2] = (UINT8)nl; dp[len + 3] = (UINT8)(nl >> 8);
    copy(dp + len + 4, OTHERS[o].path, (chars + 1) * 2);
    len += nl;
    dp[len] = 0x7F; dp[len + 1] = 0xFF; dp[len + 2] = 4; dp[len + 3] = 0;

    EFI_HANDLE img = 0;
    if (EFI_ERROR(BS->LoadImage(0, SELF, dp, 0, 0, &img)) || !img) {
        const char *msg[1] = { "The firmware would not load it." };
        notice("Start another system", msg, 1, "OK", "any key to go back");
        return;
    }
    BS->StartImage(img, 0, 0);
    BS->UnloadImage(img);
}

/* Ask the firmware to open its own setup on the next start, then restart.
 *
 * This used to halt with "reset to reach firmware setup", which is the screen
 * of a loader that never learned the protocol. The firmware publishes a
 * variable for exactly this: OsIndicationsSupported says what it can do and
 * OsIndications is where the request goes. Not every firmware has it, and the
 * ones that do not are told so rather than restarted for nothing. */
static void
firmware_setup(void)
{
    EFI_RUNTIME_SERVICES *rt = ST->RuntimeServices;
    EFI_GUID gv = EFI_GLOBAL_VARIABLE_GUID;
    UINT64 supported = 0, cur = 0;
    UINTN sz = sizeof supported;
    UINT32 attr = EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                  EFI_VARIABLE_RUNTIME_ACCESS;

    if (EFI_ERROR(rt->GetVariable(L"OsIndicationsSupported", &gv, 0, &sz,
                                  &supported)) ||
        !(supported & EFI_OS_INDICATIONS_BOOT_TO_FW_UI)) {
        const char *msg[2] = { "This firmware cannot be asked to open its",
                               "setup. Use its own key when powering on." };
        notice("Firmware Setup", msg, 2, "OK", "any key to go back");
        return;
    }

    UINT32 a = 0;
    sz = sizeof cur;
    if (EFI_ERROR(rt->GetVariable(L"OsIndications", &gv, &a, &sz, &cur)))
        cur = 0;
    cur |= EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
    if (EFI_ERROR(rt->SetVariable(L"OsIndications", &gv, attr, sizeof cur, &cur))) {
        const char *msg[1] = { "The firmware refused the request." };
        notice("Firmware Setup", msg, 1, "OK", "any key to go back");
        return;
    }
    rt->ResetSystem(EfiResetCold, 0, 0, 0);
    for (;;) __asm__ volatile("hlt");
}

static void
power(UINTN how)
{
    ST->RuntimeServices->ResetSystem(how, 0, 0, 0);
    for (;;) __asm__ volatile("hlt");
}

enum { A_BOOT, A_VERBOSE, A_OTHER, A_DISPLAY, A_INFO, A_FIRMWARE, A_RESTART,
       A_SHUTDOWN, A_DEBUG };

static int
boot_menu(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    int selected = 0;
    int echoed = -1;            // the serial copy: header once, then moves
    char resbuf[96];

    connect_all();
    pointers_find();
    others_find();

    for (;;) {
        /* Re-read the framebuffer every pass: choosing a resolution moves it,
         * and drawing where it used to be is a black screen with no
         * explanation. */
        struct ui_fb uifb;
        if (!gop_framebuffer(gop, &uifb)) {
            ui_init(0);
            return 1;
        }
        ui_init(&uifb);

        res_row(gop, resbuf, sizeof resbuf);

        // The debugger entry is compiled out rather than hidden, because a
        // menu item that is present and refuses is an invitation to work out
        // how to make it not refuse. An ISO built for anybody else has no way
        // to turn a network debugger on, because the code that would set the
        // flag is not in it.
        //
        // An item is a label, then a newline and a line of detail; a leading
        // \001 starts a new group, drawn with a gap above it. `what` says what
        // each row does, because the number of rows is not fixed: other
        // systems found on the disks are listed after the two ways of
        // starting this one.
        const char *items[8 + MAX_OTHERS];
        int what[8 + MAX_OTHERS], arg[8 + MAX_OTHERS];
        int nitems = 0;
#define ITEM(text, a, x) do { items[nitems] = (text); what[nitems] = (a); arg[nitems] = (x); nitems++; } while (0)
        ITEM("Boot SchOS\nStart the system", A_BOOT, 0);
        ITEM("Boot SchOS (verbose)\nShow kernel messages while starting", A_VERBOSE, 0);
        for (int o = 0; o < OTHER_N; o++)
            ITEM(OTHERS[o].text, A_OTHER, o);
        ITEM(resbuf, A_DISPLAY, 0);
        ITEM("System Information\nFirmware, processor and memory", A_INFO, 0);
        ITEM("\001Firmware Setup\nRestart into the UEFI settings", A_FIRMWARE, 0);
        ITEM("Restart\nReboot the machine", A_RESTART, 0);
        ITEM("Shut Down\nPower the machine off", A_SHUTDOWN, 0);
#ifdef SCHOS_DEBUG
        ITEM(DEBUG_BOOT ? "Remote debugging: on\nschdbgd, port 4444"
                        : "Remote debugging: off\nschdbgd, port 4444", A_DEBUG, 0);
#endif
        const char *hint = "W/S or arrows to choose, Enter to select - number keys jump";
        if (selected >= nitems) selected = 0;

        ui_menu("SchOS Boot Manager", items, nitems, selected, hint);

        // The same menu on the serial line: the whole thing once, then one
        // line per *move*. Reprinting on every keypress would be correct and
        // unreadable -- a serial terminal has no cursor to paint over, so an
        // unrecognised key would scroll the selection past again for nothing.
        if (echoed < 0) {
            serial_menu("Boot Manager", items, nitems, selected, hint, 1);
        }
        echoed = selected;
        mirrors_show();

        for (;;) {
            EFI_INPUT_KEY key;
            int item = -1, act = 0;
            int e = wait_event(&key, &item, 0);
            int to = selected;

            if (e == EV_HOVER || e == EV_CLICK) {
                to = item;
                act = e == EV_CLICK;
            } else {
                CHAR16 c = key.UnicodeChar;
                if (key.ScanCode == 0x01 || c == L'w' || c == L'W')
                    to = (selected + nitems - 1) % nitems;
                else if (key.ScanCode == 0x02 || c == L's' || c == L'S')
                    to = (selected + 1) % nitems;
                else if (c >= L'1' && c <= L'9' && (int)(c - L'1') < nitems)
                    to = (int)(c - L'1');
                else if (c == L'\r' || c == L'\n')
                    act = 1;
            }

            if (to != selected) {
                selected = to;
                ui_menu_select(selected);
                serial_item(items, selected, selected, 1);
                echoed = selected;
                mirrors_show();
            }
            if (!act)
                continue;

            switch (what[selected]) {
            case A_BOOT:     return 0;
            case A_VERBOSE:  return 1;
            case A_OTHER:    chain_load(arg[selected]); break;
            case A_DISPLAY:  res_choose(gop); break;
            case A_INFO:     sys_info(gop); break;
            case A_FIRMWARE: firmware_setup(); break;
            case A_RESTART:  power(EfiResetCold); break;
            case A_SHUTDOWN: power(EfiResetShutdown); break;
#ifdef SCHOS_DEBUG
            // A toggle rather than an action: picking it changes what the
            // entry says and leaves you in the menu, so the state you booted
            // with is the state you can see before you boot.
            case A_DEBUG:    DEBUG_BOOT = !DEBUG_BOOT; echoed = -1; break;
#endif
            }
            break;              // repaint: the thing that ran may have changed the screen
        }
    }
}

/* --- the other displays -----------------------------------------------------
 *
 * A machine with two adapters has two screens, and the loader drew on one of
 * them. The other was black through the splash, black through the F8 menu, and
 * black until vgpud started several seconds into userspace -- which from the
 * outside is indistinguishable from a display that does not work.
 *
 * LocateProtocol() answers with the first GOP and offers no way to ask for the
 * rest, so the rest are found by handle. Each one is then fed the *primary's
 * framebuffer* as a Blt source: the loader keeps drawing into one piece of
 * memory exactly as before, and this copies it outward at the points where a
 * screen is finished.
 *
 * Blt rather than a second framebuffer to draw into, because a virtio GOP does
 * not have one -- it reports a FrameBufferBase of zero and implements Blt and
 * nothing else. Which is the same fact that made a virtio-only machine
 * reboot-loop; see kernel/core/main.c.
 */
#define MAX_MIRRORS 4
static EFI_GRAPHICS_OUTPUT_PROTOCOL *mirror_gop[MAX_MIRRORS];
static EFI_GRAPHICS_OUTPUT_PROTOCOL *primary_gop;
static UINT32 primary_gop_pci;
static UINTN mirror_n;

static void describe_gop(EFI_GRAPHICS_OUTPUT_PROTOCOL *g, const CHAR16 *tag);

static void
mirrors_find(EFI_GRAPHICS_OUTPUT_PROTOCOL *primary)
{
    EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_HANDLE *handles = 0;
    UINTN count = 0;

    primary_gop = primary;

    // An off switch, because this is a nicety and booting is not.
    //
    // Everything below talks to display adapters the machine may be using for
    // something else, through firmware drivers of wildly varying quality. If
    // that goes wrong there is no console left to say so on and no way to ask
    // a person anything -- so the answer has to already be on the volume.
    // `\schos\nomirror` is an empty file whose only job is to exist.
    if (boot_file_exists(L"\\schos\\nomirror")) {
        print(L"schos: \\schos\\nomirror present; not mirroring\r\n");
        return;
    }

    if (!BS->LocateHandleBuffer ||
        EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &gop_guid, 0,
                                         &count, &handles)) || !handles)
        return;

    for (UINTN i = 0; i < count && mirror_n < MAX_MIRRORS; i++) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *g = 0;
        if (EFI_ERROR(BS->HandleProtocol(handles[i], &gop_guid, (void **)&g)))
            continue;
        if (!g || g == primary || !g->Blt || !g->Mode || !g->Mode->Info)
            continue;

        // Not a second display: the console splitter. Firmware installs one
        // GOP of its own on a virtual handle and forwards every Blt to all of
        // the real ones -- the primary included. Mirroring onto it copied the
        // primary onto itself through the splitter's idea of the mode, which
        // stops being the primary's the moment the resolution menu changes
        // it: the picture landed again, offset and with the wrong row length,
        // over the one already there. That was the doubled, sheared screen with
        // the logo's edges repeated down it, at every size but the one the
        // firmware booted in. A real adapter's GOP is on a handle with a path
        // to the device; the splitter's has none.
        void *dp = 0;
        EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
        if (EFI_ERROR(BS->HandleProtocol(handles[i], &dp_guid, &dp)) || !dp)
            continue;

        // Only mirror onto a BLT-only device, such as QEMU's virtio head.
        // A second linear GOP may drive the same panel from a different
        // aperture. Leave it, and all secondary mode settings, alone.
        if (g->Mode->Info->PixelFormat == PixelBltOnly &&
            !g->Mode->FrameBufferBase && !g->Mode->FrameBufferSize)
            mirror_gop[mirror_n++] = g;
    }
    BS->FreePool(handles);
}

/* Put what is on the primary onto all of them. Centred when the sizes differ,
 * cropped when the other display is smaller -- the same rules the kernel's
 * console mirror and vgpud's both use, because it is the same picture. */
static void
mirrors_show(void)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *primary = primary_gop;

    if (!mirror_n || !gop_framebuffer(primary, 0) ||
        gop_pixel_format(primary->Mode->Info) != PixelBlueGreenRedReserved8BitPerColor)
        return;

    UINTN sw    = primary->Mode->Info->HorizontalResolution;
    UINTN sh    = primary->Mode->Info->VerticalResolution;
    UINTN delta = (UINTN)primary->Mode->Info->PixelsPerScanLine * 4;

    for (UINTN i = 0; i < mirror_n; i++) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *g = mirror_gop[i];
        if (!g->Mode || !g->Mode->Info || g->Mode->FrameBufferBase ||
            g->Mode->Info->PixelFormat != PixelBltOnly)
            continue;
        UINTN w  = g->Mode->Info->HorizontalResolution;
        UINTN h  = g->Mode->Info->VerticalResolution;
        UINTN cw = w < sw ? w : sw;
        UINTN ch = h < sh ? h : sh;

        // One refusal and the whole feature stops for this boot. A firmware
        // Blt that fails once will fail every time, and retrying it on every
        // screen is how a cosmetic feature turns into a hang.
        if (EFI_ERROR(g->Blt(g, (void *)(UINTN)primary->Mode->FrameBufferBase,
                             EfiBltBufferToVideo, 0, 0,
                             (w - cw) / 2, (h - ch) / 2, cw, ch, delta))) {
            mirror_n = 0;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Choosing a display, and saying what was chosen
//
// LocateProtocol answers with *a* GOP. On a laptop with switchable graphics
// there are several -- the integrated adapter, the discrete one, sometimes a
// console splitter on top of both -- and which one comes back first is not
// something the specification says anything about. Drawing into the wrong one
// is a black screen with the firmware's cursor still blinking on it, which is
// indistinguishable from a loader that crashed.
//
// So all of them are looked at, and the choice is made on what they report
// rather than on the order they were handed over.
// ---------------------------------------------------------------------------

static const CHAR16 *
fmt_name(UINT32 f)
{
    switch (f) {
    case 0:  return L"RGBX";
    case 1:  return L"BGRX";
    case 2:  return L"bitmask";
    default: return L"Blt-only";
    }
}

static void
describe_gop(EFI_GRAPHICS_OUTPUT_PROTOCOL *g, const CHAR16 *tag)
{
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi =
        g->Mode && g->Mode->SizeOfInfo >= sizeof(*mi) ? g->Mode->Info : 0;

    print(tag);
    if (!mi) { print(L" (no mode information)\r\n"); return; }

    print(L" "); print_dec(mi->HorizontalResolution);
    print(L"x");  print_dec(mi->VerticalResolution);
    print(L" "); print(fmt_name(mi->PixelFormat));
    print(L" scanline "); print_dec(mi->PixelsPerScanLine);
    print(L" fb "); print_hex(g->Mode->FrameBufferBase);
    print(L" size "); print_hex(g->Mode->FrameBufferSize);
    print(L"\r\n");
}

/* Prefer the real GOP backing the firmware's console over an unrelated
 * adapter with a larger mode. Use LocateProtocol's answer as a fallback on
 * firmware that does not expose a linear framebuffer through ConsoleOut. */
static EFI_GRAPHICS_OUTPUT_PROTOCOL *
pick_gop(EFI_GRAPHICS_OUTPUT_PROTOCOL *first, EFI_HANDLE *selected)
{
    EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GUID path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *console = 0;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *best = gop_framebuffer(first, 0) ? first : 0;
    EFI_HANDLE *handles = 0;
    UINTN count = 0;
    UINT64 console_base = 0;
    int best_score = 0;

    if (ST->ConsoleOutHandle &&
        !EFI_ERROR(BS->HandleProtocol(ST->ConsoleOutHandle, &gop_guid,
                                     (void **)&console)) &&
        gop_framebuffer(console, 0)) {
        console_base = console->Mode->FrameBufferBase;
        best = console;
        best_score = 2;
        *selected = ST->ConsoleOutHandle;
    }
    UINT64 best_area = best ? (UINT64)best->Mode->Info->HorizontalResolution *
                             best->Mode->Info->VerticalResolution : 0;

    if (!BS->LocateHandleBuffer ||
        EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &gop_guid, 0, &count, &handles)) ||
        !handles)
        return best;

    print(L"schos: "); print_dec((UINT32)count); print(L" display adapter(s)\r\n");
    for (UINTN i = 0; i < count; i++) {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *g = 0;
        if (EFI_ERROR(BS->HandleProtocol(handles[i], &gop_guid, (void **)&g)) || !g)
            continue;
        describe_gop(g, L"  gop:");
        if (!gop_framebuffer(g, 0))
            continue;

        void *path = 0;
        int physical = !EFI_ERROR(BS->HandleProtocol(handles[i], &path_guid, &path)) && path;
        int score = physical;
        if (console_base && g->Mode->FrameBufferBase == console_base)
            score += 2;
        UINT64 area = (UINT64)g->Mode->Info->HorizontalResolution *
                               g->Mode->Info->VerticalResolution;
        if (!best || score > best_score || (score == best_score && area > best_area)) {
            best = g;
            best_score = score;
            best_area = area;
            *selected = handles[i];
        } else if (!*selected && g == best)
            *selected = handles[i];
    }
    BS->FreePool(handles);
    return best;
}

static UINT32
gop_pci_address(EFI_HANDLE gop_handle)
{
    EFI_GUID pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
    EFI_GUID path_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_PCI_IO_PROTOCOL *pci = 0;
    UINTN segment, bus, device, function;

    if (!gop_handle)
        return 0;
    if (EFI_ERROR(BS->HandleProtocol(gop_handle, &pci_guid, (void **)&pci))) {
        void *path = 0;
        EFI_HANDLE parent;
        if (!BS->LocateDevicePath ||
            EFI_ERROR(BS->HandleProtocol(gop_handle, &path_guid, &path)) || !path ||
            EFI_ERROR(BS->LocateDevicePath(&pci_guid, &path, &parent)) ||
            EFI_ERROR(BS->HandleProtocol(parent, &pci_guid, (void **)&pci)))
            return 0;
    }
    if (!pci || !pci->GetLocation ||
        EFI_ERROR(pci->GetLocation(pci, &segment, &bus, &device, &function)) ||
        segment || bus > 255 || device > 31 || function > 7)
        return 0;
    return SCHBOOT_FB_PCI_VALID | (UINT32)((bus << 8) | (device << 3) | function);
}

/* Wait briefly for F8, exactly as the BIOS loader does, and show the same
 * menu if it comes. One prompt, one key, one screen -- the resolution chooser
 * lives in that menu rather than in a second prompt of its own.
 */
static int
f8_window(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
    print(L"Press F8 for boot options... ");

    EFI_INPUT_KEY key;
    for (UINTN waited = 0; waited < 1500; waited += 10) {
        if (ST->ConIn && !EFI_ERROR(ST->ConIn->ReadKeyStroke(ST->ConIn, &key))) {
            /* SCAN_F8 is 0x12. A serial console sends no scan codes at all, so
             * 'o' is accepted too -- otherwise this is unreachable for anyone
             * working over a serial line, which is how it is usually driven. */
            if (key.ScanCode == 0x12 || key.UnicodeChar == L'o' ||
                key.UnicodeChar == L'O') {
                print(L"\r\n");
                return boot_menu(gop);
            }
            break;
        }
        BS->Stall(10000);
    }
    print(L"booting\r\n");
    return 0;
}

static UINT64
setup_framebuffer(void)
{
    EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
    EFI_HANDLE selected = 0;

    BS->LocateProtocol(&gop_guid, 0, (void **)&gop);

    // Which adapter, on a machine that has more than one. Everything this
    // prints goes to the firmware's text console, which is cleared a few lines
    // below before the splash is drawn -- so on a boot that works nobody ever
    // sees it, and on a boot that dies before the splash it is the only thing
    // on the screen.
    gop = pick_gop(gop, &selected);
    if (!gop) {
        print(L"schos: no usable linear framebuffer; continuing on serial\r\n");
        return 0;
    }
    describe_gop(gop, L"schos: display");
    primary_gop_pci = gop_pci_address(selected);

    // The other displays, before anything is drawn: the F8 menu is the first
    // thing on screen and there is no reason for it to be the one screen that
    // does not reach them.
    mirrors_find(gop);

    // F8 first, on whatever mode the firmware left us in, because the menu has
    // to be visible in order to offer a different one. Anything it changes is
    // reflected below, which is why nothing is read from gop->Mode until after.
    VERBOSE_BOOT = f8_window(gop);

    // Re-read after any mode change: Info and FrameBufferBase both describe the mode
    // that is current, and the framebuffer can move when the mode changes.
    //
    // And say so again. The description printed before the menu is of the mode
    // the firmware left; this one is of the mode actually being handed to the
    // kernel, and on a machine where changing the resolution loses the splash
    // entirely, the difference between the two lines is the bug report. It
    // costs nothing on a boot that works -- ClearScreen is a few lines below.
    describe_gop(gop, L"schos: booting with");
    struct ui_fb uifb;
    if (!gop_framebuffer(gop, &uifb)) {
        print(L"schos: display mode is unusable; continuing on serial\r\n");
        return 0;
    }

    handoff.base = gop->Mode->FrameBufferBase;
    handoff.size = gop->Mode->FrameBufferSize;
    handoff.width = uifb.width;
    handoff.height = uifb.height;
    handoff.stride = uifb.stride;
    handoff.format = gop_pixel_format(gop->Mode->Info);

    // Tell the firmware its console is empty before drawing over it. ConOut
    // keeps its own idea of what is on screen and repaints that region when it
    // feels like it -- a screenshot showed a black band across the top third,
    // which is its text area put back on top of the splash.
    if (ST && ST->ConOut)
        ST->ConOut->ClearScreen(ST->ConOut);

    ui_init(&uifb);
    ui_splash("Preparing to boot");
    mirrors_show();

    // From here on, diagnostics go to COM1 rather than the console, or each one
    // is drawn across the splash.
    SPLASH_UP = ui_active();

    vprint(L"schos: framebuffer "); vprint_hex(handoff.base);
    vprint(L" "); vprint_hex(handoff.width);
    vprint(L"x"); vprint_hex(handoff.height);
    vprint(L"\r\n");

    return handoff.base;
}

// ---------------------------------------------------------------------------
// Memory map
//
// UEFI hands out EFI_MEMORY_DESCRIPTORs; the kernel parses E820 entries. The
// translation happens here rather than in the kernel, so that
// kernel/arch/x86_64/e820.c stays the one place that understands a memory map.
// ---------------------------------------------------------------------------

static UINT32
efi_type_to_e820(UINT32 t)
{
    switch (t) {
    // Boot services memory is ours the moment ExitBootServices returns, and
    // the loader's own pages likewise -- the kernel is what runs next.
    case EfiConventionalMemory:
    case EfiBootServicesCode:
    case EfiBootServicesData:
    case EfiLoaderCode:
    case EfiLoaderData:
        return E820_USABLE;
    case EfiACPIReclaimMemory:
        return E820_ACPI;
    case EfiACPIMemoryNVS:
        return E820_NVS;
    default:
        // Runtime services, MMIO, unusable, persistent, reserved: all of it is
        // memory the kernel must not allocate from.
        return E820_RESERVED;
    }
}

// ---------------------------------------------------------------------------

static int
guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
    const UINT8 *p = (const UINT8 *)a, *q = (const UINT8 *)b;
    for (UINTN i = 0; i < sizeof(EFI_GUID); i++)
        if (p[i] != q[i])
            return 0;
    return 1;
}

// Translate a UEFI memory map into E820 entries.
//
// Adjacent runs of the same type are coalesced: a real UEFI map is routinely
// over a hundred descriptors and the kernel accepts E820_MAXENTRIES, so
// without this it would see a truncated map and believe the machine has less
// memory than it does. Boot services memory becomes usable here, which is what
// makes the coalescing effective -- it is most of the fragmentation.
//
// A function rather than inline code because it has to run twice: once before
// ExitBootServices, and again if that fails and the map is re-read.
static UINT32
build_e820(const UINT8 *mapbuf, UINTN mapsize, UINTN descsize,
           struct e820entry *out)
{
    // Sorted by address first. The specification does not promise an ordered
    // map, firmware that hands one over unsorted exists, and merging only
    // finds neighbours that sit next to each other in the list.
    static struct e820entry raw[1024];
    UINT32 nraw = 0, nent = 0;

    for (UINTN off = 0; off + descsize <= mapsize && nraw < 1024;
         off += descsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(mapbuf + off);
        struct e820entry e = { d->PhysicalStart, d->NumberOfPages * 0x1000,
                               efi_type_to_e820(d->Type), 1 };
        UINT32 i = nraw++;
        while (i > 0 && raw[i - 1].base > e.base) {
            raw[i] = raw[i - 1];
            i--;
        }
        raw[i] = e;
    }

    for (UINT32 i = 0; i < nraw && nent < E820_MAXENTRIES; i++) {
        if (nent > 0 && out[nent-1].type == raw[i].type &&
            out[nent-1].base + out[nent-1].length == raw[i].base) {
            out[nent-1].length += raw[i].length;
            continue;
        }
        out[nent++] = raw[i];
    }
    return nent;
}

// The ACPI RSDP, from the UEFI configuration table.
//
// The kernel's own search scans the EBDA and 0xE0000-0x100000. That is a BIOS
// convention, and UEFI firmware is under no obligation to leave a copy there --
// OVMF does not. The kernel therefore found no RSDP, so no MADT, so no IOAPIC,
// so nothing routed IRQ 4: it booted to a shell prompt on polled serial output
// and then ignored every key, which reads as a broken console rather than a
// missing table.
//
// ACPI 2.0 is preferred over 1.0 because its RSDP carries the XSDT, whose
// entries are 64-bit; the 1.0 RSDT is kept only as a fallback.
static UINT64
find_rsdp(void)
{
    EFI_GUID acpi20 = EFI_ACPI_20_TABLE_GUID;
    EFI_GUID acpi10 = EFI_ACPI_10_TABLE_GUID;
    EFI_CONFIGURATION_TABLE *t =
        (EFI_CONFIGURATION_TABLE *)ST->ConfigurationTable;
    UINT64 fallback = 0;

    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++) {
        if (guid_eq(&t[i].VendorGuid, &acpi20))
            return (UINT64)(UINTN)t[i].VendorTable;
        if (guid_eq(&t[i].VendorGuid, &acpi10))
            fallback = (UINT64)(UINTN)t[i].VendorTable;
    }
    return fallback;
}

// The SMBIOS entry point, the same way: 3.0's 64-bit one first, since a
// table above 4 GB is out of reach of the 2.x one.
static UINT64
find_smbios(void)
{
    EFI_GUID sm3 = SMBIOS3_TABLE_GUID;
    EFI_GUID sm2 = SMBIOS_TABLE_GUID;
    EFI_CONFIGURATION_TABLE *t =
        (EFI_CONFIGURATION_TABLE *)ST->ConfigurationTable;
    UINT64 fallback = 0;

    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++) {
        if (guid_eq(&t[i].VendorGuid, &sm3))
            return (UINT64)(UINTN)t[i].VendorTable;
        if (guid_eq(&t[i].VendorGuid, &sm2))
            fallback = (UINT64)(UINTN)t[i].VendorTable;
    }
    return fallback;
}

#include "resume.inc"

/* After ExitBootServices: the fixed hand-off block the kernel reads first
 * (include/arch/schboot.h). The memory map is the caller's to add. */
static void
write_handoff_block(UINT64 rsdp, UINT64 smbios)
{
    zero((void *)SCHBOOT_BASE, SCHBOOT_E820_MAP - SCHBOOT_BASE);
    *(UINT64 *)SCHBOOT_FB_BASE   = handoff.base;
    *(UINT64 *)SCHBOOT_FB_SIZE   = handoff.size;
    *(UINT32 *)SCHBOOT_FB_WIDTH  = handoff.width;
    *(UINT32 *)SCHBOOT_FB_HEIGHT = handoff.height;
    *(UINT32 *)SCHBOOT_FB_STRIDE = handoff.stride;
    *(UINT32 *)SCHBOOT_FB_FORMAT = handoff.format;
    if (handoff.base)
        *(UINT32 *)SCHBOOT_FB_PCI = primary_gop_pci;
    *(UINT64 *)SCHBOOT_FONT_ADDR = handoff.font;
    *(UINT32 *)SCHBOOT_FONT_LEN  = handoff.font_len;

    // Keep the legacy mode block for consumers that still read it.
    if (handoff.base && handoff.base <= 0xFFFFFFFFULL &&
        handoff.width <= 0xFFFF && handoff.height <= 0xFFFF && handoff.stride <= 0xFFFF) {
        *(UINT32 *)SCHBOOT_VBE_LFB = (UINT32)handoff.base;
        *(UINT16 *)SCHBOOT_VBE_WIDTH = (UINT16)handoff.width;
        *(UINT16 *)SCHBOOT_VBE_HEIGHT = (UINT16)handoff.height;
        *(UINT16 *)SCHBOOT_VBE_STRIDE = (UINT16)handoff.stride;
        *(UINT8  *)SCHBOOT_VBE_BPP = 32;
    }

    *(UINT64 *)SCHBOOT_RSDP_ADDR = rsdp;
    *(UINT64 *)SCHBOOT_SMBIOS_ADDR = smbios;
    *(UINT32 *)SCHBOOT_EFI_FLAG = SCHBOOT_EFI_MAGIC;
    *(UINT8  *)SCHBOOT_VERBOSE_FLAG = (UINT8)VERBOSE_BOOT;
    *(UINT8  *)SCHBOOT_DEBUG_FLAG   = (UINT8)DEBUG_BOOT;
    *(UINT64 *)SCHBOOT_FW_SUM = fw_sum_now;
    if (SPLASH_UP)
        *(UINT32 *)SCHBOOT_SPLASH = SCHBOOT_SPLASH_REV;
}

/* After ExitBootServices: the page tables the kernel is entered on, identity
 * and the high half alike. Why all 512 entries, and why 2 MB pages on some
 * processors: see the comments where EfiMain calls this, and gb_pages(). */
static void
build_boot_tables(void)
{
    UINT64 *pml4 = (UINT64 *)PML4_ADDR;
    UINT64 *pdpt = (UINT64 *)PDPT_ADDR;
    zero(pml4, 0x1000);
    zero(pdpt, 0x1000);
    pml4[0]   = PDPT_ADDR | PTE_P | PTE_W;      // identity
    pml4[256] = PDPT_ADDR | PTE_P | PTE_W;      // 0xffff800000000000
    if (!low_pds) {
        for (int i = 0; i < 512; i++)
            pdpt[i] = ((UINT64)i << 30) | PTE_P | PTE_PS | PTE_W;
    } else {
        UINT64 *pd = (UINT64 *)(UINTN)low_pds;
        for (int i = 0; i < 4 * 512; i++)
            pd[i] = ((UINT64)i << 21) | PTE_P | PTE_PS | PTE_W;
        for (int i = 0; i < 4; i++)
            pdpt[i] = (low_pds + (UINT64)i * 0x1000) | PTE_P | PTE_W;
    }
}


EFI_STATUS
EfiMain(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
    ST = systab;
    BS = systab->BootServices;
    SELF = image;

    print(L"SchOS UEFI loader\r\n");

    // The display comes first, before the kernel is read.
    //
    // It used to be the other way round, which meant the resolution prompt
    // appeared after the slowest step and the progress bar was drawn into a
    // framebuffer that did not exist yet -- every tick was silently discarded
    // and then the splash painted over the result. Setting the mode first also
    // puts the menu where a person expects it: at the start.
    // The volume first: what is on it decides some of what the display does,
    // and the display is the only thing that can report a failure afterwards.
    // The firmware's own memory, before this loader reserves any of its own.
    fw_sum_now = fw_map_sum();

    open_boot_volume(image);
    register_boot_entry(image);

    // A hibernated session first: if there is one to resume, this does not
    // come back (boot/uefi/resume.inc).
    try_resume(image);

    UINT64 fb = setup_framebuffer();

    struct kernel_image kernel = open_kernel();
    UINT64 entry = load_elf(&kernel);
    tramp_reserve();
    ui_progress_end();
    kernel.file->Close(kernel.file);

    // After the kernel rather than before it: the font is optional and the
    // kernel is not, so a machine that is going to fail should fail on the
    // thing that matters.
    //
    // Every stage from here to the jump names itself under the progress bar.
    // On a desktop this is invisible -- the stages take microseconds -- and on
    // a machine that stops, the label is the last thing on the screen and says
    // which call did not come back. That is the only diagnostic a laptop with
    // no serial port can give, and it costs a string.
    ui_progress_label("Reading the console font");
    load_console_font();

    vprint(L"schos: kernel entry "); vprint_hex(entry); vprint(L"\r\n");

    // Read while boot services still exist and the system table is guaranteed
    // valid; written to low memory further down, after the firmware has let go
    // of it, for the same reason the e820 map is.
    UINT64 rsdp = find_rsdp();
    vprint(L"schos: acpi rsdp "); vprint_hex(rsdp); vprint(L"\r\n");
    UINT64 smbios = find_smbios();

    // The memory map, and then out. GetMemoryMap must be the last thing before
    // ExitBootServices: the key it returns is invalidated by any allocation,
    // and AllocatePool for the map buffer is itself an allocation -- hence the
    // static buffer and the retry.
    ui_progress_label("Reading the memory map");

    // A quarter of a megabyte, and the size is not a guess.
    //
    // This was 32 KB, which is about 680 descriptors, and on real firmware
    // that is not enough: GetMemoryMap answered EFI_BUFFER_TOO_SMALL (0x5) and
    // the loader stopped there. A modern machine's map is not a handful of
    // regions -- it is every reserved range the firmware has ever carved out,
    // and the count is a property of the vendor rather than of the RAM.
    //
    // Asking first is what makes the size defensible rather than a bigger
    // guess: a call with a zero size fails on purpose and fills in how much is
    // actually needed. It allocates nothing, so the key from the real call
    // below is still valid -- which is the whole constraint this code is
    // written around.
    UINTN mapsize = 0, mapkey = 0, descsize = 0;
    UINT32 descver = 0;
    EFI_STATUS st;

    st = map_read(&mapsize, &mapkey, &descsize, &descver);
    if (st == EFI_BUFFER_TOO_SMALL && mapsize > sizeof mapbuf) {
        // Say the number. A loader that dies on "too small" without saying how
        // small is a loader that costs somebody a rebuild to find out.
        print(L"schos: the firmware's memory map needs ");
        print_dec(mapsize);
        print(L" bytes and this loader has ");
        print_dec(sizeof mapbuf);
        print(L"\r\n");
        die(L"memory map larger than the loader's buffer", st);
    }

    if (EFI_ERROR(st)) die(L"GetMemoryMap failed", st);

    // Translate before leaving, while the map is still readable and while
    // printing still works, but write it to low memory only after the firmware
    // has let go -- 0x30000 may well be firmware data until then.
    static struct e820entry e820[E820_MAXENTRIES];
    UINT32 nent = build_e820(mapbuf, mapsize, descsize, e820);

    // The hand-off block is written after ExitBootServices into memory nobody
    // allocated, which is safe only while the firmware keeps nothing there
    // that outlives it. Say so if it does, since the alternative is a kernel
    // that dies in a way nothing points back at.
    for (UINT32 i = 0; i < nent; i++)
        if (e820[i].type != E820_USABLE &&
            e820[i].base < SCHBOOT_E820_MAP + SCHBOOT_E820_MAX * 24 &&
            e820[i].base + e820[i].length > SCHBOOT_BASE) {
            print(L"schos: WARNING: firmware memory overlaps the hand-off "
                  L"block at 0x30000\r\n");
            ui_progress_label("Firmware memory at 0x30000 -- may not boot");
            BS->Stall(2000000);
            break;
        }

    // Truncation is silent data loss: phystop comes from the largest usable
    // region, so dropping the tail of the map can leave the kernel believing a
    // 16 GB machine has a fraction of that. Say so while there is still a
    // console to say it on -- after ExitBootServices there is nowhere to
    // report anything at all.
    if (nent >= E820_MAXENTRIES) {
        print(L"schos: WARNING: memory map truncated, some RAM will be unused\r\n");
        // And on the screen, because by this point print() goes to a serial
        // port that a laptop does not have. The entries that get dropped are
        // the high ones -- the map arrives sorted, and phystop is capped below
        // 4 GB anyway -- so this is a warning rather than a failure. It is
        // still not a thing to discover months later from a memory total that
        // never looked quite right.
        ui_progress_label("Memory map truncated -- some RAM unused");
        BS->Stall(2000000);
    }

    ui_progress_label("Leaving the firmware");
    vprint(L"schos: exiting boot services\r\n");

    st = BS->ExitBootServices(image, mapkey);
    if (EFI_ERROR(st)) {
        // The map changed underneath us between GetMemoryMap and here. Take it
        // again and retry once; this is normal and the specification expects
        // a loader to handle it.
        st = map_read(&mapsize, &mapkey, &descsize, &descver);
        if (EFI_ERROR(st)) die(L"GetMemoryMap failed on retry", st);
        // Translate again. The retry exists because the map *changed*, so
        // handing the kernel the table built from the previous one describes
        // memory the firmware has already rearranged. This path is normal on
        // real firmware and never taken under OVMF, which is why it survived.
        nent = build_e820(mapbuf, mapsize, descsize, e820);
        st = BS->ExitBootServices(image, mapkey);
        if (EFI_ERROR(st)) die(L"ExitBootServices failed", st);
    }

    // ---- no firmware services exist past this line ----
    //
    // ConOut is gone, but the *framebuffer* is not: it is memory, the firmware
    // has stopped using it, and ui_progress_label() is a write to it and
    // nothing more. That distinction is worth making rather than assuming --
    // an earlier version of this comment claimed nothing could report from
    // here, and that claim cost a round trip to a laptop and back to learn
    // which of three steps a machine had stopped in.

    __asm__ volatile("cli");


    write_handoff_block(rsdp, smbios);
    copy((void *)SCHBOOT_E820_MAP, e820, nent * sizeof e820[0]);
    *(UINT32 *)SCHBOOT_E820_COUNT = nent;

    // The page tables mboot_entry would have built. entry64low's first act is
    // a movabs to 0xffff8000...., so the high half must be mapped before the
    // jump, not after: identity alone triple faults on the first instruction.
    build_boot_tables();

    // The kernel segments that could not be read straight home are copied
    // there now, by tramp_go(), from a page they cannot overwrite -- and the
    // jump into the kernel is made from the same page.
    ui_progress_label(nlater ? "Placing and starting the kernel"
                             : "Starting the kernel");
    tramp_go(entry, fb);
}
