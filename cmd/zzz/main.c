// SPDX-License-Identifier: GPL-2.0-or-later
//
// zzz -- put the machine to sleep, as on the BSDs and Void Linux.
//
//     zzz              suspend (to idle: /sys/power/state "mem")
//     zzz -Z, ZZZ      hibernate
//     zzz -T DELAY     suspend, then hibernate if still asleep after DELAY
//                      ("4h", "90min", "30s"; systemd's suspend-then-hibernate)
//     zzz -n           say what would happen, do nothing
//
// It returns when the machine is awake again, and says what woke it.
//
// Hibernation writes memory to a swap area and turns the machine off; the boot
// loader puts it back on the next start (docs/architecture/power.md). It needs
// a swap area that is on (`swapon`), as on Linux. Without one, hibernating
// shuts the system down cleanly instead (every volume written back, then off),
// which is what a laptop left asleep needs most: not to run its battery flat.
// Unsaved work in open programs is lost then, so this says so first.
//
// If hibernation is possible but fails -- not enough room, a disk error -- the
// machine is not turned off: with -T it goes back to sleep, with -Z the error
// is reported. Losing the session is never the fallback for a failure.
//
// Around sleeping it runs the hooks Linux packages install for systemd-sleep:
// every executable in /usr/lib/systemd/system-sleep and
// /etc/systemd/system-sleep, in name order, with "pre" or "post" and "suspend",
// "hibernate" or "suspend-then-hibernate"; for "post", SYSTEMD_SLEEP_ACTION says
// what happened ("suspend", "hibernate", "suspend-after-failed-hibernate").
// Writing to /sys/power/state directly runs none, as on Linux.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *prog = "zzz";
static int dry;

static int
put(const char *path, const char *v)
{
    if (dry) {
        printf("%s: would write \"%s\" to %s\n", prog, v, path);
        return 0;
    }
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, v, strlen(v));
    int e = errno;
    close(fd);
    errno = e;
    return n < 0 ? -1 : 0;
}

static int
get(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        n--;
    buf[n] = 0;
    return 0;
}

// systemd's time spans: "4h", "1h 30min", "90s", a bare number is seconds.
static long
span(const char *s)
{
    long total = 0;
    while (*s) {
        while (*s == ' ')
            s++;
        if (!*s)
            break;
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s)
            return -1;
        s = end;
        while (*s == ' ')
            s++;
        const char *u = s;
        while (*s >= 'a' && *s <= 'z')
            s++;
        size_t ul = (size_t)(s - u);
        long mul = 1;
        if (ul == 0 || !strncmp(u, "s", ul) || !strncmp(u, "sec", ul))   mul = 1;
        else if (!strncmp(u, "min", ul) || !strncmp(u, "m", ul))         mul = 60;
        else if (!strncmp(u, "h", ul) || !strncmp(u, "hr", ul))          mul = 3600;
        else if (!strncmp(u, "d", ul))                                    mul = 86400;
        else return -1;
        total += v * mul;
    }
    return total;
}

// --- hooks ---------------------------------------------------------------------

static const char *hook_dirs[] = { "/usr/lib/systemd/system-sleep", "/etc/systemd/system-sleep" };

static int
by_name(const void *a, const void *b)
{
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    const char *bx = strrchr(x, '/'), *by = strrchr(y, '/');
    int c = strcmp(bx ? bx + 1 : x, by ? by + 1 : y);
    return c ? c : strcmp(x, y);
}

static void
hooks(const char *when, const char *what, const char *action)
{
    char *list[64];
    int n = 0;
    for (unsigned d = 0; d < sizeof hook_dirs / sizeof hook_dirs[0]; d++) {
        DIR *dir = opendir(hook_dirs[d]);
        struct dirent *e;
        while (dir && (e = readdir(dir)) && n < 64) {
            if (e->d_name[0] == '.')
                continue;
            char path[512];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s", hook_dirs[d], e->d_name);
            if (stat(path, &st) < 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111))
                continue;
            list[n++] = strdup(path);
        }
        if (dir)
            closedir(dir);
    }
    qsort(list, (size_t)n, sizeof list[0], by_name);
    for (int i = 0; i < n; i++) {
        if (dry) {
            printf("%s: would run %s %s %s\n", prog, list[i], when, what);
        } else {
            pid_t pid = fork();
            if (pid == 0) {
                if (action)
                    setenv("SYSTEMD_SLEEP_ACTION", action, 1);
                execl(list[i], list[i], when, what, (char *)0);
                _exit(127);
            }
            int status = 0;
            if (pid > 0)
                waitpid(pid, &status, 0);
            if (pid < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
                fprintf(stderr, "%s: hook %s %s failed\n", prog, list[i], when);
        }
        free(list[i]);
    }
}

static int
can_hibernate(void)
{
    char b[64];
    return get("/sys/power/disk", b, sizeof b) == 0 && !strstr(b, "[disabled]");
}

static int
suspend(void)
{
    char why[64] = "";
    if (put("/sys/power/state", "mem") < 0) {
        fprintf(stderr, "%s: cannot suspend: %s\n", prog, strerror(errno));
        return 1;
    }
    if (!dry && get("/sys/power/last_wake", why, sizeof why) == 0)
        printf("%s: awake (woken by %s)\n", prog, why);
    return 0;
}

static int
hibernate(void)
{
    if (can_hibernate()) {
        if (put("/sys/power/state", "disk") < 0) {
            fprintf(stderr, "%s: hibernation failed: %s\n", prog, strerror(errno));
            return 3;
        }
        if (!dry)
            printf("%s: resumed from hibernation\n", prog);
        return 0;
    }
    fprintf(stderr, "%s: hibernation is not available here yet; shutting down "
                    "cleanly instead (open programs will be closed)\n", prog);
    if (dry)
        return 0;
    sync();
    if (kill(1, SIGUSR2) < 0) {                 // init: power off
        fprintf(stderr, "%s: cannot signal init: %s\n", prog, strerror(errno));
        return 1;
    }
    pause();
    return 0;
}

int
main(int argc, char **argv)
{
    int mode = 'z', opt;
    long delay = 0;

    if (argv[0]) {
        const char *b = strrchr(argv[0], '/');
        prog = b ? b + 1 : argv[0];
        if (!strcmp(prog, "ZZZ"))
            mode = 'Z';
    }
    while ((opt = getopt(argc, argv, "zZT:nh")) != -1) {
        switch (opt) {
        case 'z': mode = 'z'; break;
        case 'Z': mode = 'Z'; break;
        case 'T':
            mode = 'T';
            delay = span(optarg);
            if (delay <= 0) {
                fprintf(stderr, "%s: bad delay: %s\n", prog, optarg);
                return 2;
            }
            break;
        case 'n': dry = 1; break;
        default:
            fprintf(stderr, "usage: %s [-z | -Z | -T DELAY] [-n]\n", prog);
            return 2;
        }
    }
    if (!dry && geteuid() != 0) {
        fprintf(stderr, "%s: must be root\n", prog);
        return 1;
    }

    if (mode == 'z') {
        hooks("pre", "suspend", 0);
        int r = suspend();
        hooks("post", "suspend", "suspend");
        return r;
    }
    if (mode == 'Z') {
        if (!can_hibernate())
            return hibernate();                 // the clean shutdown: no hooks
        hooks("pre", "hibernate", 0);
        int r = hibernate();
        hooks("post", "hibernate", "hibernate");
        return r;
    }

    // Suspend-then-hibernate: the RTC alarm wakes the machine after the delay;
    // if that, and not the user, is what woke it, hibernate.
    char a[32];
    snprintf(a, sizeof a, "+%ld", delay);
    hooks("pre", "suspend-then-hibernate", 0);
    put("/sys/class/rtc/rtc0/wakealarm", "0");
    if (put("/sys/class/rtc/rtc0/wakealarm", a) < 0)
        fprintf(stderr, "%s: no wake alarm (%s); suspending only\n", prog, strerror(errno));
    int r = suspend();
    char why[64] = "";
    if (!dry)
        get("/sys/power/last_wake", why, sizeof why);
    put("/sys/class/rtc/rtc0/wakealarm", "0");
    const char *action = "suspend";
    if (r == 0 && !strcmp(why, "wake alarm")) {
        r = hibernate();
        action = "hibernate";
        if (r == 3) {
            // Hibernation failed: sleeping on is better than losing the session.
            fprintf(stderr, "%s: going back to sleep instead\n", prog);
            r = suspend();
            action = "suspend-after-failed-hibernate";
        }
    }
    hooks("post", "suspend-then-hibernate", action);
    return r;
}
