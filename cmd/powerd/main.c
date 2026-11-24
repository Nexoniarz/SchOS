// SPDX-License-Identifier: GPL-2.0-or-later
//
// powerd -- what the power button, the sleep button, the lid and an idle
// machine do.
//
//     powerd           run (schinit's os.schos.powerd job)
//     powerd -p        print the settings in effect and the machine's state
//
// The settings are systemd-logind's, in its files and with its names, so a
// Linux user's knowledge -- and the manual pages, logind.conf(5) and
// systemd-sleep.conf(5) -- apply as they are:
//
//   /etc/systemd/logind.conf, /etc/systemd/logind.conf.d/*.conf   [Login]
//     HandlePowerKey               poweroff
//     HandleSuspendKey             suspend
//     HandleHibernateKey           hibernate
//     HandleLidSwitch              suspend-then-hibernate on a laptop
//     HandleLidSwitchExternalPower (as HandleLidSwitch)
//     HandleLidSwitchDocked        ignore
//     IdleAction                   ignore
//     IdleActionSec                30min
//   /etc/systemd/sleep.conf, /etc/systemd/sleep.conf.d/*.conf     [Sleep]
//     HibernateDelaySec            4h
//
// Actions: ignore, poweroff, reboot, halt, suspend, hibernate, hybrid-sleep,
// suspend-then-hibernate, lock (nothing to lock yet: ignored). Sleeping is
// zzz's job (cmd/zzz), so it is the same whether this daemon or a person asks.
//
// The events come from the kernel's evdev devices: the buttons on
// /dev/input/event2, the lid on event3, and the keyboard and mouse (event0,
// event1) for the idle timer. While this reads event2 the kernel does not act
// on the power button itself (kernel/acpi/aml.c). SIGHUP re-reads the files.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct ev { struct { int64_t s, us; } t; uint16_t type, code; int32_t value; };

#define EV_KEY    1
#define EV_SW     5
#define KEY_POWER 116
#define KEY_SLEEP 142
#define KEY_SUSPEND 205
#define KEY_HIBERNATE 0x1d3   // not on a PC keyboard; logind's name for it
#define SW_LID    0
#define EVIOCGSW(len) _IOC(_IOC_READ, 'E', 0x1b, len)

enum { A_UNSET, A_IGNORE, A_POWEROFF, A_REBOOT, A_HALT, A_SUSPEND, A_HIBERNATE,
       A_HYBRID, A_SUSP_HIB, A_LOCK };
static const char *const anames[] = {
    "(unset)", "ignore", "poweroff", "reboot", "halt", "suspend", "hibernate",
    "hybrid-sleep", "suspend-then-hibernate", "lock",
};

static struct {
    int power, suspend, hibernate, lid, lid_ac, lid_docked, idle;
    long idle_sec, hib_delay;
} cfg;

static int laptop;

static int
action_of(const char *v)
{
    for (int i = A_IGNORE; i <= A_LOCK; i++)
        if (!strcmp(v, anames[i]))
            return i;
    if (!strcmp(v, "kexec") || !strcmp(v, "soft-reboot"))
        return A_REBOOT;
    if (!strcmp(v, "factory-reset") || !strcmp(v, "sleep"))
        return A_SUSPEND;
    return A_UNSET;
}

static long
span(const char *s)
{
    long total = 0;
    if (!strcmp(s, "infinity"))
        return 0;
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
        long mul;
        if (ul == 0 || !strncmp(u, "s", ul) || !strncmp(u, "sec", ul))   mul = 1;
        else if (!strncmp(u, "min", ul) || !strncmp(u, "m", ul))         mul = 60;
        else if (!strncmp(u, "h", ul) || !strncmp(u, "hr", ul))          mul = 3600;
        else if (!strncmp(u, "d", ul))                                    mul = 86400;
        else return -1;
        total += v * mul;
    }
    return total;
}

static void
set(const char *sect, const char *k, const char *v, const char *where)
{
    int a = action_of(v);
#define ACT(name, field) \
    if (!strcmp(k, name)) { if (a) cfg.field = a; else goto bad; return; }
    if (!strcmp(sect, "Login")) {
        ACT("HandlePowerKey", power)
        ACT("HandleSuspendKey", suspend)
        ACT("HandleHibernateKey", hibernate)
        ACT("HandleLidSwitch", lid)
        ACT("HandleLidSwitchExternalPower", lid_ac)
        ACT("HandleLidSwitchDocked", lid_docked)
        ACT("IdleAction", idle)
        if (!strcmp(k, "IdleActionSec")) {
            long s = span(v);
            if (s < 0) goto bad;
            cfg.idle_sec = s;
            return;
        }
    } else if (!strcmp(sect, "Sleep")) {
        if (!strcmp(k, "HibernateDelaySec")) {
            long s = span(v);
            if (s < 0) goto bad;
            cfg.hib_delay = s;
            return;
        }
    }
#undef ACT
    return;                                    // someone else's key: not ours
bad:
    fprintf(stderr, "powerd: %s: bad value for %s: %s\n", where, k, v);
}

static void
load_file(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256], sect[32] = "";
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *s = line, *e;
        while (*s == ' ' || *s == '\t')
            s++;
        e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
            *--e = 0;
        if (!*s || *s == '#' || *s == ';')
            continue;
        if (*s == '[') {
            char *c = strchr(s, ']');
            if (c) { *c = 0; snprintf(sect, sizeof sect, "%s", s + 1); }
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *k = s, *v = eq + 1;
        for (e = eq; e > k && (e[-1] == ' ' || e[-1] == '\t'); )
            *--e = 0;
        while (*v == ' ' || *v == '\t')
            v++;
        set(sect, k, v, path);
    }
    fclose(f);
}

static int
cmpstr(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// The file, then its drop-ins in name order: systemd's order of precedence.
static void
load_with_dropins(const char *file, const char *dir)
{
    load_file(file);
    DIR *d = opendir(dir);
    if (!d)
        return;
    char *names[64];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 64) {
        size_t l = strlen(e->d_name);
        if (l > 5 && !strcmp(e->d_name + l - 5, ".conf"))
            names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, cmpstr);
    for (int i = 0; i < n; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        load_file(p);
        free(names[i]);
    }
}

static int
read_text(const char *path, char *buf, size_t cap)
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

// A laptop: it has a battery, or the firmware says it is portable (SMBIOS
// chassis types 8 portable, 9 laptop, 10 notebook, 14 sub-notebook, 30 tablet,
// 31 convertible, 32 detachable).
static int
is_laptop(void)
{
    char b[64];
    DIR *d = opendir("/sys/class/power_supply");
    struct dirent *e;
    int bat = 0;
    while (d && (e = readdir(d))) {
        char p[300];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
        if (read_text(p, b, sizeof b) == 0 && !strcmp(b, "Battery"))
            bat = 1;
    }
    if (d)
        closedir(d);
    if (bat)
        return 1;
    if (read_text("/sys/class/dmi/id/chassis_type", b, sizeof b) == 0) {
        int t = atoi(b);
        return t == 8 || t == 9 || t == 10 || t == 14 || t == 30 || t == 31 || t == 32;
    }
    return 0;
}

// On mains power: any "Mains" supply online. A machine with no supply listed
// is on mains.
static int
on_ac(void)
{
    char b[64];
    DIR *d = opendir("/sys/class/power_supply");
    struct dirent *e;
    int mains = 0, online = 0;
    while (d && (e = readdir(d))) {
        char p[300];
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
        if (read_text(p, b, sizeof b) == 0 && !strcmp(b, "Mains")) {
            mains = 1;
            snprintf(p, sizeof p, "/sys/class/power_supply/%s/online", e->d_name);
            if (read_text(p, b, sizeof b) == 0 && b[0] == '1')
                online = 1;
        }
    }
    if (d)
        closedir(d);
    return mains ? online : !laptop;
}

static void
load_config(void)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.idle_sec = -1;
    cfg.hib_delay = -1;
    load_with_dropins("/etc/systemd/logind.conf", "/etc/systemd/logind.conf.d");
    load_with_dropins("/etc/systemd/sleep.conf", "/etc/systemd/sleep.conf.d");

    laptop = is_laptop();
    // logind's defaults, except the lid: a laptop closed sleeps, and if it is
    // still closed four hours later it hibernates rather than run flat.
    if (!cfg.power)      cfg.power = A_POWEROFF;
    if (!cfg.suspend)    cfg.suspend = A_SUSPEND;
    if (!cfg.hibernate)  cfg.hibernate = A_HIBERNATE;
    if (!cfg.lid)        cfg.lid = laptop ? A_SUSP_HIB : A_SUSPEND;
    if (!cfg.lid_ac)     cfg.lid_ac = cfg.lid;
    if (!cfg.lid_docked) cfg.lid_docked = A_IGNORE;
    if (!cfg.idle)       cfg.idle = A_IGNORE;
    if (cfg.idle_sec < 0)  cfg.idle_sec = 30 * 60;
    if (cfg.hib_delay <= 0) cfg.hib_delay = 4 * 3600;
}

static void
fmt_span(long s, char *out, size_t cap)
{
    if (s % 3600 == 0)    snprintf(out, cap, "%ldh", s / 3600);
    else if (s % 60 == 0) snprintf(out, cap, "%ldmin", s / 60);
    else                  snprintf(out, cap, "%lds", s);
}

static int
lid_closed(int fd)
{
    unsigned char sw[8] = { 0 };
    if (fd < 0 || ioctl(fd, EVIOCGSW(sizeof sw), sw) < 0)
        return 0;
    return sw[0] & 1;
}

static void
print_config(int lidfd)
{
    char a[32], b[32];
    fmt_span(cfg.idle_sec, a, sizeof a);
    fmt_span(cfg.hib_delay, b, sizeof b);
    printf("machine:                      %s, %s\n", laptop ? "laptop" : "desktop",
           on_ac() ? "on mains power" : "on battery");
    printf("lid:                          %s\n", lidfd < 0 ? "none" : lid_closed(lidfd) ? "closed" : "open");
    printf("HandlePowerKey=               %s\n", anames[cfg.power]);
    printf("HandleSuspendKey=             %s\n", anames[cfg.suspend]);
    printf("HandleHibernateKey=           %s\n", anames[cfg.hibernate]);
    printf("HandleLidSwitch=              %s\n", anames[cfg.lid]);
    printf("HandleLidSwitchExternalPower= %s\n", anames[cfg.lid_ac]);
    printf("HandleLidSwitchDocked=        %s\n", anames[cfg.lid_docked]);
    printf("IdleAction=                   %s\n", anames[cfg.idle]);
    printf("IdleActionSec=                %s\n", a);
    printf("HibernateDelaySec=            %s\n", b);
}

// Do it. Sleeping runs zzz and waits for it, which is for as long as the
// machine is asleep; the rest go to init and do not come back.
static void
act(int a, const char *why)
{
    char d[32], arg[40];
    if (a == A_IGNORE || a == A_LOCK || a == A_UNSET)
        return;
    fprintf(stderr, "powerd: %s: %s\n", why, anames[a]);
    switch (a) {
    case A_POWEROFF:
    case A_HALT:
        sync();
        kill(1, SIGUSR2);
        return;
    case A_REBOOT:
        sync();
        kill(1, SIGTERM);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (a == A_SUSPEND)
            execl("/bin/zzz", "zzz", "-z", (char *)0);
        else if (a == A_SUSP_HIB) {
            fmt_span(cfg.hib_delay, d, sizeof d);
            snprintf(arg, sizeof arg, "%s", d);
            execl("/bin/zzz", "zzz", "-T", arg, (char *)0);
        } else                                       // hibernate, hybrid-sleep
            execl("/bin/zzz", "zzz", "-Z", (char *)0);
        _exit(127);
    }
    if (pid > 0)
        while (waitpid(pid, 0, 0) < 0 && errno == EINTR)
            ;
}

static volatile sig_atomic_t reload;
static void on_hup(int s) { (void)s; reload = 1; }

static long
now_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

// Events that arrived while the machine slept or an action ran are history:
// the press that started it, the lid opening that ended it.
static void
drain(int fd)
{
    struct ev e[16];
    if (fd < 0)
        return;
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    while (read(fd, e, sizeof e) > 0)
        ;
    fcntl(fd, F_SETFL, fl);
}

int
main(int argc, char **argv)
{
    int printonly = argc > 1 && !strcmp(argv[1], "-p");
    load_config();

    int btn = open("/dev/input/event2", O_RDONLY | O_CLOEXEC);
    int lid = open("/dev/input/event3", O_RDONLY | O_CLOEXEC);
    if (printonly) {
        print_config(lid);
        return 0;
    }
    int kbd = open("/dev/input/event0", O_RDONLY | O_CLOEXEC);
    int mouse = open("/dev/input/event1", O_RDONLY | O_CLOEXEC);
    if (btn < 0)
        fprintf(stderr, "powerd: /dev/input/event2: %s\n", strerror(errno));

    struct sigaction sa = { 0 };
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, 0);

    long last_input = now_sec();
    int idle_done = 0;

    for (;;) {
        if (reload) {
            reload = 0;
            load_config();
            fprintf(stderr, "powerd: settings re-read\n");
        }
        struct pollfd p[4] = {
            { btn, POLLIN, 0 }, { lid, POLLIN, 0 }, { kbd, POLLIN, 0 }, { mouse, POLLIN, 0 },
        };
        int timeout = -1;
        if (cfg.idle != A_IGNORE && cfg.idle_sec > 0 && !idle_done) {
            long left = last_input + cfg.idle_sec - now_sec();
            timeout = left > 0 ? (int)(left * 1000 > 3600000 ? 3600000 : left * 1000) : 0;
        }
        int r = poll(p, 4, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            sleep(1);
            continue;
        }

        if (p[2].revents & POLLIN) { drain(kbd); last_input = now_sec(); idle_done = 0; }
        if (p[3].revents & POLLIN) { drain(mouse); last_input = now_sec(); idle_done = 0; }

        if (r == 0 && cfg.idle != A_IGNORE && !idle_done &&
            now_sec() - last_input >= cfg.idle_sec) {
            idle_done = 1;
            act(cfg.idle, "idle");
            last_input = now_sec();
            drain(kbd); drain(mouse); drain(btn); drain(lid);
            continue;
        }

        int todo = A_UNSET;
        const char *why = "";
        struct ev e[16];
        if (p[0].revents & POLLIN) {
            ssize_t n = read(btn, e, sizeof e);
            for (ssize_t i = 0; i < n / (ssize_t)sizeof *e; i++) {
                if (e[i].type != EV_KEY || e[i].value != 1)
                    continue;
                if (e[i].code == KEY_POWER)      { todo = cfg.power; why = "power button"; }
                else if (e[i].code == KEY_SLEEP || e[i].code == KEY_SUSPEND)
                                                 { todo = cfg.suspend; why = "sleep button"; }
                else if (e[i].code == KEY_HIBERNATE)
                                                 { todo = cfg.hibernate; why = "hibernate button"; }
            }
        }
        if (p[1].revents & POLLIN) {
            ssize_t n = read(lid, e, sizeof e);
            for (ssize_t i = 0; i < n / (ssize_t)sizeof *e; i++)
                if (e[i].type == EV_SW && e[i].code == SW_LID && e[i].value == 1) {
                    todo = on_ac() ? cfg.lid_ac : cfg.lid;
                    why = "lid closed";
                }
        }
        if (todo != A_UNSET) {
            act(todo, why);
            drain(btn); drain(lid); drain(kbd); drain(mouse);
            last_input = now_sec();
            idle_done = 0;
        }
    }
}
