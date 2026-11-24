// SPDX-License-Identifier: GPL-2.0-or-later
//
// resolvconf -- publish DHCP nameservers in a regular resolver file.
//
//     resolvconf          wait for a nameserver, write it, exit
//     resolvconf -n       write whatever there is now, do not wait
//     resolvconf -p       print what the kernel has, change nothing
//     resolvconf -w       keep the automatically managed file in sync
//
// The kernel publishes /proc/resolv.conf and stops there, deliberately: it
// renders resolv.conf's exact syntax so this is a copy rather than a
// translation, and *whether* /etc/resolv.conf should be overwritten is a
// policy question. A machine with a hand-written one should keep it, which is
// why -f exists and why it is not the default.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/fcntl.h"
#include "uapi/posix.h"
#include "uapi/schinit.h"

#define SRC "/proc/resolv.conf"
#define DST "/etc/resolv.conf"
#define MANAGED "# Managed by SchOS DHCP\n"
#define MARKER_LEN (sizeof(MANAGED) - 1)

// DHCP takes a few seconds on a quiet network and longer on a busy one. Two
// minutes is past any of that and short enough that a machine with no DHCP
// server does not hold a boot job open for ever.
#define WAIT_SECONDS 120

static void
puts_(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    write(1, (void *)s, n);
}

// Whether this boot asked to be told what is happening; see /proc/bootmode and
// kinfo() in kernel/core/console.c for the same distinction one level down.
//
// Success here is progress, not news. Names starting to work is the expected
// outcome of a normal boot, and printing it unconditionally meant a quiet boot
// still opened with a line about the nameserver -- the one line that was
// supposed to be "Welcome to SchOS!". Failures stay on puts_(), because a
// machine where nothing can resolve a hostname should say so at any verbosity.
static int verbose_boot;

static void
read_bootmode(void)
{
    char b[16];
    int fd = open("/proc/bootmode", O_RDONLY);
    int n;

    if (fd < 0)
        return;
    n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n > 0) { b[n] = 0; verbose_boot = (b[0] == 'v'); }
}

static int
same(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int
slurp(const char *path, char *buf, int cap)
{
    int fd = open((char *)path, O_RDONLY);
    int n, len = 0;

    if (fd < 0)
        return -1;
    while (len < cap - 1 && (n = read(fd, buf + len, cap - 1 - len)) > 0)
        len += n;
    close(fd);
    buf[len] = 0;
    return len;
}

static int
managed(const char *buf, int len)
{
    return len >= (int)MARKER_LEN && same(buf, MANAGED, MARKER_LEN);
}

static int
replace_resolver(char *buf, int n, int automatic)
{
    char tmp[sizeof(DST ".tmp.") + 12] = DST ".tmp.";
    char digits[12];
    uint pid = (uint)getpid();
    int nd = 0, pos = sizeof(DST ".tmp.") - 1;
    do {
        digits[nd++] = '0' + pid % 10;
        pid /= 10;
    } while (pid);
    while (nd)
        tmp[pos++] = digits[--nd];
    tmp[pos] = 0;

    int fd = openat(AT_FDCWD, tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        puts_("resolvconf: cannot write " DST "\n");
        return 1;
    }
    int written = write(fd, buf, n);
    close(fd);
    if (written != n) {
        unlink(tmp);
        puts_("resolvconf: short write to " DST "\n");
        return 1;
    }
    if (automatic) {
        char prefix[sizeof(MANAGED)];
        if (!managed(prefix, slurp(DST, prefix, sizeof(prefix)))) {
            unlink(tmp);
            return SCHINIT_EXIT_NORESTART;
        }
    }
    if (rename(tmp, DST) < 0) {
        unlink(tmp);
        puts_("resolvconf: cannot replace " DST "\n");
        return 1;
    }
    return 0;
}

static int
watch_nameservers(void)
{
    char config[sizeof(MANAGED) + 512] = MANAGED;
    char current[sizeof(config)];

    for (;;) {
        int old = slurp(DST, current, sizeof(current));
        if (!managed(current, old))
            return SCHINIT_EXIT_NORESTART;
        int n = slurp(SRC, config + MARKER_LEN, sizeof(config) - MARKER_LEN);
        if (n < 0)
            return SCHINIT_EXIT_NORESTART;
        n += MARKER_LEN;
        if (n != old || !same(config, current, n)) {
            int rc = replace_resolver(config, n, 1);
            if (rc)
                return rc;
        }
        sleep(100);
    }
}

int
main(int argc, char *argv[])
{
    char buf[512];
    int i, n, wait = 1, force = 0, print = 0;

    if (argc == 2 && same(argv[1], "-w", sizeof("-w")))
        return watch_nameservers();

    for (i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1] || argv[i][2] != 0)
            goto usage;
        switch (argv[i][1]) {
        case 'n': wait = 0;  break;
        case 'f': force = 1; break;
        case 'p': print = 1; wait = 0; break;
        default:
        usage:
            puts_("usage: resolvconf [-n] [-f] [-p] | resolvconf -w\n"
                  "  -n  do not wait for DHCP\n"
                  "  -f  overwrite an existing " DST "\n"
                  "  -p  print what the kernel has and exit\n"
                  "  -w  update the automatically managed file as DHCP changes\n");
            return 1;
        }
    }

    read_bootmode();

    // Wait by polling rather than by blocking on the file: /proc has no
    // readiness to report and inventing one for this would be a worse
    // interface than a loop that ends.
    for (i = 0; ; i++) {
        n = slurp(SRC, buf, sizeof(buf));
        if (n < 0) {
            puts_("resolvconf: no " SRC " -- this kernel has no network\n");
            return 1;
        }
        if (n > 0 || !wait || i >= WAIT_SECONDS)
            break;
        sleep(100);                      // one second, at 100 Hz
    }

    if (print) {
        if (n > 0) write(1, buf, n);
        else       puts_("resolvconf: the kernel has no nameserver yet\n");
        return n > 0 ? 0 : 1;
    }

    if (n == 0) {
        puts_("resolvconf: no nameserver after ");
        puts_(wait ? "two minutes" : "no wait");
        puts_(" -- is there a DHCP server?\n");
        return 1;
    }

    // An existing file is somebody's decision until told otherwise.
    //
    // Saying so every boot is the wrong volume for it. On a machine that has
    // been up before, /etc/resolv.conf always exists and always says the same
    // thing, so this printed a line about having done nothing on every single
    // start -- which is exactly the kind of message that teaches people to
    // stop reading their own boot.
    //
    // Quiet when the file already says what this would have written. It is
    // still worth a word when the two *disagree*, because then the nameserver
    // has changed and the machine is using the old one.
    if (!force) {
        char old[sizeof(MANAGED) + sizeof(buf)];
        int on = slurp(DST, old, sizeof(old));
        if (managed(old, on))
            return 0;
        if (on > 0) {
            if (on == n && same(old, buf, n))
                return 0;                        // already right; nothing to say
            puts_("resolvconf: " DST " differs from what DHCP gave;"
                  " -f to replace it\n");
            return 0;
        }
    }

    int rc = replace_resolver(buf, n, 0);
    if (rc)
        return rc;

    // Worth one line under -v, because it is the moment names start working
    // and somebody watching a verbose boot may be waiting to know it.
    // One write(), prefix and all: two would let another job's line land
    // between them, which a verbose boot on real hardware showed as
    // "os.schos.keymapnameserver 192.168.1.1".
    if (verbose_boot) {
        static char line[sizeof("resolvconf: ") + sizeof(buf)];
        int k = 0;
        for (const char *p = "resolvconf: "; *p; p++) line[k++] = *p;
        for (int j = 0; j < n; j++) line[k++] = buf[j];
        write(1, line, k);
    }
    return 0;
}
