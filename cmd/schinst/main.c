// SPDX-License-Identifier: GPL-2.0-or-later
//
// schinst -- the SchOS installer.
//
//     schinst                    the text-mode installer
//     schinst --welcome          the live system's first screen: Install,
//                                Shell or Live system (does nothing when the
//                                system is not running live)
//     schinst --list             the disks, their partitions and free space
//     schinst --auto --disk D [--hostname H] [--root-password P]
//             [--user NAME [--full-name F] [--user-password P]]
//             [--keymap K] --yes
//                                erase disk D and install, without asking
//
// What it does, in order, whichever way it is driven:
//
//   1. A GPT, written here: an EFI system partition and a SchFS partition
//      (or a SchFS partition in free space beside an ESP already there).
//   2. BLKRRPART, so the kernel sees the new partitions without a reboot.
//   3. mkfs.vfat on a new ESP.
//   4. mkschfs from / onto the SchFS partition, --one-file-system so /proc,
//      /dev and the rest arrive as empty directories. File by file, not a copy
//      of the live ramdisk's blocks: the volume is made to the partition's
//      size, and the running system's own changes are not half copied.
//   5. The target mounted, and configured: host name, keyboard, root's
//      password, a user.
//   6. The loader and the disk kernel on the ESP. The ISO's kernel carries the
//      live root as its ramdisk and would boot the live system again; the ISO
//      also carries the disk kernel, in /usr/lib/schinst, for this.
//
// The screens are Windows XP's text-mode setup -- blue, a title underlined,
// the keys on a grey bar at the bottom -- walking bsdinstall's steps.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <poll.h>
#include <dirent.h>
#include <signal.h>
#include <termios.h>
#include <crypt.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <sys/random.h>
#include <sys/sysinfo.h>
#include <time.h>

// The .sip reader, for the package's header and image table; mkschfs does the
// reading of contents (lib/sip, docs/architecture/sip.md).
#define SIP_NO_ZSTD 1
#include "../../lib/sip/sha256.c"
#include "../../lib/sip/sip.c"

#ifndef BLKRRPART                        /* <sys/mount.h> has them on musl */
#define BLKRRPART    0x125F
#define BLKSSZGET    0x1268
#define BLKGETSIZE64 0x80081272u
#endif

#define SCHINST_DIR  "/usr/lib/schinst"
#define TARGET       "/mnt/schinst"
#define ESPMNT       "/mnt/schinst-esp"
#define LIVEIMG      "/dev/liveimg"
#define SRCMNT       "/mnt/schinst-src"
#define LOG          "/tmp/schinst.log"

#define ESP_MB       260
#define MIN_ROOT_MB  1024

static const char ESP_TYPE[]   = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B";
static const char SCHFS_TYPE[] = "47138FA9-B79C-47A6-9F7D-AC1F7F572D5E";
// Linux's swap partition type: what SchOS hibernates into (docs/architecture/power.md).
static const char SWAP_TYPE[]  = "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F";

/* ======================================================================
 * Small things
 * ====================================================================== */

static FILE *logf_;

static void
logmsg(const char *fmt, ...)
{
    if (!logf_)
        logf_ = fopen(LOG, "ae");
    if (!logf_)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf_, fmt, ap);
    va_end(ap);
    fputc('\n', logf_);
    fflush(logf_);
}

static char errbuf[512];

static int
fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(errbuf, sizeof errbuf, fmt, ap);
    va_end(ap);
    logmsg("error: %s", errbuf);
    return -1;
}

static int
read_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    size_t n = 0;
    ssize_t r;
    while (n + 1 < cap && (r = read(fd, buf + n, cap - 1 - n)) > 0)
        n += (size_t)r;
    close(fd);
    buf[n] = 0;
    return (int)n;
}

static int
write_file(const char *path, const char *data, mode_t mode)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.schinst", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return fail("cannot write %s: %s", path, strerror(errno));
    size_t n = strlen(data);
    if (write(fd, data, n) != (ssize_t)n || fsync(fd) != 0) {
        close(fd);
        return fail("cannot write %s: %s", path, strerror(errno));
    }
    close(fd);
    struct stat st;
    if (stat(path, &st) == 0) {
        chmod(tmp, st.st_mode & 07777);
        chown(tmp, st.st_uid, st.st_gid);
    }
    if (rename(tmp, path) != 0)
        return fail("cannot replace %s: %s", path, strerror(errno));
    return 0;
}

static int
copy_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY);
    if (in < 0)
        return fail("cannot read %s: %s", from, strerror(errno));
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        return fail("cannot write %s: %s", to, strerror(errno));
    }
    static char buf[65536];
    ssize_t n;
    int r = 0;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) {
            r = fail("writing %s: %s", to, strerror(errno));
            break;
        }
    if (n < 0)
        r = fail("reading %s: %s", from, strerror(errno));
    if (fsync(out) != 0 && !r)
        r = fail("writing %s: %s", to, strerror(errno));
    close(in);
    close(out);
    return r;
}

static void
mkdirs(const char *path, mode_t mode)
{
    char p[512];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    mkdir(p, mode);
}

// Run a program, its output to the log. Returns its exit status, or -1.
static int
run(char *const argv[], const char *input)
{
    char line[1024] = "";
    for (int i = 0; argv[i]; i++) {
        strncat(line, argv[i], sizeof line - strlen(line) - 2);
        strcat(line, " ");
    }
    logmsg("run: %s", line);
    int pin[2] = { -1, -1 };
    if (input && pipe(pin) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open(LOG, O_WRONLY | O_APPEND | O_CREAT, 0600);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        if (input) {
            dup2(pin[0], 0);
            close(pin[0]);
            close(pin[1]);
        } else {
            int z = open("/dev/null", O_RDONLY);
            if (z >= 0)
                dup2(z, 0);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (input) {
        close(pin[0]);
        write(pin[1], input, strlen(input));
        close(pin[1]);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return -1;
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (code != 0)
        logmsg("  exited %d", code);
    return code;
}

// The same in a child chrooted into the target.
static int
run_in_target(char *const argv[])
{
    logmsg("chroot %s: %s", TARGET, argv[0]);
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open(LOG, O_WRONLY | O_APPEND | O_CREAT, 0600);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        if (chroot(TARGET) != 0 || chdir("/") != 0)
            _exit(126);
        execv(argv[0], argv);
        _exit(127);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void
random_fill(void *p, size_t n)
{
    unsigned char *c = p;
    while (n) {
        ssize_t r = getrandom(c, n > 256 ? 256 : n, 0);
        if (r <= 0)
            break;
        c += r;
        n -= (size_t)r;
    }
}

// Is the running system the live one? Its root is the kernel's ramdisk.
static int
is_live(void)
{
    char buf[8192];
    if (read_file("/proc/mounts", buf, sizeof buf) < 0)
        return 0;
    for (char *l = buf; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl)
            *nl = 0;
        char src[256], mnt[256];
        if (sscanf(l, "%255s %255s", src, mnt) == 2 && strcmp(mnt, "/") == 0 &&
            strcmp(src, "/dev/ram0") == 0)
            return 1;
        l = nl ? nl + 1 : NULL;
    }
    return 0;
}

// Is anything from /dev/<name>* mounted?
static int
is_mounted_prefix(const char *name)
{
    char buf[8192], want[64];
    snprintf(want, sizeof want, "/dev/%s", name);
    size_t wl = strlen(want);
    if (read_file("/proc/mounts", buf, sizeof buf) < 0)
        return 0;
    for (char *l = buf; *l; ) {
        if (strncmp(l, want, wl) == 0 && (l[wl] == ' ' || l[wl] == 'p'))
            return 1;
        char *nl = strchr(l, '\n');
        if (!nl)
            break;
        l = nl + 1;
    }
    return 0;
}

/* ======================================================================
 * GPT
 * ====================================================================== */

static uint32_t crctab[256];

static uint32_t
crc32(const void *p, size_t n)
{
    if (!crctab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crctab[i] = c;
        }
    const unsigned char *b = p;
    uint32_t c = 0xFFFFFFFFu;
    while (n--)
        c = crctab[(c ^ *b++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void put16(unsigned char *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }
static void put64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = v >> (8 * i); }
static uint32_t get32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t get64(const unsigned char *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

// "C12A7328-F81F-11D2-..." into GPT's mixed-endian bytes.
static void
guid_parse(unsigned char out[16], const char *s)
{
    unsigned char raw[16];
    int n = 0;
    for (const char *c = s; *c && n < 16; c++) {
        if (*c == '-')
            continue;
        unsigned v;
        sscanf(c, "%2x", &v);
        raw[n++] = (unsigned char)v;
        c++;
    }
    out[0] = raw[3]; out[1] = raw[2]; out[2] = raw[1]; out[3] = raw[0];
    out[4] = raw[5]; out[5] = raw[4];
    out[6] = raw[7]; out[7] = raw[6];
    memcpy(out + 8, raw + 8, 8);
}

static void
guid_random(unsigned char out[16])
{
    random_fill(out, 16);
    out[7] = (out[7] & 0x0F) | 0x40;          // version 4, in the LE third field
    out[8] = (out[8] & 0x3F) | 0x80;
}

static int
guid_zero(const unsigned char g[16])
{
    for (int i = 0; i < 16; i++)
        if (g[i])
            return 0;
    return 1;
}

#define NENT 128

struct gpt_ent {
    unsigned char type[16], uniq[16];
    uint64_t first, last, attrs;
    char name[40];                       // ASCII; stored as UTF-16LE
};

enum { K_OTHER, K_ESP, K_SCHFS, K_FREE, K_MBR };

struct row {                             // one line of the partition screen
    int kind;
    int ent;                             // GPT entry, -1 for free space
    uint64_t first, last;                // sectors
};

struct disk {
    char name[32];
    uint64_t nsec;
    uint32_t ss;
    int gpt;                             // a valid GPT was read
    int mbr_parts;                       // partitions the kernel found without a GPT
    unsigned char guid[16];
    struct gpt_ent e[NENT];
    struct row rows[NENT * 2 + 2];
    int nrows;
};

static struct disk disks[16];
static int ndisks;

static uint64_t align_mb(const struct disk *d) { return 1048576 / d->ss; }
static uint64_t ent_sectors(const struct disk *d) { return (NENT * 128 + d->ss - 1) / d->ss; }
static uint64_t first_usable(const struct disk *d) { return 2 + ent_sectors(d); }
static uint64_t last_usable(const struct disk *d) { return d->nsec - 2 - ent_sectors(d); }

static int
type_kind(const unsigned char t[16])
{
    unsigned char g[16];
    guid_parse(g, ESP_TYPE);
    if (!memcmp(t, g, 16))
        return K_ESP;
    guid_parse(g, SCHFS_TYPE);
    if (!memcmp(t, g, 16))
        return K_SCHFS;
    return K_OTHER;
}

static int
devopen(const char *name, int flags)
{
    char p[64];
    snprintf(p, sizeof p, "/dev/%s", name);
    return open(p, flags);
}

static int
pread_all(int fd, void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fd, (char *)buf + done, n - done, (off_t)(off + done));
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static int
pwrite_all(int fd, const void *buf, size_t n, uint64_t off)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r = pwrite(fd, (const char *)buf + done, n - done, (off_t)(off + done));
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static void
gpt_read(struct disk *d)
{
    d->gpt = 0;
    memset(d->e, 0, sizeof d->e);
    int fd = devopen(d->name, O_RDONLY);
    if (fd < 0)
        return;
    unsigned char *h = calloc(1, d->ss);
    if (!h || pread_all(fd, h, d->ss, d->ss) != 0 || memcmp(h, "EFI PART", 8))
        goto out;
    uint32_t hsz = get32(h + 12), hcrc = get32(h + 16);
    if (hsz < 92 || hsz > d->ss)
        goto out;
    put32(h + 16, 0);
    if (crc32(h, hsz) != hcrc)
        goto out;
    uint64_t elba = get64(h + 72);
    uint32_t cnt = get32(h + 80), esz = get32(h + 84);
    if (esz < 128 || cnt * esz > 65536 || elba >= d->nsec)
        goto out;
    unsigned char *all = malloc((size_t)cnt * esz);
    if (!all || pread_all(fd, all, (size_t)cnt * esz, elba * d->ss) != 0) {
        free(all);
        goto out;
    }
    memcpy(d->guid, h + 56, 16);
    for (uint32_t i = 0; i < cnt && i < NENT; i++) {
        unsigned char *e = all + (size_t)i * esz;
        struct gpt_ent *g = &d->e[i];
        memcpy(g->type, e, 16);
        memcpy(g->uniq, e + 16, 16);
        g->first = get64(e + 32);
        g->last  = get64(e + 40);
        g->attrs = get64(e + 48);
        for (int k = 0; k < 36 && k < (int)sizeof g->name - 1; k++) {
            uint16_t ch = e[56 + 2 * k] | e[57 + 2 * k] << 8;
            if (!ch)
                break;
            g->name[k] = ch < 128 ? (char)ch : '?';
        }
    }
    free(all);
    d->gpt = 1;
out:
    free(h);
    close(fd);
}

// A table for a disk that has none: empty, with a new identity.
static void
gpt_new(struct disk *d)
{
    memset(d->e, 0, sizeof d->e);
    guid_random(d->guid);
    d->gpt = 1;
    d->mbr_parts = 0;
}

static int
gpt_write(struct disk *d)
{
    uint64_t es = ent_sectors(d);
    size_t ebytes = es * d->ss;
    unsigned char *ents = calloc(1, ebytes);
    unsigned char *h = calloc(1, d->ss);
    unsigned char *mbr = calloc(1, d->ss);
    if (!ents || !h || !mbr)
        return fail("out of memory");
    for (int i = 0; i < NENT; i++) {
        struct gpt_ent *g = &d->e[i];
        if (guid_zero(g->type))
            continue;
        unsigned char *e = ents + i * 128;
        memcpy(e, g->type, 16);
        memcpy(e + 16, g->uniq, 16);
        put64(e + 32, g->first);
        put64(e + 40, g->last);
        put64(e + 48, g->attrs);
        for (int k = 0; k < 36 && g->name[k]; k++)
            put16(e + 56 + 2 * k, (unsigned char)g->name[k]);
    }
    uint32_t ecrc = crc32(ents, NENT * 128);

    // The protective MBR: one partition of type 0xEE over the whole disk, so
    // a tool that knows only MBR sees a disk that is full rather than empty.
    unsigned char *p = mbr + 446;
    p[1] = 0x00; p[2] = 0x02; p[3] = 0x00;     // CHS of LBA 1
    p[4] = 0xEE;
    p[5] = 0xFF; p[6] = 0xFF; p[7] = 0xFF;
    put32(p + 8, 1);
    put32(p + 12, d->nsec - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(d->nsec - 1));
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    int fd = devopen(d->name, O_RDWR);
    if (fd < 0)
        return fail("cannot open /dev/%s: %s", d->name, strerror(errno));
    int r = 0;
    for (int copy = 0; copy < 2 && !r; copy++) {
        // copy 0: the backup at the end; copy 1: the primary. Backup first, so
        // a crash between the two leaves a disk whose primary is still the old,
        // self-consistent table.
        uint64_t my  = copy ? 1 : d->nsec - 1;
        uint64_t alt = copy ? d->nsec - 1 : 1;
        uint64_t elba = copy ? 2 : d->nsec - 1 - es;
        memset(h, 0, d->ss);
        memcpy(h, "EFI PART", 8);
        put32(h + 8, 0x00010000);
        put32(h + 12, 92);
        put64(h + 24, my);
        put64(h + 32, alt);
        put64(h + 40, first_usable(d));
        put64(h + 48, last_usable(d));
        memcpy(h + 56, d->guid, 16);
        put64(h + 72, elba);
        put32(h + 80, NENT);
        put32(h + 84, 128);
        put32(h + 88, ecrc);
        put32(h + 16, crc32(h, 92));
        if (pwrite_all(fd, ents, ebytes, elba * d->ss) != 0 ||
            pwrite_all(fd, h, d->ss, my * d->ss) != 0)
            r = fail("writing the partition table to /dev/%s: %s", d->name, strerror(errno));
    }
    if (!r && pwrite_all(fd, mbr, d->ss, 0) != 0)
        r = fail("writing the protective MBR: %s", strerror(errno));
    if (!r && fsync(fd) != 0)
        r = fail("flushing /dev/%s: %s", d->name, strerror(errno));
    // The kernel reads the table again; until it does the new partitions do
    // not exist.
    if (!r && ioctl(fd, BLKRRPART, 0) != 0)
        r = fail("the kernel could not reread the partition table of /dev/%s (%s)%s",
                 d->name, strerror(errno),
                 errno == EBUSY ? " -- a partition on it is mounted" : "");
    close(fd);
    free(ents);
    free(h);
    free(mbr);
    logmsg("wrote the GPT of %s", d->name);
    return r;
}

static void
build_rows(struct disk *d)
{
    d->nrows = 0;
    if (!d->gpt) {
        if (d->mbr_parts) {
            d->rows[d->nrows++] = (struct row){ K_MBR, -1, 0, d->nsec - 1 };
            return;
        }
        // Blank: all of it is free, less what a GPT will take.
        uint64_t a = align_mb(d);
        uint64_t lo = (first_usable(d) + a - 1) / a * a, hi = last_usable(d);
        if (hi > lo + a)
            d->rows[d->nrows++] = (struct row){ K_FREE, -1, lo, hi };
        return;
    }
    int order[NENT], n = 0;
    for (int i = 0; i < NENT; i++)
        if (!guid_zero(d->e[i].type))
            order[n++] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && d->e[order[j]].first < d->e[order[j - 1]].first; j--) {
            int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
    uint64_t a = align_mb(d), pos = first_usable(d);
    for (int k = 0; k <= n; k++) {
        uint64_t next = k < n ? d->e[order[k]].first : last_usable(d) + 1;
        uint64_t lo = (pos + a - 1) / a * a;
        if (next > lo && next - lo >= a)
            d->rows[d->nrows++] = (struct row){ K_FREE, -1, lo, next - 1 };
        if (k < n) {
            struct gpt_ent *g = &d->e[order[k]];
            d->rows[d->nrows++] = (struct row){ type_kind(g->type), order[k], g->first, g->last };
            if (g->last + 1 > pos)
                pos = g->last + 1;
        }
    }
}

static int
disk_has_esp(const struct disk *d)
{
    for (int i = 0; i < NENT; i++)
        if (d->gpt && !guid_zero(d->e[i].type) && type_kind(d->e[i].type) == K_ESP)
            return i;
    return -1;
}

static int
free_slot(const struct disk *d)
{
    for (int i = 0; i < NENT; i++)
        if (guid_zero(d->e[i].type))
            return i;
    return -1;
}

static int
add_ent(struct disk *d, const char *type, uint64_t first, uint64_t last, const char *name)
{
    int i = free_slot(d);
    if (i < 0)
        return -1;
    struct gpt_ent *g = &d->e[i];
    memset(g, 0, sizeof *g);
    guid_parse(g->type, type);
    guid_random(g->uniq);
    g->first = first;
    g->last = last;
    snprintf(g->name, sizeof g->name, "%s", name);
    return i;
}

static void
scan_disks(void)
{
    char buf[8192];
    ndisks = 0;
    if (read_file("/proc/partitions", buf, sizeof buf) < 0)
        return;
    char names[64][32];
    int n = 0;
    for (char *l = buf; *l && n < 64; ) {
        unsigned maj, min;
        unsigned long long kb;
        char nm[32];
        if (sscanf(l, "%u %u %llu %31s", &maj, &min, &kb, nm) == 4) {
            int dup = 0;
            for (int j = 0; j < n; j++)
                dup |= !strcmp(names[j], nm);
            if (!dup)
                snprintf(names[n++], 32, "%s", nm);
        }
        char *nl = strchr(l, '\n');
        if (!nl)
            break;
        l = nl + 1;
    }
    for (int i = 0; i < n && ndisks < 16; i++) {
        // A partition is a disk's name, "p", and a number.
        int part = 0;
        for (int j = 0; j < n; j++) {
            size_t L = strlen(names[j]);
            if (j != i && strncmp(names[i], names[j], L) == 0 && names[i][L] == 'p' &&
                isdigit((unsigned char)names[i][L + 1]))
                part = 1;
        }
        if (part)
            continue;
        if (!strcmp(names[i], "liveimg"))
            continue;                          // the medium's own image, read-only
        struct disk *d = &disks[ndisks];
        memset(d, 0, sizeof *d);
        snprintf(d->name, sizeof d->name, "%s", names[i]);
        int fd = devopen(d->name, O_RDONLY);
        if (fd < 0)
            continue;
        uint64_t bytes = 0;
        int ss = 0;
        if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || ioctl(fd, BLKSSZGET, &ss) != 0 || ss <= 0) {
            close(fd);
            continue;
        }
        close(fd);
        d->ss = (uint32_t)ss;
        d->nsec = bytes / (uint64_t)ss;
        if (d->nsec < 64 * align_mb(d))
            continue;                          // under 64 MB: not a target
        for (int j = 0; j < n; j++) {
            size_t L = strlen(d->name);
            if (strncmp(names[j], d->name, L) == 0 && names[j][L] == 'p')
                d->mbr_parts++;
        }
        gpt_read(d);
        if (d->gpt)
            d->mbr_parts = 0;
        build_rows(d);
        ndisks++;
    }
}

static void
partdev(char *out, size_t cap, const struct disk *d, int ent)
{
    snprintf(out, cap, "/dev/%sp%d", d->name, ent + 1);
}

static uint64_t mb(const struct disk *d, uint64_t sectors) { return sectors * d->ss / 1048576; }

/* ======================================================================
 * The installation itself
 * ====================================================================== */

struct settings {
    char hostname[64];
    char keymap[16];
    char rootpw[128];
    char user[33];
    char fullname[64];
    char userpw[128];
};

// The stages of an installation, in order. The progress page lists them.
enum { ST_DISK, ST_ESP, ST_COPY, ST_CONFIG, ST_BOOT, NSTAGES };
static const char *const STAGE_NAMES[NSTAGES] = {
    "Preparing the disk",
    "Formatting the EFI system partition",
    "Copying SchOS",
    "Configuring the new system",
    "Installing the boot loader",
};

// What the progress page is shown, from the engine. pct -1: stage skipped.
static void (*progress_cb)(int stage, int pct, const char *detail);

static void
progress(int stage, int pct, const char *detail)
{
    logmsg("[%3d%%] %s %s", pct, STAGE_NAMES[stage], detail ? detail : "");
    if (progress_cb)
        progress_cb(stage, pct, detail);
}

// What Setup installs.
//
//   SRC_IMAGE  SchOS as built: the live image as the kernel unpacked it, which
//              it keeps unchanged and serves read-only as /dev/liveimg
//              (kernel/dev/ramdisk.c). Mounted at SRCMNT and copied from there.
//              The default whenever it is there.
//   SRC_PKG    a .sip installation package, when one is at SCHINST_DIR, named
//              with --sip, or at the top of a mounted volume (discover_package).
//              The ISO no longer carries one: it was a second copy of the files
//              /dev/liveimg already has.
//   SRC_LIVE   the running system, with whatever this session changed.
enum { SRC_IMAGE, SRC_PKG, SRC_LIVE };
static int src = SRC_LIVE;

static struct {
    int      found;          // /dev/liveimg is there and mounted at SRCMNT
    uint64_t bytes;          // its files' total size
} img;

static struct {
    int      found;
    char     path[256];
    char     image[32];
    char     version[32];
    uint64_t bytes;          // its files' total size
    uint64_t size;           // the .sip's own size
} pkg;
#define use_pkg (src == SRC_PKG)

static void
find_package(const char *path)
{
    struct sip s;
    memset(&pkg, 0, sizeof pkg);
    if (sip_open(&s, path) != 0) {
        if (access(path, F_OK) == 0)
            logmsg("installation package %s: %s", path, s.err);
        sip_close(&s);
        return;
    }
    int i = sip_image_find(&s, "SchOS");
    if (i < 0)
        i = 0;
    pkg.found = 1;
    snprintf(pkg.path, sizeof pkg.path, "%s", path);
    snprintf(pkg.image, sizeof pkg.image, "%s", s.images[i].name);
    snprintf(pkg.version, sizeof pkg.version, "%s", s.images[i].version);
    pkg.bytes = s.images[i].data_bytes;
    pkg.size = s.h.file_size;
    sip_close(&s);
}

struct walk { long long bytes; dev_t dev; };
static void walk(const char *dir, struct walk *w, int depth);

// Mount /dev/liveimg read-only at SRCMNT, once, and measure it.
static void
find_image(void)
{
    if (img.found || access(LIVEIMG, F_OK) != 0)
        return;
    mkdir("/mnt", 0755);
    mkdir(SRCMNT, 0755);
    if (mount(LIVEIMG, SRCMNT, "schfs", MS_RDONLY, NULL) != 0 && errno != EBUSY) {
        logmsg("mounting %s: %s", LIVEIMG, strerror(errno));
        return;
    }
    struct stat st;
    if (stat(SRCMNT "/bin", &st) != 0) {
        logmsg("%s is not a SchOS root", LIVEIMG);
        umount(SRCMNT);
        return;
    }
    struct walk w = { 0, 0 };
    if (stat(SRCMNT, &st) == 0)
        w.dev = st.st_dev;
    walk(SRCMNT, &w, 0);
    img.bytes = (uint64_t)w.bytes;
    img.found = 1;
    logmsg("installing from %s: %llu MB of files", LIVEIMG, (unsigned long long)(img.bytes >> 20));
}

// A standalone package on a mounted volume: a USB stick or a second disk
// someone copied a .sip onto. Only the top directory of each mount is read --
// a package is something a person put there, not something to search a disk
// for -- and the system's own mounts (/, the live image, /proc and the other
// kernel filesystems) are skipped. The first package with a SchOS image wins;
// --sip still names one explicitly.
static void
discover_package(void)
{
    FILE *m = fopen("/proc/mounts", "r");
    char line[512];
    if (!m)
        return;
    while (!pkg.found && fgets(line, sizeof line, m)) {
        char dev[128], dir[256], type[32];
        if (sscanf(line, "%127s %255s %31s", dev, dir, type) != 3)
            continue;
        if (!strcmp(dir, "/") || !strcmp(dir, SRCMNT) || dev[0] != '/' ||
            !strcmp(type, "proc") || !strcmp(type, "sysfs") || !strcmp(type, "devfs") ||
            !strcmp(type, "tmpfs") || !strcmp(type, "devtmpfs") || !strcmp(dev, LIVEIMG))
            continue;
        DIR *d = opendir(dir);
        if (!d)
            continue;
        struct dirent *e;
        while (!pkg.found && (e = readdir(d))) {
            size_t n = strlen(e->d_name);
            if (n < 5 || e->d_name[0] == '.' || strcasecmp(e->d_name + n - 4, ".sip"))
                continue;
            char path[512];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            find_package(path);
            if (pkg.found)
                logmsg("found installation package %s on %s", path, dev);
        }
        closedir(d);
    }
    fclose(m);
}

// The sources this medium has, and the default among them. A package named
// with --sip is the only one looked at: if it is missing, that is an error to
// report, not a reason to install some other package found on a disk.
static void
find_sources(const char *sipfile, int explicit_sip)
{
    find_image();
    if (!pkg.found)
        find_package(sipfile);
    if (!pkg.found && !explicit_sip)
        discover_package();
    src = img.found ? SRC_IMAGE : pkg.found ? SRC_PKG : SRC_LIVE;
}

static double
now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static int
wait_for(const char *path)
{
    for (int i = 0; i < 50; i++) {
        if (access(path, F_OK) == 0)
            return 0;
        usleep(100000);
    }
    return fail("%s did not appear after the partition table was reread", path);
}

// Directories made empty on the target instead of copied: what the running
// system keeps for itself. Only real directories -- /var/run is a link and
// must stay one.
static const char *const LIVE_DIRS[] = { "tmp", "var/tmp", "var/log", "run", "mnt", NULL };


static void
walk(const char *dir, struct walk *w, int depth)
{
    DIR *d = opendir(dir);
    if (!d || depth > 64) {
        if (d)
            closedir(d);
        return;
    }
    struct dirent *e;
    char p[4096];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(p, sizeof p, "%s/%s", strcmp(dir, "/") ? dir : "", e->d_name);
        struct stat st;
        if (lstat(p, &st) != 0)
            continue;
        if (S_ISREG(st.st_mode))
            w->bytes += st.st_size;
        else if (S_ISDIR(st.st_mode) && st.st_dev == w->dev) {
            int skip = 0;
            for (int i = 0; LIVE_DIRS[i]; i++)
                if (!strcmp(p + 1, LIVE_DIRS[i]))
                    skip = 1;
            if (!skip)
                walk(p, w, depth + 1);
        }
    }
    closedir(d);
}

static int
make_root(const char *dev)
{
    struct walk w = { 0, 0 };
    char *argv[48];
    int a = 0;
    argv[a++] = "mkschfs";
    argv[a++] = (char *)dev;
    argv[a++] = "--label";     argv[a++] = "schos";
    argv[a++] = "--random-seed";
    argv[a++] = "--progress";
    if (use_pkg) {
        // From the package: SchOS as it was built, verified blob by blob.
        argv[a++] = "--sip";   argv[a++] = pkg.path;
        argv[a++] = "--image"; argv[a++] = pkg.image;
        w.bytes = (long long)pkg.bytes;
    } else if (src == SRC_IMAGE) {
        // SchOS as built: everything on the volume, owners as they are.
        argv[a++] = "--sysroot";   argv[a++] = SRCMNT;
        argv[a++] = "--keep-owners";
        argv[a++] = "--one-file-system";
        w.bytes = (long long)img.bytes;
    } else {
        struct stat rs;
        if (stat("/", &rs) == 0)
            w.dev = rs.st_dev;
        progress(ST_COPY, 0, "looking at the running system");
        walk("/", &w, 0);
        argv[a++] = "--sysroot";   argv[a++] = "/";
        argv[a++] = "--keep-owners";
        argv[a++] = "--one-file-system";
        // The package rides in the live image only; the installed system has
        // no use for a second copy of itself.
        argv[a++] = "--exclude";
        argv[a++] = "usr/lib/schinst/schos.sip";
    }
    if (w.bytes <= 0)
        w.bytes = 1;
    logmsg("%lld bytes to copy", w.bytes);
    for (int i = 0; src == SRC_LIVE && LIVE_DIRS[i]; i++) {
        char p[64];
        snprintf(p, sizeof p, "/%s", LIVE_DIRS[i]);
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            argv[a++] = "--exclude";
            argv[a++] = (char *)LIVE_DIRS[i];
        }
    }
    argv[a] = NULL;
    logmsg("run: mkschfs %s", dev);

    int pfd[2];
    if (pipe(pfd) != 0)
        return fail("pipe: %s", strerror(errno));
    pid_t pid = fork();
    if (pid < 0)
        return fail("fork: %s", strerror(errno));
    if (pid == 0) {
        int fd = open(LOG, O_WRONLY | O_APPEND | O_CREAT, 0600);
        dup2(pfd[1], 1);
        if (fd >= 0)
            dup2(fd, 2);
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    FILE *f = fdopen(pfd[0], "r");
    char line[512];
    int last = -1;
    double t0 = now_s(), shown = 0;
    while (f && fgets(line, sizeof line, f)) {
        long long done;
        if (sscanf(line, "progress %lld", &done) == 1) {
            int pct = (int)(done * 100 / w.bytes);
            if (pct > 99)
                pct = 99;
            double t = now_s();
            if (pct != last || t - shown > 0.5) {
                // How much, how fast, and how long is left.
                char detail[128];
                double el = t - t0, rate = el > 0.2 ? done / el : 0;
                int left = rate > 0 ? (int)((w.bytes - done) / rate) : -1;
                snprintf(detail, sizeof detail, "%lld of %lld MB", done >> 20, w.bytes >> 20);
                if (rate > 0)
                    snprintf(detail + strlen(detail), sizeof detail - strlen(detail),
                             "  \xC2\xB7  %.1f MB/s  \xC2\xB7  about %d s left",
                             rate / 1048576, left < 1 ? 1 : left);
                progress(ST_COPY, pct, detail);
                last = pct;
                shown = t;
            }
        } else
            logmsg("mkschfs: %s", strtok(line, "\n") ? line : "");
    }
    if (f)
        fclose(f);
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            break;
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return fail("making the SchFS volume on %s failed (see %s)", dev, LOG);
    progress(ST_COPY, 100, NULL);
    return 0;
}

static void
salt(char *out)                           // "$6$" + 16 characters + "$"
{
    static const char abc[] =
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    unsigned char r[16];
    random_fill(r, sizeof r);
    strcpy(out, "$6$");
    for (int i = 0; i < 16; i++)
        out[3 + i] = abc[r[i] % 64];
    strcpy(out + 19, "$");
}

// Set USER's password in the target's /etc/shadow.
static int
set_password(const char *user, const char *pw)
{
    char s[24];
    salt(s);
    const char *h = crypt(pw, s);
    if (!h || h[0] != '$')
        return fail("cannot hash a password");
    static char buf[65536], out[65536 + 512];
    if (read_file(TARGET "/etc/shadow", buf, sizeof buf) < 0)
        return fail("cannot read the target's /etc/shadow");
    out[0] = 0;
    size_t ul = strlen(user);
    int found = 0;
    for (char *l = buf; *l; ) {
        char *nl = strchr(l, '\n');
        if (nl)
            *nl = 0;
        if (!strncmp(l, user, ul) && l[ul] == ':') {
            char *rest = strchr(l + ul + 1, ':');
            strcat(out, user);
            strcat(out, ":");
            strcat(out, h);
            strcat(out, rest ? rest : ":::::::");
            found = 1;
        } else
            strcat(out, l);
        strcat(out, "\n");
        if (!nl)
            break;
        l = nl + 1;
    }
    if (!found)
        return fail("%s is not in the target's /etc/shadow", user);
    return write_file(TARGET "/etc/shadow", out, 0640);
}

static int
configure(const struct settings *s)
{
    char buf[16384], out[16384 + 256];
    progress(ST_CONFIG, 0, NULL);

    // The directories left out of a copy of the running system, empty and
    // with their modes. The image and a package have them already.
    for (int i = 0; src == SRC_LIVE && LIVE_DIRS[i]; i++) {
        char from[64], to[128];
        snprintf(from, sizeof from, "/%s", LIVE_DIRS[i]);
        snprintf(to, sizeof to, TARGET "/%s", LIVE_DIRS[i]);
        struct stat st;
        if (lstat(from, &st) == 0 && S_ISDIR(st.st_mode)) {
            mkdirs(to, st.st_mode & 07777);
            chmod(to, st.st_mode & 07777);
            chown(to, st.st_uid, st.st_gid);
        }
    }
    snprintf(buf, sizeof buf, "%s\n", s->hostname);
    if (write_file(TARGET "/etc/hostname", buf, 0644))
        return -1;
    // 127.0.1.1 is the machine's own name, as Debian does it.
    if (read_file(TARGET "/etc/hosts", buf, sizeof buf) >= 0) {
        out[0] = 0;
        int done = 0;
        for (char *l = buf; *l; ) {
            char *nl = strchr(l, '\n');
            if (nl)
                *nl = 0;
            if (!strncmp(l, "127.0.1.1", 9)) {
                snprintf(out + strlen(out), sizeof out - strlen(out), "127.0.1.1\t%s\n", s->hostname);
                done = 1;
            } else
                snprintf(out + strlen(out), sizeof out - strlen(out), "%s\n", l);
            if (!nl)
                break;
            l = nl + 1;
        }
        if (!done)
            snprintf(out + strlen(out), sizeof out - strlen(out), "127.0.1.1\t%s\n", s->hostname);
        if (write_file(TARGET "/etc/hosts", out, 0644))
            return -1;
    }
    progress(ST_CONFIG, 20, NULL);

    if (s->keymap[0] && read_file(TARGET "/etc/vconsole.conf", buf, sizeof buf) >= 0) {
        out[0] = 0;
        int done = 0;
        for (char *l = buf; *l; ) {
            char *nl = strchr(l, '\n');
            if (nl)
                *nl = 0;
            if (!strncmp(l, "KEYMAP=", 7)) {
                snprintf(out + strlen(out), sizeof out - strlen(out), "KEYMAP=%s\n", s->keymap);
                done = 1;
            } else
                snprintf(out + strlen(out), sizeof out - strlen(out), "%s\n", l);
            if (!nl)
                break;
            l = nl + 1;
        }
        if (!done)
            snprintf(out + strlen(out), sizeof out - strlen(out), "KEYMAP=%s\n", s->keymap);
        if (write_file(TARGET "/etc/vconsole.conf", out, 0644))
            return -1;
    }
    progress(ST_CONFIG, 40, NULL);

    // The live system lets root in with no password; an installed one does not.
    if (set_password("root", s->rootpw))
        return -1;
    progress(ST_CONFIG, 60, NULL);

    if (s->user[0]) {
        // The user's own group first, by name: busybox adduser's attempt to
        // make one itself fails here, and the account was left with a group
        // id that names nothing.
        char *grp0[] = { "/usr/sbin/addgroup", (char *)s->user, NULL };
        if (run_in_target(grp0) != 0)
            return fail("adding the group %s failed (see %s)", s->user, LOG);
        char *add[] = { "/usr/sbin/adduser", "-D", "-G", (char *)s->user,
                        "-g", (char *)(s->fullname[0] ? s->fullname : s->user),
                        "-s", "/bin/zsh", (char *)s->user, NULL };
        if (access(TARGET "/bin/zsh", X_OK) != 0)
            add[7] = "/bin/sh";
        if (run_in_target(add) != 0)
            return fail("adding the user %s failed (see %s)", s->user, LOG);
        // wheel is who may become root (cmd/su).
        char *grp[] = { "/usr/sbin/addgroup", (char *)s->user, "wheel", NULL };
        if (run_in_target(grp) != 0)
            logmsg("could not add %s to wheel", s->user);
        if (s->userpw[0] && set_password(s->user, s->userpw))
            return -1;
    }
    // The log so far goes with the system it describes.
    copy_file(LOG, TARGET "/var/log/schinst.log");
    progress(ST_CONFIG, 100, NULL);
    return 0;
}

static int
mem_has(const char *path, const char *needle)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    static char buf[1 << 16];
    size_t nl = strlen(needle);
    ssize_t n;
    int found = 0;
    off_t pos = 0;
    while (!found && (n = pread(fd, buf, sizeof buf, pos)) > (ssize_t)nl) {
        if (memmem(buf, (size_t)n, needle, nl))
            found = 1;
        pos += n - (off_t)nl;
    }
    close(fd);
    return found;
}

static char boot_note[256];

static int
install_boot(const char *espdev)
{
    progress(ST_BOOT, 0, NULL);
    mkdirs(ESPMNT, 0755);
    if (mount(espdev, ESPMNT, "vfat", 0, NULL) != 0)
        return fail("cannot mount the EFI system partition %s: %s", espdev, strerror(errno));
    int r = 0;
    mkdirs(ESPMNT "/EFI/BOOT", 0755);
    mkdirs(ESPMNT "/schos", 0755);
    if (copy_file(SCHINST_DIR "/kernel", ESPMNT "/schos/kernel"))
        r = -1;
    progress(ST_BOOT, 60, NULL);
    // The removable-media path is what firmware boots with no boot entry. If
    // another system's loader is there already (Windows puts its own there),
    // it is left alone and ours goes beside it.
    boot_note[0] = 0;
    const char *fallback = ESPMNT "/EFI/BOOT/BOOTX64.EFI";
    if (!r) {
        if (access(fallback, F_OK) != 0 || mem_has(fallback, "SchOS")) {
            r = copy_file(SCHINST_DIR "/BOOTX64.EFI", fallback);
        } else {
            mkdirs(ESPMNT "/EFI/SchOS", 0755);
            r = copy_file(SCHINST_DIR "/BOOTX64.EFI", ESPMNT "/EFI/SchOS/BOOTX64.EFI");
            snprintf(boot_note, sizeof boot_note,
                     "Another system's boot loader is the disk's default. SchOS's loader is "
                     "\\EFI\\SchOS\\BOOTX64.EFI: choose it in the firmware's boot menu, or add "
                     "a boot entry for it in the firmware setup.");
        }
    }
    if (!r && access(ESPMNT "/startup.nsh", F_OK) != 0 &&
        access(SCHINST_DIR "/startup.nsh", F_OK) == 0)
        copy_file(SCHINST_DIR "/startup.nsh", ESPMNT "/startup.nsh");
    sync();
    if (umount(ESPMNT) != 0 && !r)
        r = fail("cannot unmount the EFI system partition: %s", strerror(errno));
    progress(ST_BOOT, 100, NULL);
    return r;
}

// The plan: which disk, which entries, and what needs making.
struct plan {
    struct disk *d;
    int root_ent;          // the SchFS partition
    int esp_ent;
    int format_esp;        // the ESP is new
    int write_table;       // the table changed
    int whole;             // the whole disk, erased
    int swap_ent;          // a new swap partition, or -1
};

// How big a swap partition to make: the machine's memory, rounded up to a
// whole gigabyte -- what hibernating needs at most, and Linux's own advice for
// a machine that hibernates. None when that would leave the system less than
// three times as much room as the swap takes, or less than 8 GB: on a disk that
// small the space is worth more as space. 0 for none.
static uint64_t
swap_mb_for(uint64_t avail_mb)
{
    struct sysinfo si;
    if (sysinfo(&si) != 0)
        return 0;
    uint64_t ram_mb = (uint64_t)si.totalram * si.mem_unit >> 20;
    uint64_t want = (ram_mb + 1023) / 1024 * 1024;
    if (!want || avail_mb < want * 4 || avail_mb - want < 8192)
        return 0;
    return want;
}

static int
check_sources(void)
{
    if (access(SCHINST_DIR "/kernel", R_OK) != 0 || access(SCHINST_DIR "/BOOTX64.EFI", R_OK) != 0)
        return fail("this system has no disk kernel and loader in " SCHINST_DIR
                    " -- it was not built as an installation image (make iso builds one)");
    return 0;
}

static int
install(struct plan *p, const struct settings *s)
{
    struct disk *d = p->d;
    char rootdev[64], espdev[64];
    if (check_sources())
        return -1;
    if (is_mounted_prefix(d->name))
        return fail("a partition on /dev/%s is mounted; unmount it first", d->name);

    progress(ST_DISK, 0, NULL);
    if (p->write_table) {
        if (gpt_write(d))
            return -1;
    } else {
        // Reread anyway, so nothing the kernel cached about these partitions
        // at boot outlives the formatting.
        int fd = devopen(d->name, O_RDONLY);
        if (fd >= 0) {
            ioctl(fd, BLKRRPART, 0);
            close(fd);
        }
    }
    partdev(rootdev, sizeof rootdev, d, p->root_ent);
    partdev(espdev, sizeof espdev, d, p->esp_ent);
    if (wait_for(rootdev) || wait_for(espdev))
        return -1;

    progress(ST_DISK, 100, NULL);
    if (!p->format_esp)
        progress(ST_ESP, -1, "the existing one is kept");
    else {
        progress(ST_ESP, 30, NULL);
        struct gpt_ent *g = &d->e[p->esp_ent];
        char kb[32];
        snprintf(kb, sizeof kb, "%llu", (unsigned long long)((g->last - g->first + 1) * d->ss / 1024));
        char *mk[] = { "mkfs.vfat", "-F", "32", "-n", "SCHOS-EFI", espdev, kb, NULL };
        if (run(mk, NULL) != 0)
            return fail("formatting the EFI system partition failed (see %s)", LOG);
        progress(ST_ESP, 100, NULL);
    }

    // The swap partition: Linux's format, so swapon takes it at boot
    // (/etc/swapon-all) and hibernation has somewhere to write.
    if (p->swap_ent >= 0) {
        char swapdev[64];
        partdev(swapdev, sizeof swapdev, d, p->swap_ent);
        if (wait_for(swapdev) == 0) {
            char *mk[] = { "mkswap", "-L", "schos-swap", swapdev, NULL };
            if (run(mk, NULL) != 0)
                logmsg("mkswap on %s failed; this system will not hibernate", swapdev);
        }
    }

    if (make_root(rootdev))
        return -1;

    mkdirs(TARGET, 0755);
    if (mount(rootdev, TARGET, "schfs", 0, NULL) != 0)
        return fail("cannot mount the new volume %s: %s", rootdev, strerror(errno));
    int r = configure(s);
    sync();
    if (umount(TARGET) != 0 && !r)
        r = fail("cannot unmount the new volume: %s", strerror(errno));
    if (r)
        return r;
    return install_boot(espdev);
}

// Plans. Each takes the disk as the screens left it and says what to do.

static int
plan_whole(struct plan *p, struct disk *d)
{
    uint64_t a = align_mb(d);
    gpt_new(d);
    uint64_t esp0 = a, esp1 = esp0 + ESP_MB * a - 1;
    uint64_t r0 = esp1 + 1, r1 = last_usable(d) / a * a - 1;
    if (r1 <= r0 || mb(d, r1 - r0 + 1) < MIN_ROOT_MB)
        return fail("/dev/%s is too small: SchOS needs %d MB", d->name, ESP_MB + MIN_ROOT_MB);
    p->d = d;
    p->esp_ent = add_ent(d, ESP_TYPE, esp0, esp1, "EFI system partition");
    // Swap at the end of the disk, the system between it and the ESP.
    p->swap_ent = -1;
    uint64_t sw = swap_mb_for(mb(d, r1 - r0 + 1));
    if (sw) {
        uint64_t s0 = r1 + 1 - sw * a;
        p->swap_ent = add_ent(d, SWAP_TYPE, s0, r1, "SchOS swap");
        r1 = s0 - 1;
    }
    p->root_ent = add_ent(d, SCHFS_TYPE, r0, r1, "SchOS");
    p->format_esp = 1;
    p->write_table = 1;
    p->whole = 1;
    build_rows(d);
    return 0;
}

// Install into free space: an ESP first if the disk has none.
static int
plan_free(struct plan *p, struct disk *d, const struct row *r)
{
    p->whole = 0;
    uint64_t a = align_mb(d), lo = r->first, hi = (r->last + 1) / a * a - 1;
    if (!d->gpt)
        gpt_new(d);
    p->d = d;
    p->format_esp = 0;
    p->esp_ent = disk_has_esp(d);
    if (p->esp_ent < 0) {
        uint64_t e1 = lo + ESP_MB * a - 1;
        if (e1 >= hi)
            return fail("the free space is too small");
        p->esp_ent = add_ent(d, ESP_TYPE, lo, e1, "EFI system partition");
        p->format_esp = 1;
        lo = e1 + 1;
    }
    if (hi <= lo || mb(d, hi - lo + 1) < MIN_ROOT_MB)
        return fail("the free space is too small: SchOS needs %d MB", MIN_ROOT_MB);
    p->swap_ent = -1;
    uint64_t sw = swap_mb_for(mb(d, hi - lo + 1));
    if (sw) {
        uint64_t s0 = hi + 1 - sw * a;
        p->swap_ent = add_ent(d, SWAP_TYPE, s0, hi, "SchOS swap");
        hi = s0 - 1;
    }
    p->root_ent = add_ent(d, SCHFS_TYPE, lo, hi, "SchOS");
    if (p->root_ent < 0 || p->esp_ent < 0)
        return fail("the partition table is full");
    p->write_table = 1;
    build_rows(d);
    return 0;
}

// Install over an existing partition, which becomes SchFS.
static int
plan_part(struct plan *p, struct disk *d, int ent)
{
    p->whole = 0;
    if (type_kind(d->e[ent].type) == K_ESP)
        return fail("SchOS cannot be installed on the EFI system partition");
    if (mb(d, d->e[ent].last - d->e[ent].first + 1) < MIN_ROOT_MB)
        return fail("that partition is too small: SchOS needs %d MB", MIN_ROOT_MB);
    p->d = d;
    p->root_ent = ent;
    p->swap_ent = -1;              // the disk's own partitions are left as they are
    p->esp_ent = disk_has_esp(d);
    p->format_esp = 0;
    if (p->esp_ent < 0)
        return fail("/dev/%s has no EFI system partition. Delete a partition to make room "
                    "for one, or install into unpartitioned space", d->name);
    p->write_table = type_kind(d->e[ent].type) != K_SCHFS;
    guid_parse(d->e[ent].type, SCHFS_TYPE);
    if (!d->e[ent].name[0])
        snprintf(d->e[ent].name, sizeof d->e[ent].name, "SchOS");
    return 0;
}

/* ======================================================================
 * The screens
 * ====================================================================== */

// The look: Icyus, the design system, in the console's sixteen colours (its
// "Icyus Dark" terminal theme, kernel/dev/vt.c). The ground is the console's
// own deep blue-black; panels, the header and the key bar are Icyus's slate
// surface (ANSI black); the one accent is ice (cyan), on the selected line,
// a panel's title and a progress bar, with dark text cut into it. Every page
// has F1 for help, and the keys are named on the bar at the bottom.
//
// Only CP437 glyphs (box drawing, √ ► · ░ ▲ ▼ •): the console's bitmap font
// draws CP437, and anything else would come out as '?'.

#define C_BACK   "\033[0;37;49m"      // backdrop: the console's ground
#define C_HEAD   "\033[0;97;40m"      // header and key bar: the surface
#define C_KEY    "\033[0;96;40m"      // a key's name on the key bar, in ice
#define C_PANEL  "\033[0;97;40m"
#define C_EMPH   "\033[0;96;40m"      // emphasis inside a panel
#define C_DIM    "\033[0;37;40m"      // secondary text inside a panel
#define C_TITLE  "\033[0;30;46m"      // a panel's title, in its border
#define C_SEL    "\033[0;30;46m"      // the selected line: ice, dark text
#define C_FIELD  "\033[0;97;49m"      // a field: a well, below the panel
#define C_FOCUS  "\033[0;30;106m"     // the field being typed in
#define C_SHADOW "\033[0;39;49m"      // no drop shadow on a dark ground
#define C_OK     "\033[0;92;40m"      // √
#define C_WARN   "\033[0;91;40m"      // red text inside a panel
#define C_ERRP   "\033[0;97;41m"      // an error panel
#define C_ERRT   "\033[0;30;101m"     // its title
#define C_FILL   "\033[0;30;46m"      // a progress bar's done part

// Disk map segments.
#define C_M_ESP   "\033[0;30;45m"
#define C_M_SCHFS "\033[0;30;46m"
#define C_M_OTHER "\033[0;30;43m"
#define C_M_FREE  "\033[0;37;49m"
#define C_M_NEW   "\033[0;30;42m"

#define G_TICK  "\xE2\x88\x9A"       // √
#define G_ARROW "\xE2\x96\xBA"       // ►
#define G_DOT   "\xC2\xB7"           // ·
#define G_BULL  "\xE2\x80\xA2"       // •
#define G_SHADE "\xE2\x96\x91"       // ░
#define G_UP    "\xE2\x96\xB2"       // ▲
#define G_DOWN  "\xE2\x96\xBC"       // ▼

enum { K_ENTER = 1000, K_ESC, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_PGUP, K_PGDN,
       K_HOME, K_END, K_F1, K_F3, K_F8, K_BS, K_TAB };

static int W = 80, H = 25;
static struct termios saved_tio;
static int tui_on;

struct rect { int r, c, h, w; };

static void
at(int r, int c)
{
    printf("\033[%d;%dH", r + 1, c + 1);
}

static void
tui_end(void)
{
    if (!tui_on)
        return;
    tcsetattr(0, TCSANOW, &saved_tio);
    printf("\033[0m\033[2J\033[H\033[?25h");
    fflush(stdout);
    tui_on = 0;
}

static void
tui_begin(void)
{
    static char obuf[1 << 16];
    setvbuf(stdout, obuf, _IOFBF, sizeof obuf);
    if (tcgetattr(0, &saved_tio) == 0) {
        struct termios t = saved_tio;
        t.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        t.c_iflag &= ~(IXON | ICRNL | INLCR);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &t);
    }
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 60 && ws.ws_row >= 20) {
        W = ws.ws_col;
        H = ws.ws_row;
    } else {
        W = 80;
        H = 24;
    }
    tui_on = 1;
    atexit(tui_end);
    printf("\033[?25l");
}

static int
getkey(void)
{
    unsigned char c;
    fflush(stdout);
    for (;;) {
        ssize_t r = read(0, &c, 1);
        if (r == 1)
            break;
        if (r < 0 && errno == EINTR)
            continue;
        return K_F3;                        // the terminal went away
    }
    if (c == '\r' || c == '\n')
        return K_ENTER;
    if (c == 127 || c == 8)
        return K_BS;
    if (c == '\t')
        return K_TAB;
    if (c != 27)
        return c;
    char s[16];
    int n = 0;
    while (n < 15) {
        struct pollfd p = { 0, POLLIN, 0 };
        if (poll(&p, 1, n ? 50 : 150) <= 0 || read(0, s + n, 1) != 1)
            break;
        n++;
        char l = s[n - 1];
        if (s[0] == 'O' && n == 2)
            break;
        if (s[0] == '[' && n >= 2 && (l == '~' || (l >= 'A' && l <= 'Z' && !(n == 2 && s[1] == '['))
                                      || (l >= 'a' && l <= 'z')))
            break;
        if (s[0] != '[' && s[0] != 'O')
            break;
    }
    s[n] = 0;
    static const struct { const char *s; int k; } map[] = {
        { "[A", K_UP }, { "OA", K_UP }, { "[B", K_DOWN }, { "OB", K_DOWN },
        { "[C", K_RIGHT }, { "OC", K_RIGHT }, { "[D", K_LEFT }, { "OD", K_LEFT },
        { "[5~", K_PGUP }, { "[6~", K_PGDN }, { "[H", K_HOME }, { "[1~", K_HOME },
        { "OH", K_HOME }, { "[F", K_END }, { "[4~", K_END }, { "OF", K_END },
        { "[[A", K_F1 }, { "OP", K_F1 }, { "[11~", K_F1 },
        { "[[C", K_F3 }, { "OR", K_F3 }, { "[13~", K_F3 }, { "[19~", K_F8 },
    };
    if (n == 0)
        return K_ESC;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(s, map[i].s))
            return map[i].k;
    return 0;
}

static void
fill(int r, int c, int h, int w, const char *col)
{
    if (w <= 0)
        return;
    for (int i = 0; i < h; i++) {
        at(r + i, c);
        fputs(col, stdout);
        printf("%*s", w, "");
    }
}

// Text at (r, c), clipped to `maxw` columns; characters count once however
// many bytes they take.
static void
putn(int r, int c, int maxw, const char *col, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    at(r, c);
    fputs(col, stdout);
    int cols = 0;
    for (const unsigned char *p = (const unsigned char *)buf; *p; p++) {
        if ((*p & 0xC0) != 0x80) {
            if (cols >= maxw || c + cols >= W)
                break;
            cols++;
        }
        putchar(*p);
    }
}

static int
textlen(const char *s)
{
    int n = 0;
    for (; *s; s++)
        n += (*s & 0xC0) != 0x80;
    return n;
}

// Wrapped text in a column; at most `maxrows` rows. Returns the rows used.
static int
para(int r, int c, int w, int maxrows, const char *col, const char *text)
{
    int rows = 0;
    const char *p = text;
    while (*p) {
        const char *e = p, *brk = NULL;
        int cols = 0;
        while (*e && *e != '\n' && cols < w) {
            if (*e == ' ')
                brk = e;
            if ((*e & 0xC0) != 0x80)
                cols++;
            e++;
        }
        if (*e && *e != '\n' && brk)
            e = brk;
        if (rows < maxrows)
            putn(r + rows, c, w, col, "%.*s", (int)(e - p), p);
        rows++;
        p = e;
        if (*p == ' ' || *p == '\n')
            p++;
    }
    return rows;
}

static int
para_rows(int w, const char *text)
{
    int rows = 0;
    const char *p = text;
    while (*p) {
        const char *e = p, *brk = NULL;
        int cols = 0;
        while (*e && *e != '\n' && cols < w) {
            if (*e == ' ') brk = e;
            if ((*e & 0xC0) != 0x80) cols++;
            e++;
        }
        if (*e && *e != '\n' && brk) e = brk;
        rows++;
        p = e;
        if (*p == ' ' || *p == '\n') p++;
    }
    return rows;
}

// A panel: a single-line frame, its title in the top border, a shadow.
static void
panel_box(int r, int c, int h, int w, const char *col, const char *title, const char *tcol)
{
    for (int i = 0; i < h; i++) {
        at(r + i, c);
        fputs(col, stdout);
        for (int j = 0; j < w; j++) {
            const char *ch = " ";
            if (i == 0)
                ch = j == 0 ? "\xE2\x94\x8C" : j == w - 1 ? "\xE2\x94\x90" : "\xE2\x94\x80";
            else if (i == h - 1)
                ch = j == 0 ? "\xE2\x94\x94" : j == w - 1 ? "\xE2\x94\x98" : "\xE2\x94\x80";
            else if (j == 0 || j == w - 1)
                ch = "\xE2\x94\x82";
            fputs(ch, stdout);
        }
    }
    if (title && *title)
        putn(r, c + 2, w - 4, tcol, " %s ", title);
    // The shadow: two columns to the right, one row below.
    if (c + w + 2 <= W)
        fill(r + 1, c + w, h, 2, C_SHADOW);
    if (r + h < H - 1)
        fill(r + h, c + 2, 1, w, C_SHADOW);
}

/* --- the frame -------------------------------------------------------- */

enum { P_WELCOME, P_LICENSE, P_KEYMAP, P_SOURCE, P_DISK, P_NAMES, P_USER,
       P_SUMMARY, P_INSTALL, P_FINISH, NPAGES };
static const char *const PAGE_NAMES[NPAGES] = {
    "Welcome", "Licence", "Keyboard", "Source", "Disk", "Computer name",
    "Your account", "Summary", "Installing", "Finished",
};
static int cur_page = -1;              // -1: no step list (the live welcome)
static const char *header_title = "SchOS Setup";

static int
page_used(int p)
{
    return p != P_SOURCE || img.found + pkg.found >= 1;
}

// The key bar: "ENTER=Install|ESC=Back".
static void
keybar(const char *keys)
{
    fill(H - 1, 0, 1, W, C_HEAD);
    int c = 1;
    const char *p = keys ? keys : "";
    while (*p && c < W - 2) {
        const char *bar = strchr(p, '|'), *end = bar ? bar : p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq) {
            putn(H - 1, c, W - c - 1, C_KEY, " %.*s", (int)(eq - p), p);
            c += 1 + (int)(eq - p);
            putn(H - 1, c, W - c - 1, C_HEAD, " %.*s ", (int)(end - eq - 1), eq + 1);
            c += 2 + (int)(end - eq - 1);
        }
        p = bar ? bar + 1 : end;
    }
}

static int sidebar_w(void) { return cur_page >= 0 && W >= 76 ? 21 : 0; }

// Backdrop, header, step list, key bar, and the page's panel. Returns the
// inside of the panel, padded.
static struct rect
screen(const char *title, const char *keys)
{
    printf("\033[0m");
    fill(1, 0, H - 2, W, C_BACK);
    fill(0, 0, 1, W, C_HEAD);
    putn(0, 1, W / 2, C_HEAD, " %s", header_title);
    if (cur_page >= 0) {
        int n = 0, k = 0;
        for (int p = 0; p < NPAGES; p++)
            if (page_used(p)) {
                n++;
                if (p <= cur_page)
                    k++;
            }
        char right[96];
        snprintf(right, sizeof right, "Step %d of %d  " G_DOT "  %s ", k, n, PAGE_NAMES[cur_page]);
        putn(0, W - textlen(right) - 1, W / 2, C_HEAD, "%s", right);
    }
    keybar(keys);

    // The panels in a frame of at most 112 by 36, centred: the header and the
    // key bar span the screen, but a page stretched over a 1080p console's
    // 170-odd columns is mostly empty grey, and a line of help text that long
    // is hard to read.
    int fw = W - 4 < 112 ? W - 4 : 112, fh = H - 4 < 36 ? H - 4 : 36;
    int fx = (W - fw) / 2, top = 2 + (H - 4 - fh) / 2, h = fh;
    int sw = sidebar_w();
    if (sw) {
        panel_box(top, fx, h, sw, C_PANEL, "Setup", C_TITLE);
        int row = top + 2;
        for (int p = 0; p < NPAGES && row < top + h - 1; p++) {
            if (!page_used(p))
                continue;
            if (p < cur_page)
                putn(row, fx + 2, sw - 4, C_OK, G_TICK " %s", PAGE_NAMES[p]);
            else if (p == cur_page)
                putn(row, fx + 2, sw - 4, C_EMPH, G_ARROW " %s", PAGE_NAMES[p]);
            else
                putn(row, fx + 2, sw - 4, C_DIM, "  %s", PAGE_NAMES[p]);
            row++;
        }
    }
    int c = sw ? fx + sw + 3 : fx + 1, w = fx + fw - c;
    panel_box(top, c, h, w, C_PANEL, title, C_TITLE);
    return (struct rect){ top + 2, c + 3, h - 4, w - 6 };
}

// A box over whatever is on the screen; waits for one of `keys`.
static int
dialog(const char *col, const char *tcol, const char *title, const char *text,
       const char *keybar_text, const int *keys)
{
    int w = W - 12 > 66 ? 66 : W - 12, iw = w - 6;
    int rows = para_rows(iw, text);
    int h = rows + 4, r = (H - h) / 2, c = (W - w) / 2;
    panel_box(r, c, h, w, col, title, tcol);
    para(r + 2, c + 3, iw, rows, col, text);
    keybar(keybar_text ? keybar_text : "ENTER=Continue");
    for (;;) {
        int k = getkey();
        if (!keys)
            return K_ENTER;
        for (int i = 0; keys[i]; i++)
            if (k == keys[i] || (k < 256 && keys[i] < 256 && tolower(k) == tolower(keys[i])))
                return keys[i];
    }
}

static void
error_box(const char *text)
{
    static const int k[] = { K_ENTER, K_ESC, 0 };
    dialog(C_ERRP, C_ERRT, "Setup cannot do that", text, "ENTER=Continue", k);
}

static int
confirm_quit(void)
{
    static const int k[] = { K_F3, K_ENTER, K_ESC, 0 };
    int r = dialog(C_PANEL, C_TITLE, "Quit Setup?",
        "SchOS is not installed yet. If you quit Setup now, nothing more is done to "
        "this computer; you can run Setup again later with `schinst`.\n\n"
        "  " G_BULL " To go on with Setup, press ENTER.\n"
        "  " G_BULL " To quit, press F3.",
        "ENTER=Go on|F3=Quit", k);
    return r == K_F3;
}

static const char *const HELP[NPAGES] = {
    [P_WELCOME] = "Setup installs SchOS on a disk of this computer and makes the computer start "
                  "it. Nothing is written until the Summary page, where you see everything that "
                  "will happen and press ENTER.\n\nESC goes back a page, F3 quits.",
    [P_LICENSE] = "SchOS is free software under the GNU GPL, version 2 or later. You may use, "
                  "study, share and change it; if you give copies to others, you give them the "
                  "same freedoms. The third-party licences are in /usr/share/licenses.",
    [P_KEYMAP]  = "The layout of the keys on your keyboard. It applies at once, so the names "
                  "and passwords you type next come out as you expect, and it becomes the "
                  "installed system's layout. `loadkeys` changes it later.",
    [P_SOURCE]  = "The installation package is SchOS exactly as it was built, and every file "
                  "in it is checked against its SHA-256 as it is installed: choose it.\n\n"
                  "\"This running system\" copies the live system as it is at this moment, "
                  "with whatever you changed or installed in this session.",
    [P_DISK]    = "Select a disk to give SchOS all of it, unpartitioned space to install beside "
                  "what is there, or a partition to replace.\n\nSchOS needs a GPT disk with an "
                  "EFI system partition (Setup makes one where there is none) and 1.3 GB.\n\n"
                  "C makes a partition in unpartitioned space and D deletes one. Both write "
                  "the partition table at once.",
    [P_NAMES]   = "The computer's name is how it shows itself on a network and in your shell "
                  "prompt. root is the administrator; its password guards the whole system, "
                  "so make it one you do not use anywhere else.",
    [P_USER]    = "Day to day, use an account of your own rather than root. It can become root "
                  "with `su` and root's password. Leave the user name empty to make no account.",
    [P_SUMMARY] = "Nothing has been written yet. ENTER begins; from then on the selected disk "
                  "or partition is changed. ESC goes back to change anything.",
    [P_INSTALL] = "", [P_FINISH] = "",
};

static void
help(int page)
{
    if (page < 0 || !HELP[page] || !*HELP[page])
        return;
    static const int k[] = { K_ENTER, K_ESC, K_F1, 0 };
    dialog(C_PANEL, C_TITLE, "Help", HELP[page], "ENTER=Close", k);
}

// A line-editing field. Returns the key that left it.
static int
field(int r, int c, int w, char *buf, size_t cap, int secret)
{
    printf("\033[?25h");
    for (;;) {
        size_t n = strlen(buf);
        size_t from = n + 1 > (size_t)w ? n + 1 - (size_t)w : 0;
        at(r, c);
        fputs(C_FOCUS, stdout);
        int col = 0;
        for (size_t i = from; i < n; i++, col++)
            putchar(secret ? '*' : buf[i]);
        for (int j = col; j < w; j++)
            putchar(' ');
        at(r, c + col);
        int k = getkey();
        if (k == K_BS) {
            if (n)
                buf[n - 1] = 0;
        } else if (k >= 32 && k < 127) {
            if (n + 1 < cap) {
                buf[n] = (char)k;
                buf[n + 1] = 0;
            }
        } else if (k == K_ENTER || k == K_ESC || k == K_TAB || k == K_UP || k == K_DOWN ||
                   k == K_F3 || k == K_F1) {
            printf("\033[?25l");
            return k;
        }
    }
}

struct fdef { const char *label; char *buf; size_t cap; int secret; const char *hint; };

// Labels on the left, fields on the right, a hint under each. ENTER on the
// last field submits. 1 submitted, 0 back, -1 quit.
static int
form(int page, const char *title, const char *intro, struct fdef *f, int n)
{
    int cur = 0;
    for (;;) {
        struct rect R = screen(title, "ENTER=Next|TAB=Next field|ESC=Back|F1=Help|F3=Quit");
        int r = R.r + para(R.r, R.c, R.w, R.h, C_PANEL, intro) + 1;
        int lw = 0;
        for (int i = 0; i < n; i++)
            if ((int)strlen(f[i].label) > lw)
                lw = (int)strlen(f[i].label);
        int fw = R.w - lw - 2 > 34 ? 34 : R.w - lw - 2;
        int fr[8];
        for (int i = 0; i < n; i++) {
            fr[i] = r;
            putn(r, R.c, lw + 1, i == cur ? C_EMPH : C_PANEL, "%s", f[i].label);
            at(r, R.c + lw + 2);
            fputs(C_FIELD, stdout);
            printf("%*s", fw, "");
            size_t len = strlen(f[i].buf);
            at(r, R.c + lw + 2);
            for (size_t j = len > (size_t)fw - 1 ? len - (size_t)fw + 1 : 0; j < len; j++)
                putchar(f[i].secret ? '*' : f[i].buf[j]);
            r++;
            if (f[i].hint) {
                putn(r, R.c + lw + 2, R.w - lw - 2, C_DIM, "%s", f[i].hint);
                r++;
            }
            r++;
        }
        int k = field(fr[cur], R.c + lw + 2, fw, f[cur].buf, f[cur].cap, f[cur].secret);
        if (k == K_F3) {
            if (confirm_quit())
                return -1;
        } else if (k == K_F1)
            help(page);
        else if (k == K_ESC)
            return 0;
        else if (k == K_UP)
            cur = cur ? cur - 1 : n - 1;
        else if (k == K_TAB || k == K_DOWN)
            cur = (cur + 1) % n;
        else if (k == K_ENTER) {
            if (cur == n - 1)
                return 1;
            cur++;
        }
    }
}

// A list in the page's panel, each item with an optional description under
// it. Returns the index, -1 back, -2 quit.
static int
menu(int page, const char *title, const char *intro, const char *const *items,
     const char *const *descs, int n, int sel, const char *keys, int allow_back)
{
    for (;;) {
        struct rect R = screen(title, keys);
        int r = R.r;
        if (intro)
            r += para(r, R.c, R.w, R.h, C_PANEL, intro) + 1;
        int per = descs ? 3 : 1, vis = (R.r + R.h - r) / per;
        if (vis < 1)
            vis = 1;
        int top = sel >= vis ? sel - vis + 1 : 0;
        for (int i = top; i < n && i - top < vis; i++) {
            int y = r + (i - top) * per;
            const char *col = i == sel ? C_SEL : C_PANEL;
            fill(y, R.c, 1, R.w, col);
            putn(y, R.c + 1, R.w - 2, col, "%s %s", i == sel ? G_ARROW : " ", items[i]);
            if (descs && descs[i])
                putn(y + 1, R.c + 3, R.w - 4, C_DIM, "%s", descs[i]);
        }
        if (top > 0)
            putn(r, R.c + R.w - 1, 1, C_DIM, G_UP);
        if (top + vis < n)
            putn(r + (vis - 1) * per, R.c + R.w - 1, 1, C_DIM, G_DOWN);
        int k = getkey();
        if (k == K_UP && sel > 0)
            sel--;
        else if (k == K_DOWN && sel < n - 1)
            sel++;
        else if (k == K_HOME)
            sel = 0;
        else if (k == K_END)
            sel = n - 1;
        else if (k == K_ENTER)
            return sel;
        else if (k == K_F1)
            help(page);
        else if (k == K_ESC && allow_back)
            return -1;
        else if (k == K_F3 && confirm_quit())
            return -2;
    }
}

/* --- facts about the machine ------------------------------------------ */

static long
mem_mb(void)
{
    char buf[4096];
    if (read_file("/proc/meminfo", buf, sizeof buf) < 0)
        return 0;
    char *p = strstr(buf, "MemTotal:");
    return p ? strtol(p + 9, NULL, 10) / 1024 : 0;
}

static void
disks_line(char *out, size_t cap)
{
    scan_disks();
    out[0] = 0;
    if (!ndisks) {
        snprintf(out, cap, "no disk Setup can install on");
        return;
    }
    for (int i = 0; i < ndisks && strlen(out) + 40 < cap; i++)
        snprintf(out + strlen(out), cap - strlen(out), "%s%s, %llu MB", i ? "; " : "",
                 disks[i].name, (unsigned long long)mb(&disks[i], disks[i].nsec));
}

/* --- the pages -------------------------------------------------------- */

static int
page_welcome(void)
{
    char disks_s[256], text[1024];
    disks_line(disks_s, sizeof disks_s);
    for (;;) {
        struct rect R = screen("Welcome", "ENTER=Continue|F1=Help|F3=Quit");
        int r = R.r;
        putn(r, R.c, R.w, C_EMPH, "Welcome to SchOS Setup.");
        r += 2;
        r += para(r, R.c, R.w, R.h, C_PANEL,
                  "Setup puts SchOS on this computer's disk and makes the computer start it. "
                  "It takes a few minutes, and asks everything it needs before it changes "
                  "anything: nothing is written until you have seen a summary and said yes.") + 1;
        snprintf(text, sizeof text, "Memory      %ld MB", mem_mb());
        putn(r++, R.c + 2, R.w - 2, C_DIM, "%s", text);
        snprintf(text, sizeof text, "Disks       %s", disks_s);
        r += para(r, R.c + 2, R.w - 2, 3, C_DIM, text);
        if (src == SRC_IMAGE) {
            snprintf(text, sizeof text, "Installs    SchOS as built, %llu MB",
                     (unsigned long long)(img.bytes >> 20));
            putn(r++, R.c + 2, R.w - 2, C_DIM, "%s", text);
        } else if (src == SRC_PKG) {
            snprintf(text, sizeof text, "Installs    %s %s, %llu MB", pkg.image, pkg.version,
                     (unsigned long long)(pkg.bytes >> 20));
            putn(r++, R.c + 2, R.w - 2, C_DIM, "%s", text);
        }
        r++;
        putn(r++, R.c, R.w, C_PANEL, G_BULL " To set up SchOS now, press ENTER.");
        putn(r++, R.c, R.w, C_PANEL, G_BULL " To quit Setup without installing, press F3.");
        int k;
        while ((k = getkey()) != K_ENTER && k != K_F3 && k != K_F1)
            ;
        if (k == K_ENTER)
            return 1;
        if (k == K_F1)
            help(P_WELCOME);
        else if (confirm_quit())
            return -1;
    }
}

static int
page_license(void)
{
    static char buf[1 << 17];
    if (read_file("/usr/share/licenses/schos/LICENSE", buf, sizeof buf) < 0)
        snprintf(buf, sizeof buf, "SchOS is free software, distributed under the GNU General "
                 "Public License, version 2 or later. The licence is in /usr/share/licenses/schos.");
    static char *lines[4096];
    static char wrapped[1 << 18];
    int n = 0, top = 0, lastw = -1;
    for (;;) {
        struct rect R = screen("Licence agreement",
                               "F8=I agree|ESC=I do not agree|PGDN=Next page|F1=Help|F3=Quit");
        if (R.w != lastw) {                  // wrap once, to this width
            lastw = R.w;
            n = 0;
            char *o = wrapped;
            for (char *p = buf; *p && n < 4096; ) {
                char *e = p, *brk = NULL;
                int cols = 0;
                while (*e && *e != '\n' && cols < R.w - 2) {
                    if (*e == ' ') brk = e;
                    cols++;
                    e++;
                }
                if (*e && *e != '\n' && brk)
                    e = brk;
                lines[n++] = o;
                memcpy(o, p, (size_t)(e - p));
                o += e - p;
                *o++ = 0;
                p = e;
                if (*p == ' ' || *p == '\n')
                    p++;
            }
        }
        int vis = R.h - 2;
        putn(R.r, R.c, R.w, C_PANEL, "Read the licence; press F8 if you accept it.");
        for (int i = 0; i < vis && top + i < n; i++)
            putn(R.r + 2 + i, R.c, R.w - 2, C_DIM, "%s", lines[top + i]);
        // Where in it you are.
        int pct = n > vis ? top * 100 / (n - vis) : 100;
        putn(R.r, R.c + R.w - 5, 5, C_EMPH, "%3d%%", pct);
        if (top > 0)
            putn(R.r + 2, R.c + R.w - 1, 1, C_EMPH, G_UP);
        if (top + vis < n)
            putn(R.r + 1 + vis, R.c + R.w - 1, 1, C_EMPH, G_DOWN);
        int k = getkey();
        if (k == K_F8)
            return 1;
        if (k == K_ESC)
            return 0;
        if (k == K_F1)
            help(P_LICENSE);
        else if (k == K_F3 && confirm_quit())
            return -1;
        else if ((k == K_PGDN || k == ' ') && top + vis < n)
            top = top + vis - 1 < n - vis ? top + vis - 1 : n - vis;
        else if (k == K_PGUP)
            top = top > vis ? top - vis + 1 : 0;
        else if (k == K_DOWN && top + vis < n)
            top++;
        else if (k == K_UP && top)
            top--;
    }
}

static char keymap_names[16][16];
static char keymap_descs[16][96];
static int nkeymaps;

static void
load_keymaps(void)
{
    nkeymaps = 0;
    FILE *f = popen("loadkeys -l 2>/dev/null", "r");
    char line[160];
    while (f && nkeymaps < 16 && fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = 0;
        char *nl = strchr(tab + 1, '\n');
        if (nl)
            *nl = 0;
        snprintf(keymap_names[nkeymaps], 16, "%s", line);
        snprintf(keymap_descs[nkeymaps], 96, "%s", tab + 1);
        nkeymaps++;
    }
    if (f)
        pclose(f);
}

static int
page_keymap(struct settings *s)
{
    load_keymaps();
    if (!nkeymaps)
        return 1;
    const char *items[16];
    static char lines[16][128];
    int sel = 0;
    for (int i = 0; i < nkeymaps; i++) {
        snprintf(lines[i], sizeof lines[i], "%-4s %s", keymap_names[i], keymap_descs[i]);
        items[i] = lines[i];
        if (!strcmp(keymap_names[i], s->keymap))
            sel = i;
    }
    int r = menu(P_KEYMAP, "Keyboard layout",
                 "Choose your keyboard's layout. It applies at once, for what you type in "
                 "Setup, and becomes the installed system's.",
                 items, NULL, nkeymaps, sel, "ENTER=Select|ESC=Back|F1=Help|F3=Quit", 1);
    if (r < 0)
        return r == -1 ? 0 : -1;
    snprintf(s->keymap, sizeof s->keymap, "%s", keymap_names[r]);
    char *argv[] = { "loadkeys", s->keymap, NULL };
    run(argv, NULL);
    return 1;
}

static int
page_source(void)
{
    char dimg[160], dpkg[160], dlive[160];
    const char *items[3], *descs[3];
    int which[3], n = 0, sel = 0;
    snprintf(dimg, sizeof dimg, "%llu MB of files, exactly as they are on this medium",
             (unsigned long long)(img.bytes >> 20));
    snprintf(dpkg, sizeof dpkg, "%s %s: %llu MB of files in a %llu MB package, each one checked",
             pkg.image, pkg.version, (unsigned long long)(pkg.bytes >> 20),
             (unsigned long long)(pkg.size >> 20));
    snprintf(dlive, sizeof dlive, "The live system as it is now, with this session's changes");
    if (img.found) {
        items[n] = "SchOS, as on this medium   (recommended)"; descs[n] = dimg; which[n++] = SRC_IMAGE;
    }
    if (pkg.found) {
        items[n] = "The installation package"; descs[n] = dpkg; which[n++] = SRC_PKG;
    }
    items[n] = "This running system"; descs[n] = dlive; which[n++] = SRC_LIVE;
    for (int i = 0; i < n; i++)
        if (which[i] == src)
            sel = i;
    int r = menu(P_SOURCE, "Installation source", "What should Setup install?",
                 items, descs, n, sel, "ENTER=Select|ESC=Back|F1=Help|F3=Quit", 1);
    if (r < 0)
        return r == -1 ? 0 : -1;
    src = which[r];
    return 1;
}

static const char *
kind_name(int k)
{
    return k == K_ESP ? "EFI system" : k == K_SCHFS ? "SchFS" : k == K_FREE ? "Unpartitioned" : "Other";
}

// A disk, drawn as a bar: each partition and gap as wide as its share.
static void
disk_map(int r, int c, int w, const struct disk *d, int selrow)
{
    if (!d->gpt && d->mbr_parts) {
        fill(r, c, 1, w, C_M_OTHER);
        putn(r, c + 1, w - 2, C_M_OTHER, "MBR partitions");
        return;
    }
    int col = 0;
    for (int j = 0; j < d->nrows; j++) {
        const struct row *x = &d->rows[j];
        int last = j == d->nrows - 1;
        int cw = last ? w - col : (int)((x->last - x->first + 1) * (uint64_t)w / d->nsec);
        if (cw < 1)
            cw = 1;
        if (col + cw > w)
            cw = w - col;
        if (cw <= 0)
            break;
        const char *k = x->kind == K_ESP ? C_M_ESP : x->kind == K_SCHFS ? C_M_SCHFS :
                        x->kind == K_FREE ? C_M_FREE : C_M_OTHER;
        at(r, c + col);
        fputs(k, stdout);
        for (int i = 0; i < cw; i++)
            fputs(x->kind == K_FREE ? G_DOT : " ", stdout);
        char lab[32];
        if (x->kind == K_FREE)
            snprintf(lab, sizeof lab, "free");
        else
            snprintf(lab, sizeof lab, "p%d", x->ent + 1);
        if (cw >= (int)strlen(lab) + 2)
            putn(r, c + col + 1, cw - 2, k, "%s", lab);
        if (j == selrow && cw >= 1)
            putn(r + 1, c + col + cw / 2, 1, C_EMPH, G_UP);
        col += cw;
    }
    // The legend.
    int lc = c;
    struct { const char *col, *name; } leg[] = {
        { C_M_ESP, "EFI system" }, { C_M_SCHFS, "SchFS" }, { C_M_OTHER, "other" }, { C_M_FREE, "free" },
    };
    for (int i = 0; i < 4 && lc < c + w - 10; i++) {
        putn(r + 2, lc, 2, leg[i].col, i == 3 ? G_DOT G_DOT : "  ");
        putn(r + 2, lc + 3, w - (lc - c) - 3, C_DIM, "%s", leg[i].name);
        lc += 4 + (int)strlen(leg[i].name) + 2;
    }
}

struct pick { int disk, row; };          // row -1: the disk itself

static int
page_disks(struct plan *plan)
{
    int sel = 0;
    for (;;) {
        scan_disks();
        struct pick picks[256];
        int n = 0;
        for (int i = 0; i < ndisks; i++) {
            picks[n++] = (struct pick){ i, -1 };
            for (int j = 0; j < disks[i].nrows && n < 256; j++)
                picks[n++] = (struct pick){ i, j };
        }
        if (sel >= n)
            sel = n ? n - 1 : 0;
        struct rect R = screen("Where to install SchOS",
                               "ENTER=Install here|C=Create|D=Delete|ESC=Back|F1=Help|F3=Quit");
        int r = R.r + para(R.r, R.c, R.w, 3, C_PANEL,
                           "Select a whole disk, unpartitioned space or a partition, and press ENTER.") + 1;
        if (!n) {
            putn(r, R.c, R.w, C_WARN, "Setup did not find a disk it can install on.");
            para(r + 2, R.c, R.w, 4, C_DIM, "SATA (AHCI), NVMe and USB disks are supported; old "
                 "IDE disks are not. Press a key to look again.");
        }
        // The list, then under it the selected disk's map and the selection's details.
        int list_h = R.h - (r - R.r) - 6;
        if (list_h < 3)
            list_h = 3;
        int top = sel >= list_h ? sel - list_h + 1 : 0;
        for (int i = top; i < n && i - top < list_h; i++) {
            struct disk *d = &disks[picks[i].disk];
            char line[200];
            if (picks[i].row < 0)
                snprintf(line, sizeof line, "Disk %d  %-10s %9llu MB   %s", picks[i].disk, d->name,
                         (unsigned long long)mb(d, d->nsec),
                         d->gpt ? "GPT" : d->mbr_parts ? "MBR" : "blank");
            else {
                struct row *x = &d->rows[picks[i].row];
                uint64_t sz = mb(d, x->last - x->first + 1);
                if (x->kind == K_FREE)
                    snprintf(line, sizeof line, "   %-10s %-14s %9llu MB", "", "Unpartitioned",
                             (unsigned long long)sz);
                else if (x->kind == K_MBR)
                    snprintf(line, sizeof line, "   (MBR partitions: select the disk to erase it)");
                else {
                    char pn[24];
                    snprintf(pn, sizeof pn, "%sp%d", d->name, x->ent + 1);
                    snprintf(line, sizeof line, "   %-10s %-14s %9llu MB   %s", pn, kind_name(x->kind),
                             (unsigned long long)sz, d->e[x->ent].name);
                }
            }
            const char *col = i == sel ? C_SEL : picks[i].row < 0 ? C_EMPH : C_PANEL;
            fill(r + i - top, R.c, 1, R.w, col);
            putn(r + i - top, R.c + 1, R.w - 2, col, "%s", line);
        }
        if (n) {
            struct disk *d = &disks[picks[sel].disk];
            int mr = R.r + R.h - 5;
            putn(mr, R.c, R.w, C_DIM, "Disk %d (%s)", picks[sel].disk, d->name);
            disk_map(mr + 1, R.c, R.w, d, picks[sel].row);
            char det[200] = "";
            if (picks[sel].row >= 0 && d->rows[picks[sel].row].ent >= 0) {
                struct row *x = &d->rows[picks[sel].row];
                snprintf(det, sizeof det, "%sp%d: sectors %llu-%llu", d->name, x->ent + 1,
                         (unsigned long long)x->first, (unsigned long long)x->last);
            }
            putn(mr + 4, R.c, R.w, C_DIM, "%s", det);
        }

        int k = getkey();
        if (k == K_UP && sel > 0) { sel--; continue; }
        if (k == K_DOWN && sel < n - 1) { sel++; continue; }
        if (k == K_ESC) return 0;
        if (k == K_F1) { help(P_DISK); continue; }
        if (k == K_F3) { if (confirm_quit()) return -1; continue; }
        if (!n) continue;
        struct disk *d = &disks[picks[sel].disk];
        struct row *w = picks[sel].row >= 0 ? &d->rows[picks[sel].row] : NULL;
        char msg[600];

        if (k == K_ENTER) {
            int ok;
            if (!w) {
                static const int keys[] = { 'E', K_ESC, 0 };
                snprintf(msg, sizeof msg,
                         "SchOS is to have all of Disk %d (%s), %llu MB.\n\n"
                         "EVERYTHING ON IT WILL BE ERASED -- every partition, and every file on "
                         "them -- when you start the installation on the Summary page.\n\n"
                         "  " G_BULL " To use the whole disk, press E.\n"
                         "  " G_BULL " To choose something else, press ESC.",
                         picks[sel].disk, d->name, (unsigned long long)mb(d, d->nsec));
                if (dialog(C_ERRP, C_ERRT, "Use the whole disk?", msg, "E=Erase it|ESC=Cancel", keys) != 'E')
                    continue;
                ok = plan_whole(plan, d);
            } else if (w->kind == K_FREE) {
                ok = plan_free(plan, d, w);
            } else if (w->kind == K_MBR) {
                error_box("This disk has an MBR partition table, which Setup does not edit. "
                          "Select the disk itself to erase it and give it a GPT.");
                continue;
            } else {
                static const int keys[] = { 'F', K_ESC, 0 };
                snprintf(msg, sizeof msg,
                         "%sp%d (%s, %llu MB) is to be formatted as SchFS.\n\n"
                         "EVERYTHING ON THIS PARTITION WILL BE LOST when the installation starts.\n\n"
                         "  " G_BULL " To use it, press F.\n  " G_BULL " To choose something else, press ESC.",
                         d->name, w->ent + 1, d->e[w->ent].name,
                         (unsigned long long)mb(d, w->last - w->first + 1));
                if (dialog(C_ERRP, C_ERRT, "Replace this partition?", msg, "F=Format it|ESC=Cancel", keys) != 'F')
                    continue;
                ok = plan_part(plan, d, w->ent);
            }
            if (ok != 0) {
                error_box(errbuf);
                continue;
            }
            return 1;
        }
        if ((k == 'c' || k == 'C') && w && w->kind == K_FREE) {
            char size[16];
            uint64_t max = mb(d, w->last - w->first + 1);
            snprintf(size, sizeof size, "%llu", (unsigned long long)max);
            char typ[8] = "s";
            char intro[200];
            snprintf(intro, sizeof intro, "A new partition in the %llu MB of unpartitioned space on %s. "
                     "It is written to the disk at once.", (unsigned long long)max, d->name);
            struct fdef f[] = {
                { "Size (MB)", size, sizeof size, 0, "at most the free space" },
                { "Type", typ, sizeof typ, 0, "s = SchFS, e = EFI system partition" },
            };
            int fr = form(P_DISK, "Create a partition", intro, f, 2);
            if (fr < 0) return -1;
            if (fr == 0) continue;
            uint64_t want = strtoull(size, NULL, 10);
            if (want < 32 || want > max) {
                error_box("That size does not fit here: a partition is at least 32 MB, and at "
                          "most the unpartitioned space.");
                continue;
            }
            if (is_mounted_prefix(d->name)) {
                error_box("A partition on this disk is mounted, so its table cannot be changed now.");
                continue;
            }
            if (!d->gpt)
                gpt_new(d);
            uint64_t last = w->first + want * align_mb(d) - 1;
            if (last > w->last)
                last = w->last;
            int esp = typ[0] == 'e' || typ[0] == 'E';
            int ent = add_ent(d, esp ? ESP_TYPE : SCHFS_TYPE, w->first, last,
                              esp ? "EFI system partition" : "SchOS");
            if (ent < 0) {
                error_box("The partition table is full.");
                continue;
            }
            if (gpt_write(d)) {
                error_box(errbuf);
                continue;
            }
            if (esp) {
                // An ESP is no use unformatted, and nothing else would format it.
                char dev[64], kb[32];
                partdev(dev, sizeof dev, d, ent);
                snprintf(kb, sizeof kb, "%llu", (unsigned long long)((last - w->first + 1) * d->ss / 1024));
                char *mk[] = { "mkfs.vfat", "-F", "32", "-n", "SCHOS-EFI", dev, kb, NULL };
                if (wait_for(dev) || run(mk, NULL) != 0)
                    error_box("The partition was made, but formatting it failed (see /tmp/schinst.log).");
            }
            continue;
        }
        if ((k == 'd' || k == 'D') && w && w->ent >= 0) {
            static const int keys[] = { 'L', K_ESC, 0 };
            snprintf(msg, sizeof msg,
                     "Delete %sp%d (%s, %s, %llu MB)?\n\n"
                     "ALL DATA ON THIS PARTITION WILL BE LOST, at once.\n\n"
                     "  " G_BULL " To delete it, press L.\n  " G_BULL " To keep it, press ESC.",
                     d->name, w->ent + 1, kind_name(w->kind), d->e[w->ent].name,
                     (unsigned long long)mb(d, w->last - w->first + 1));
            if (dialog(C_ERRP, C_ERRT, "Delete a partition?", msg, "L=Delete|ESC=Keep it", keys) != 'L')
                continue;
            if (is_mounted_prefix(d->name)) {
                error_box("A partition on this disk is mounted; it cannot be changed now.");
                continue;
            }
            memset(&d->e[w->ent], 0, sizeof d->e[w->ent]);
            if (gpt_write(d))
                error_box(errbuf);
            continue;
        }
    }
}

static int
valid_hostname(const char *h)
{
    size_t n = strlen(h);
    if (n == 0 || n > 63 || h[0] == '-' || h[n - 1] == '-')
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)h[i]) && h[i] != '-')
            return 0;
    return 1;
}

static int
valid_user(const char *u)
{
    size_t n = strlen(u);
    if (n == 0 || n > 32 || !(islower((unsigned char)u[0]) || u[0] == '_'))
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!islower((unsigned char)u[i]) && !isdigit((unsigned char)u[i]) && u[i] != '_' && u[i] != '-')
            return 0;
    // Not a name the system already has.
    char buf[16384];
    if (read_file("/etc/passwd", buf, sizeof buf) >= 0)
        for (char *l = buf; *l; ) {
            if (!strncmp(l, u, n) && l[n] == ':')
                return 0;
            char *nl = strchr(l, '\n');
            if (!nl) break;
            l = nl + 1;
        }
    return 1;
}

static int
page_names(struct settings *s)
{
    char pw2[128];
    for (;;) {
        pw2[0] = 0;
        s->rootpw[0] = 0;
        struct fdef f[] = {
            { "Computer name", s->hostname, sizeof s->hostname, 0, "letters, digits and hyphens" },
            { "Root password", s->rootpw, sizeof s->rootpw, 1, "the administrator's" },
            { "Once more", pw2, sizeof pw2, 1, NULL },
        };
        int r = form(P_NAMES, "Computer name and root password",
                     "Name this computer, and give root -- the administrator -- a password.", f, 3);
        if (r <= 0)
            return r;
        if (!valid_hostname(s->hostname))
            error_box("A computer name is 1 to 63 letters, digits and hyphens, and does not "
                      "begin or end with a hyphen.");
        else if (!s->rootpw[0])
            error_box("root needs a password. The live system's has none, and an installed "
                      "system without one lets anybody at the keyboard in as root.");
        else if (strcmp(s->rootpw, pw2))
            error_box("The two passwords are not the same. Type them again.");
        else
            return 1;
    }
}

static int
page_user(struct settings *s)
{
    char pw2[128];
    for (;;) {
        pw2[0] = 0;
        s->userpw[0] = 0;
        struct fdef f[] = {
            { "User name", s->user, sizeof s->user, 0, "lower case; empty for no account" },
            { "Full name", s->fullname, sizeof s->fullname, 0, NULL },
            { "Password", s->userpw, sizeof s->userpw, 1, NULL },
            { "Once more", pw2, sizeof pw2, 1, NULL },
        };
        int r = form(P_USER, "Your account",
                     "An account for every day. It can become root with `su`.", f, 4);
        if (r <= 0)
            return r;
        if (!s->user[0])
            return 1;
        if (!valid_user(s->user))
            error_box("That user name cannot be used: it is not lower-case letters, digits, "
                      "'_' and '-', or the system already has an account of that name.");
        else if (!s->userpw[0])
            error_box("Give the account a password.");
        else if (strcmp(s->userpw, pw2))
            error_box("The two passwords are not the same. Type them again.");
        else
            return 1;
    }
}

static int
page_summary(struct plan *plan, const struct settings *s)
{
    for (;;) {
        struct rect R = screen("Ready to install", "ENTER=Install|ESC=Back|F1=Help|F3=Quit");
        struct disk *d = plan->d;
        char rootdev[64];
        partdev(rootdev, sizeof rootdev, d, plan->root_ent);
        struct gpt_ent *g = &d->e[plan->root_ent];
        int r = R.r;
        putn(r, R.c, R.w, C_PANEL, "Setup is ready. This is what it will do:");
        r += 2;
        char v[200];
#define ROW(label, ...) do { snprintf(v, sizeof v, __VA_ARGS__); \
            putn(r, R.c + 2, 16, C_DIM, "%s", label); putn(r, R.c + 18, R.w - 18, C_PANEL, "%s", v); r++; } while (0)
        if (plan->whole)
            ROW("Disk", "%s: a new GPT, erasing everything on it", d->name);
        else if (plan->write_table)
            ROW("Disk", "%s: its partition table is changed", d->name);
        else
            ROW("Disk", "%s: the partition table is kept", d->name);
        ROW("SchOS on", "%s, %llu MB, formatted as SchFS", rootdev,
            (unsigned long long)mb(d, g->last - g->first + 1));
        ROW("Boot loader", "%sp%d, %s", d->name, plan->esp_ent + 1,
            plan->format_esp ? "a new EFI system partition" : "the EFI system partition there");
        if (plan->swap_ent >= 0) {
            struct gpt_ent *w = &d->e[plan->swap_ent];
            ROW("Swap", "%sp%d, %llu MB, for paging and hibernation", d->name, plan->swap_ent + 1,
                (unsigned long long)mb(d, w->last - w->first + 1));
        }
        ROW("Installs", "%s", src == SRC_IMAGE ? "SchOS, as on this medium" :
                              use_pkg ? "the SchOS installation package" : "this running system");
        if (src == SRC_IMAGE)
            ROW("", "%llu MB of files", (unsigned long long)(img.bytes >> 20));
        if (use_pkg)
            ROW("", "%s %s, %llu MB", pkg.image, pkg.version, (unsigned long long)(pkg.bytes >> 20));
        ROW("Computer name", "%s", s->hostname);
        ROW("Keyboard", "%s", s->keymap);
        ROW("Account", "%s", s->user[0] ? s->user : "(none; root only)");
#undef ROW
        r++;
        snprintf(v, sizeof v, "Everything on %s will be lost.", plan->whole ? d->name : rootdev);
        putn(r++, R.c, R.w, C_WARN, "%s", v);
        r++;
        putn(r++, R.c, R.w, C_PANEL, G_BULL " To install SchOS now, press ENTER.");
        putn(r++, R.c, R.w, C_PANEL, G_BULL " To change something, press ESC.");
        int k = getkey();
        if (k == K_ENTER)
            return 1;
        if (k == K_ESC)
            return 0;
        if (k == K_F1)
            help(P_SUMMARY);
        else if (k == K_F3 && confirm_quit())
            return -1;
    }
}

// The progress page: the stages with what is done ticked, a bar for the stage
// under way, and how much, how fast and how long.
static struct rect prog_r;
static int prog_state[NSTAGES];        // 0 waiting, 1 running, 2 done, 3 skipped

static void
progress_begin(void)
{
    cur_page = P_INSTALL;
    prog_r = screen("Installing SchOS", "Please wait");
    memset(prog_state, 0, sizeof prog_state);
    para(prog_r.r, prog_r.c, prog_r.w, 2, C_PANEL,
         "Setup is installing SchOS. Do not turn the computer off.");
    fflush(stdout);
}

static void
progress_draw(int stage, int pct, const char *detail)
{
    struct rect R = prog_r;
    for (int i = 0; i < stage; i++)
        if (prog_state[i] < 2)
            prog_state[i] = 2;
    prog_state[stage] = pct < 0 ? 3 : pct >= 100 ? 2 : 1;
    int r = R.r + 3;
    for (int i = 0; i < NSTAGES; i++) {
        const char *name = i == ST_COPY && use_pkg ? "Installing the SchOS package" : STAGE_NAMES[i];
        fill(r + i, R.c, 1, R.w, C_PANEL);
        switch (prog_state[i]) {
        case 2: putn(r + i, R.c + 2, R.w - 2, C_OK, G_TICK "  %s", name); break;
        case 3: putn(r + i, R.c + 2, R.w - 2, C_DIM, "-  %s  (%s)", name,
                     i == ST_ESP ? "kept as it is" : "skipped"); break;
        case 1: putn(r + i, R.c + 2, R.w - 2, C_EMPH, G_ARROW "  %s", name); break;
        default: putn(r + i, R.c + 2, R.w - 2, C_DIM, "   %s", name);
        }
    }
    // The bar, for the stage under way.
    int br = r + NSTAGES + 2, bw = R.w - 8;
    if (pct >= 0) {
        int filled = bw * (pct > 100 ? 100 : pct) / 100;
        at(br, R.c);
        fputs(C_FILL, stdout);
        printf("%*s", filled, "");
        fputs(C_DIM, stdout);
        for (int i = filled; i < bw; i++)
            fputs(G_SHADE, stdout);
        putn(br, R.c + bw + 2, 6, C_PANEL, "%3d%%", pct > 100 ? 100 : pct);
    }
    fill(br + 2, R.c, 1, R.w, C_PANEL);
    if (detail)
        putn(br + 2, R.c, R.w, C_DIM, "%s", detail);
    fflush(stdout);
}

static void
reboot_now(void)
{
    tui_end();
    umount(SRCMNT);
    sync();
    // The call itself, not the `reboot` command: that asks process 1 by signal,
    // and an init that does not answer leaves the installer at a login prompt.
    reboot(RB_AUTOBOOT);
    char *argv[] = { "reboot", "-f", NULL };
    execvp(argv[0], argv);
    printf("Could not restart: %s. Restart the computer yourself.\n", strerror(errno));
}

static void
page_finish(struct plan *plan, const struct settings *s, double took)
{
    cur_page = P_FINISH;
    struct rect R = screen("SchOS is installed", "ENTER=Restart now");
    char rootdev[64], v[300];
    partdev(rootdev, sizeof rootdev, plan->d, plan->root_ent);
    int r = R.r;
    putn(r, R.c, R.w, C_OK, G_TICK "  SchOS is installed on %s, in %.0f seconds.", rootdev, took);
    r += 2;
    r += para(r, R.c, R.w, 3, C_PANEL,
              "Remove the installation disc or USB stick and restart. The computer starts "
              "SchOS from the disk.") + 1;
    snprintf(v, sizeof v, "Log in as %s%s%s. The log of this installation is /var/log/schinst.log.",
             s->user[0] ? s->user : "root", s->user[0] ? ", or as root, on " : " on ", s->hostname);
    r += para(r, R.c, R.w, 3, C_DIM, v) + 1;
    if (boot_note[0])
        r += para(r, R.c, R.w, 4, C_WARN, boot_note) + 1;
    int bw = R.w - 8, br = R.r + R.h - 2;
    for (int left = 15; left > 0; left--) {
        putn(br - 1, R.c, R.w, C_PANEL, "Restarting in %2d seconds.", left);
        at(br, R.c);
        fputs(C_FILL, stdout);
        int filled = bw * (15 - left) / 15;
        printf("%*s", filled, "");
        fputs(C_DIM, stdout);
        for (int i = filled; i < bw; i++)
            fputs(G_SHADE, stdout);
        fflush(stdout);
        struct pollfd p = { 0, POLLIN, 0 };
        if (poll(&p, 1, 1000) > 0 && getkey() == K_ENTER)
            break;
    }
    reboot_now();
}

static int
installer(const char *sipfile)
{
    struct settings s;
    memset(&s, 0, sizeof s);
    snprintf(s.hostname, sizeof s.hostname, "schos");
    snprintf(s.keymap, sizeof s.keymap, "us");
    struct plan plan;
    memset(&plan, 0, sizeof plan);
    plan.swap_ent = -1;
    find_sources(sipfile ? sipfile : SCHINST_DIR "/schos.sip", sipfile != 0);
    if (sipfile) {
        if (!pkg.found) {
            fprintf(stderr, "schinst: cannot read installation package %s\n", sipfile);
            return 1;
        }
        src = SRC_PKG;
    }
    header_title = "SchOS Setup";

    tui_begin();
    if (!is_live()) {
        static const int k[] = { 'C', K_ESC, 0 };
        cur_page = -1;
        screen("", "C=Continue|ESC=Quit");
        if (dialog(C_ERRP, C_ERRT, "Not the installation medium",
                   "This system is not running from the installation medium. Setup would "
                   "install from this installed system, with its accounts and files.\n\n"
                   "  " G_BULL " To continue anyway, press C.\n  " G_BULL " To quit, press ESC.",
                   "C=Continue|ESC=Quit", k) != 'C')
            return 1;
    }
    if (check_sources()) {
        cur_page = -1;
        screen("", "");
        error_box(errbuf);
        return 1;
    }

    int step = P_WELCOME;
    for (;;) {
        cur_page = step;
        int r = 1;
        switch (step) {
        case P_WELCOME: r = page_welcome(); break;
        case P_LICENSE: r = page_license(); break;
        case P_KEYMAP:  r = page_keymap(&s); break;
        case P_SOURCE:  r = page_source(); break;
        case P_DISK:    r = page_disks(&plan); break;
        case P_NAMES:   r = page_names(&s); break;
        case P_USER:    r = page_user(&s); break;
        case P_SUMMARY: r = page_summary(&plan, &s); break;
        case P_INSTALL: {
            double t0 = now_s();
            progress_begin();
            progress_cb = progress_draw;
            int rc = install(&plan, &s);
            progress_cb = NULL;
            if (rc != 0) {
                char e[700];
                snprintf(e, sizeof e, "SchOS could not be installed:\n\n%s\n\nThe log is %s.", errbuf, LOG);
                error_box(e);
                return 1;
            }
            page_finish(&plan, &s, now_s() - t0);
            return 0;
        }
        }
        if (r < 0)
            return 1;
        do
            step = r == 0 ? (step ? step - 1 : 0) : step + 1;
        while (!page_used(step));
    }
}

// The live system's first screen, as FreeBSD's media shows bsdinstall's.
// Exit status: 0 installed (or not live), 10 shell, 11 live system.
static int
welcome(void)
{
    if (!is_live())
        return 0;
    header_title = "SchOS";
    cur_page = -1;
    tui_begin();
    char info[300], dl[256];
    disks_line(dl, sizeof dl);
    snprintf(info, sizeof info, "%ld MB memory  " G_DOT "  %s", mem_mb(), dl);
    static const char *const items[] = { "Install", "Shell", "Live System" };
    static const char *const descs[] = {
        "Put SchOS on this computer's disk",
        "A root shell, to prepare disks by hand first",
        "Use SchOS from this medium, without installing",
    };
    int sel = 0;
    for (;;) {
        printf("\033[0m");
        fill(1, 0, H - 2, W, C_BACK);
        fill(0, 0, 1, W, C_HEAD);
        putn(0, 1, W - 2, C_HEAD, " SchOS");
        keybar("ENTER=Select|UP/DOWN=Move");
        int w = W - 10 > 64 ? 64 : W - 10, h = 16, r0 = (H - h) / 2, c0 = (W - w) / 2;
        panel_box(r0, c0, h, w, C_PANEL, "Welcome to SchOS", C_TITLE);
        int r = r0 + 2;
        r += para(r, c0 + 3, w - 6, 3, C_PANEL,
                  "SchOS is running from the installation medium. Install it, or use it as it is?") + 1;
        for (int i = 0; i < 3; i++) {
            const char *col = i == sel ? C_SEL : C_PANEL;
            fill(r, c0 + 3, 1, w - 6, col);
            putn(r, c0 + 4, w - 8, col, "%s %-12s", i == sel ? G_ARROW : " ", items[i]);
            putn(r + 1, c0 + 6, w - 9, C_DIM, "%s", descs[i]);
            r += 3;
        }
        para(r0 + h - 2, c0 + 3, w - 6, 1, C_DIM, info);
        int k = getkey();
        if (k == K_UP && sel > 0)
            sel--;
        else if (k == K_DOWN && sel < 2)
            sel++;
        else if (k == K_ENTER) {
            if (sel == 0) {
                tui_end();
                int st = installer(NULL);
                umount(SRCMNT);              // what find_image() mounted
                if (st == 0)
                    return 0;
                header_title = "SchOS";
                cur_page = -1;
                tui_begin();
                continue;
            }
            return sel == 1 ? 10 : 11;
        }
    }
}

/* ======================================================================
 * Without screens
 * ====================================================================== */

static void
cli_progress(int stage, int pct, const char *detail)
{
    static int last = -1, lastpct = -10;
    if (stage != last || pct >= lastpct + 10 || pct == 100 || pct < 0) {
        if (pct < 0)
            printf("schinst:  --  %s: %s\n", STAGE_NAMES[stage], detail ? detail : "skipped");
        else
            printf("schinst: %3d%% %s%s%s\n", pct, STAGE_NAMES[stage], detail ? "  " : "", detail ? detail : "");
        fflush(stdout);
        last = stage;
        lastpct = pct;
    }
}

static int
list(void)
{
    scan_disks();
    if (!ndisks) {
        printf("no disks\n");
        return 1;
    }
    for (int i = 0; i < ndisks; i++) {
        struct disk *d = &disks[i];
        printf("%s\t%llu MB\t%s\n", d->name, (unsigned long long)mb(d, d->nsec),
               d->gpt ? "gpt" : d->mbr_parts ? "mbr" : "blank");
        for (int j = 0; j < d->nrows; j++) {
            struct row *w = &d->rows[j];
            uint64_t sz = mb(d, w->last - w->first + 1);
            if (w->kind == K_FREE)
                printf("  free\t%llu MB\n", (unsigned long long)sz);
            else if (w->kind == K_MBR)
                printf("  mbr partitions\n");
            else
                printf("  %sp%d\t%llu MB\t%s\t%s\n", d->name, w->ent + 1, (unsigned long long)sz,
                       w->kind == K_ESP ? "efi" : w->kind == K_SCHFS ? "schfs" : "other",
                       d->e[w->ent].name);
        }
    }
    return 0;
}

static int
usage(void)
{
    fprintf(stderr,
        "usage: schinst [--sip FILE]         the installer\n"
        "       schinst --welcome            the live system's first screen\n"
        "       schinst --list               disks and partitions\n"
        "       schinst --auto --disk DISK --yes --root-password P [--hostname H]\n"
        "               [--user NAME [--full-name F] [--user-password P]] [--keymap K]\n"
        "               [--source image|package|live] [--sip FILE]\n"
        "                                    erase DISK and install without asking\n"
        "                                    --sip selects the external package\n"
        "                                    without an explicit source, Setup uses the\n"
        "                                    original live image when available\n");
    return 2;
}

int
main(int argc, char **argv)
{
    // Alpine's order, the one a login shell has: /usr/sbin first. With /bin
    // first, busybox adduser's `addgroup` found toybox's instead, which (before
    // ports/toybox fixed it) emptied /etc/group.
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    signal(SIGPIPE, SIG_IGN);
    if (getuid() != 0 && argc > 1 && strcmp(argv[1], "--list")) {
        fprintf(stderr, "schinst: run me as root\n");
        return 1;
    }
    if (argc == 1 || (argc == 3 && !strcmp(argv[1], "--sip"))) {
        if (getuid() != 0) {
            fprintf(stderr, "schinst: run me as root\n");
            return 1;
        }
        int st = installer(argc == 3 ? argv[2] : NULL);
        umount(SRCMNT);
        return st;
    }
    if (!strcmp(argv[1], "--welcome"))
        return welcome();
    if (!strcmp(argv[1], "--list"))
        return list();
    if (strcmp(argv[1], "--auto"))
        return usage();

    struct settings s;
    memset(&s, 0, sizeof s);
    snprintf(s.hostname, sizeof s.hostname, "schos");
    const char *disk = NULL, *source = NULL, *sipf = NULL;
    int yes = 0;
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
#define OPT(name, dst) if (!strcmp(a, name) && v) { snprintf(dst, sizeof dst, "%s", v); i++; continue; }
        OPT("--hostname", s.hostname)
        OPT("--root-password", s.rootpw)
        OPT("--user", s.user)
        OPT("--full-name", s.fullname)
        OPT("--user-password", s.userpw)
        OPT("--keymap", s.keymap)
#undef OPT
        if (!strcmp(a, "--disk") && v) { disk = v; i++; continue; }
        if (!strcmp(a, "--source") && v) { source = v; i++; continue; }
        if (!strcmp(a, "--sip") && v) { sipf = v; i++; continue; }
        if (!strcmp(a, "--yes")) { yes = 1; continue; }
        return usage();
    }
    if (!disk || !yes)
        return usage();
    if (!s.rootpw[0]) {
        fprintf(stderr, "schinst: --root-password is required\n");
        return 2;
    }
    if (!valid_hostname(s.hostname) || (s.user[0] && !valid_user(s.user))) {
        fprintf(stderr, "schinst: bad host or user name\n");
        return 2;
    }
    if (!strncmp(disk, "/dev/", 5))
        disk += 5;
    if (!source && sipf)
        source = "package";
    int explicit_sip = sipf != 0;
    if (!sipf)
        sipf = SCHINST_DIR "/schos.sip";
    find_sources(sipf, explicit_sip);
    if (source && strcmp(source, "image") && strcmp(source, "package") && strcmp(source, "live"))
        return usage();
    if (source && !strcmp(source, "image")) {
        if (!img.found) {
            fprintf(stderr, "schinst: no %s -- this is not a live boot of the ISO\n", LIVEIMG);
            return 1;
        }
        src = SRC_IMAGE;
    }
    if (source && !strcmp(source, "package")) {
        if (!pkg.found) {
            fprintf(stderr, "schinst: no installation package at %s\n", sipf);
            return 1;
        }
        src = SRC_PKG;
    }
    if (source && !strcmp(source, "live"))
        src = SRC_LIVE;
    printf("schinst: installing from %s\n", src == SRC_IMAGE ? LIVEIMG : use_pkg ? pkg.path : "the running system");
    scan_disks();
    struct disk *d = NULL;
    for (int i = 0; i < ndisks; i++)
        if (!strcmp(disks[i].name, disk))
            d = &disks[i];
    if (!d) {
        fprintf(stderr, "schinst: no disk %s (schinst --list)\n", disk);
        return 1;
    }
    struct plan p;
    memset(&p, 0, sizeof p);
    progress_cb = cli_progress;
    if (plan_whole(&p, d) || install(&p, &s)) {
        fprintf(stderr, "schinst: %s\n", errbuf);
        return 1;
    }
    umount(SRCMNT);
    printf("schinst: installed on /dev/%s%s%s\n", d->name, boot_note[0] ? "\nschinst: " : "", boot_note);
    return 0;
}
