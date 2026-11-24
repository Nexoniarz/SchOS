// SPDX-License-Identifier: GPL-2.0-or-later
//
// shutdown -- bring the system down, now or later, the way Linux and the BSDs
// spell it.
//
//     shutdown [-h | -P | -H | -r | -k] [TIME] [MESSAGE...]
//     shutdown -c [MESSAGE...]
//
//   -h, -P   power off (the default)          -r   restart
//   -H       halt (here the same as power off) -k   only send the warning
//   -c       cancel a pending shutdown
//   TIME     "now", "+M" minutes from now, or "HH:MM" today (tomorrow if past).
//            Without one: "+1", as systemd's shutdown does.
//
// The work is process 1's: shutdown signals it as reboot, halt and poweroff do
// (SIGTERM restart, SIGUSR2 power off; cmd/schinit/main.c), and init writes
// every volume back before it asks the kernel. A pending shutdown is a waiting
// copy of this program whose pid is in /run/shutdown.pid, which is what -c
// signals; users are told on every terminal, as wall(1) would.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#define PIDFILE "/run/shutdown.pid"

static const char *prog = "shutdown";

static void
usage(void)
{
    fprintf(stderr,
            "usage: %s [-h|-P|-H|-r|-k] [now|+MIN|HH:MM] [MESSAGE...]\n"
            "       %s -c [MESSAGE...]\n", prog, prog);
    exit(2);
}

// The message, to every terminal there is: the consoles and the
// pseudo-terminals. Not /dev/console as well: it is one of the consoles, and
// that one would be told twice. (The serial line mirrors the console.)
static void
wall(const char *msg)
{
    char line[512];
    int n = snprintf(line, sizeof line, "\r\n\aBroadcast message from root:\r\n\r\n%s\r\n\r\n", msg);
    if (n < 0)
        return;
    if (n >= (int)sizeof line)
        n = sizeof line - 1;
    for (int i = 1; i <= 12; i++) {
        char p[16];
        snprintf(p, sizeof p, "/dev/tty%d", i);
        int fd = open(p, O_WRONLY | O_NOCTTY | O_NONBLOCK);
        if (fd >= 0) { (void)!write(fd, line, n); close(fd); }
    }
    DIR *d = opendir("/dev/pts");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char p[64];
        snprintf(p, sizeof p, "/dev/pts/%s", e->d_name);
        int fd = open(p, O_WRONLY | O_NOCTTY | O_NONBLOCK);
        if (fd >= 0) { (void)!write(fd, line, n); close(fd); }
    }
    if (d)
        closedir(d);
}

static pid_t
pending(void)
{
    FILE *f = fopen(PIDFILE, "r");
    long pid = 0;
    if (!f)
        return 0;
    if (fscanf(f, "%ld", &pid) != 1)
        pid = 0;
    fclose(f);
    if (pid > 1 && kill((pid_t)pid, 0) == 0)
        return (pid_t)pid;
    return 0;
}

// When, as seconds from now; -1 if TIME is not a time.
static long
parse_when(const char *s)
{
    if (!strcmp(s, "now"))
        return 0;
    if (s[0] == '+') {
        char *end;
        long m = strtol(s + 1, &end, 10);
        return *end || m < 0 ? -1 : m * 60;
    }
    int hh, mm;
    char c;
    if (sscanf(s, "%d:%d%c", &hh, &mm, &c) == 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) {
        time_t now = time(0);
        struct tm t = *localtime(&now);
        long cur = t.tm_hour * 3600L + t.tm_min * 60L + t.tm_sec;
        long at = hh * 3600L + mm * 60L;
        return at >= cur ? at - cur : at + 86400 - cur;
    }
    return -1;
}

static void
describe(char *out, size_t cap, char mode, long secs, const char *msg)
{
    const char *what = mode == 'r' ? "reboot" : "power-off";
    if (secs == 0)
        snprintf(out, cap, "The system will %s now!%s%s", what, *msg ? "\r\n" : "", msg);
    else
        snprintf(out, cap, "The system will %s in %ld minute%s.%s%s", what,
                 (secs + 59) / 60, (secs + 59) / 60 == 1 ? "" : "s", *msg ? "\r\n" : "", msg);
}

static void
go_down(char mode)
{
    unlink(PIDFILE);
    sync();
    if (kill(1, mode == 'r' ? SIGTERM : SIGUSR2) < 0) {
        fprintf(stderr, "%s: cannot signal init: %s\n", prog, strerror(errno));
        exit(1);
    }
    // init takes it from here; this process is about to be stopped with the
    // rest. If it is still running a minute later, init did not act.
    sleep(60);
    fprintf(stderr, "%s: init did not shut the system down\n", prog);
    exit(1);
}

static volatile sig_atomic_t cancelled;
static void on_cancel(int s) { (void)s; cancelled = 1; }

int
main(int argc, char **argv)
{
    char mode = 'P';
    int cancel = 0, opt;

    if (argv[0] && strrchr(argv[0], '/'))
        prog = strrchr(argv[0], '/') + 1;
    while ((opt = getopt(argc, argv, "hPHrkcft:")) != -1) {
        switch (opt) {
        case 'h': case 'P': case 'H': mode = 'P'; break;
        case 'r': mode = 'r'; break;
        case 'k': mode = 'k'; break;
        case 'c': cancel = 1; break;
        case 'f': case 't': break;          // BSD and old sysvinit: accepted, no effect
        default: usage();
        }
    }

    char msg[256] = "";
    if (cancel) {
        for (int i = optind; i < argc; i++) {
            strncat(msg, argv[i], sizeof msg - strlen(msg) - 2);
            if (i + 1 < argc) strcat(msg, " ");
        }
        pid_t p = pending();
        if (!p) {
            fprintf(stderr, "%s: no shutdown is pending\n", prog);
            return 1;
        }
        kill(p, SIGTERM);
        unlink(PIDFILE);
        char line[320];
        snprintf(line, sizeof line, "The system shutdown has been cancelled.%s%s",
                 *msg ? "\r\n" : "", msg);
        wall(line);
        return 0;
    }

    long secs = 60;
    if (optind < argc) {
        secs = parse_when(argv[optind]);
        if (secs < 0) {
            fprintf(stderr, "%s: invalid time: %s\n", prog, argv[optind]);
            usage();
        }
        optind++;
    }
    for (int i = optind; i < argc; i++) {
        strncat(msg, argv[i], sizeof msg - strlen(msg) - 2);
        if (i + 1 < argc) strcat(msg, " ");
    }

    if (mode != 'k' && geteuid() != 0) {
        fprintf(stderr, "%s: must be root\n", prog);
        return 1;
    }

    char line[400];
    describe(line, sizeof line, mode == 'k' ? 'P' : mode, secs, msg);
    if (mode == 'k') {
        wall(line);
        return 0;
    }
    if (secs == 0) {
        wall(line);
        go_down(mode);
    }

    // Later: one pending shutdown at a time, as on Linux, where a new one
    // replaces the old.
    pid_t old = pending();
    if (old)
        kill(old, SIGTERM);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: fork: %s\n", prog, strerror(errno));
        return 1;
    }
    if (pid > 0) {
        printf("Shutdown scheduled; use '%s -c' to cancel.\n", prog);
        return 0;
    }

    setsid();
    signal(SIGTERM, on_cancel);
    signal(SIGHUP, SIG_IGN);
    FILE *f = fopen(PIDFILE, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }

    wall(line);
    // Warn again at 10, 5 and 1 minute(s), as shutdown(8) has always done.
    time_t end = time(0) + secs;
    static const long marks[] = { 600, 300, 60 };
    for (;;) {
        long left = (long)(end - time(0));
        if (cancelled)
            return 0;
        if (left <= 0)
            break;
        long next = 0;
        for (unsigned i = 0; i < 3; i++)
            if (marks[i] < left) { next = marks[i]; break; }
        sleep((unsigned)(left - next));
        if (cancelled)
            return 0;
        left = (long)(end - time(0));
        if (left > 0) {
            describe(line, sizeof line, mode, left, msg);
            wall(line);
        }
    }
    describe(line, sizeof line, mode, 0, msg);
    wall(line);
    go_down(mode);
    return 0;
}
