// SPDX-License-Identifier: GPL-2.0-or-later
//
// abitest -- the Linux system calls that were missing, aliased to the wrong
// thing, or stubs that said yes and did nothing, checked through musl exactly
// as a program reaches them.
//
//     preadv/pwritev   were readv/writev, ignoring the offset
//     pread            ignored a write-only descriptor's mode
//     fallocate        returned 0 and did not grow the file
//     shmctl           did not exist
//     clock_settime    did not exist; CLOCK_BOOTTIME read the date
//     uname/sethostname  Linux ABI release, hostname fixed
//     mprotect         returned 0 and did nothing; PROT_NONE was writable
//     NX               every page was executable
//     SO_RCVTIMEO      refused, so a silent peer held a reader for ever
//     utime/utimes, madvise(DONTNEED), sigaltstack: returned 0, did nothing
//     fault handlers   a SIGSEGV killed the process; no handler ever ran
//
// Run as root (clock_settime and sethostname need it). Prints one line per
// check and "abitest: all checks passed" at the end, or the first failure.

#define _GNU_SOURCE
#include "../../config/version.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <signal.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ipc.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

static int failed;

static void
check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failed = 1;
}

static const char *path = "/tmp/abitest.dat";

static void
test_positioned_io(void)
{
    char buf[16];
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open a scratch file");
    if (fd < 0)
        return;
    check(write(fd, "0123456789abcdef", 16) == 16, "write 16 bytes");

    // pread at 10 must give "abcdef", and leave the position at 16.
    memset(buf, 0, sizeof buf);
    check(pread(fd, buf, 6, 10) == 6 && memcmp(buf, "abcdef", 6) == 0,
          "pread reads at its offset");
    check(lseek(fd, 0, SEEK_CUR) == 16, "pread leaves the position alone");

    // preadv at 2, two pieces.
    char a[3] = {0}, b[4] = {0};
    struct iovec iov[2] = { { a, 2 }, { b, 3 } };
    ssize_t n = preadv(fd, iov, 2, 2);
    check(n == 5 && memcmp(a, "23", 2) == 0 && memcmp(b, "456", 3) == 0,
          "preadv reads at its offset, across two buffers");
    check(lseek(fd, 0, SEEK_CUR) == 16, "preadv leaves the position alone");

    // pwritev at 4.
    struct iovec w[2] = { { "XY", 2 }, { "Z", 1 } };
    check(pwritev(fd, w, 2, 4) == 3, "pwritev writes 3 bytes");
    memset(buf, 0, sizeof buf);
    check(pread(fd, buf, 16, 0) == 16 && memcmp(buf, "0123XYZ789abcdef", 16) == 0,
          "pwritev wrote at its offset");
    check(lseek(fd, 0, SEEK_CUR) == 16, "pwritev leaves the position alone");

    // preadv2 with offset -1 is readv at the file position.
    lseek(fd, 12, SEEK_SET);
    memset(buf, 0, sizeof buf);
    struct iovec one = { buf, 4 };
    check(preadv2(fd, &one, 1, -1, 0) == 4 && memcmp(buf, "cdef", 4) == 0,
          "preadv2(-1) reads at the file position");
    check(lseek(fd, 0, SEEK_CUR) == 16, "preadv2(-1) advances the position");

    // fallocate grows the file; KEEP_SIZE does not.
    check(fallocate(fd, 0, 0, 10000) == 0, "fallocate succeeds");
    struct stat st;
    fstat(fd, &st);
    check(st.st_size == 10000, "fallocate grew the file to 10000 bytes");
    check(fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, 20000) == 0 &&
          fstat(fd, &st) == 0 && st.st_size == 10000,
          "fallocate KEEP_SIZE leaves the size alone");
    check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 10) < 0 &&
          errno == EOPNOTSUPP, "fallocate refuses to punch a hole it cannot");
    close(fd);

    // A write-only descriptor cannot be read with pread either.
    fd = open(path, O_WRONLY);
    errno = 0;
    check(pread(fd, buf, 4, 0) < 0 && errno == EBADF,
          "pread on a write-only descriptor is EBADF");
    close(fd);
    unlink(path);
}

static void
test_shmctl(void)
{
    key_t key = 0x5ab1e;
    int id = shmget(key, 8192, IPC_CREAT | IPC_EXCL | 0640);
    check(id >= 0, "shmget creates a segment");
    if (id < 0)
        return;

    char *p = shmat(id, 0, 0);
    check(p != (char *)-1, "shmat attaches it");
    struct shmid_ds ds;
    memset(&ds, 0, sizeof ds);
    check(shmctl(id, IPC_STAT, &ds) == 0, "shmctl IPC_STAT succeeds");
    check(ds.shm_segsz == 8192, "IPC_STAT reports the size");
    check(ds.shm_nattch == 1, "IPC_STAT reports one attachment");
    check((ds.shm_perm.mode & 0777) == 0640, "IPC_STAT reports the mode");
    check(ds.shm_perm.uid == geteuid() && ds.shm_perm.cuid == geteuid(),
          "IPC_STAT reports the owner");
    check(ds.shm_cpid == getpid(), "IPC_STAT reports the creator");

    ds.shm_perm.mode = 0600;
    check(shmctl(id, IPC_SET, &ds) == 0 && shmctl(id, IPC_STAT, &ds) == 0 &&
          (ds.shm_perm.mode & 0777) == 0600, "IPC_SET changes the mode");

    check(shmctl(id, IPC_RMID, 0) == 0, "IPC_RMID while attached succeeds");
    errno = 0;
    check(shmget(key, 8192, 0) < 0 && errno == ENOENT,
          "a removed segment is not found by its key");
    p[0] = 42;
    check(p[0] == 42, "the attachment still works after IPC_RMID");
    check(shmdt(p) == 0, "shmdt");
}

static double
secs(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
test_clocks(void)
{
    double mono = secs(CLOCK_MONOTONIC), boot = secs(CLOCK_BOOTTIME);
    check(boot - mono < 1.0 && mono - boot < 1.0,
          "CLOCK_BOOTTIME is time since boot, not the date");
    check(secs(CLOCK_MONOTONIC_RAW) < 1e9, "CLOCK_MONOTONIC_RAW is time since boot");

    struct timespec was, now;
    clock_gettime(CLOCK_REALTIME, &was);
    double m0 = secs(CLOCK_MONOTONIC);
    struct timespec ahead = { was.tv_sec + 100000, was.tv_nsec };
    check(clock_settime(CLOCK_REALTIME, &ahead) == 0, "clock_settime as root");
    clock_gettime(CLOCK_REALTIME, &now);
    check(now.tv_sec >= ahead.tv_sec && now.tv_sec < ahead.tv_sec + 5,
          "the wall clock moved");
    double m1 = secs(CLOCK_MONOTONIC);
    check(m1 >= m0 && m1 - m0 < 5, "the monotonic clock did not");
    struct timespec back = { now.tv_sec - 100000, now.tv_nsec };
    check(clock_settime(CLOCK_REALTIME, &back) == 0, "and back again");
    check(clock_settime(CLOCK_MONOTONIC, &back) < 0 && errno == EINVAL,
          "CLOCK_MONOTONIC cannot be set");
}

static void
test_uname(void)
{
    struct utsname u;
    check(uname(&u) == 0, "uname");
    check(strcmp(u.release, SCHOS_COMPAT_RELEASE) == 0, "uname -r reports the Linux ABI release");
    check(strcmp(u.sysname, SCHOS_KERNEL_NAME) == 0, "uname -s reports the kernel name");

    const char banner[] = SCHOS_KERNEL_NAME " version " SCHOS_KERNEL_VERSION " ";
    char line[192];
    FILE *version = fopen("/proc/version", "r");
    check(version && fgets(line, sizeof(line), version) &&
          strncmp(line, banner, sizeof(banner) - 1) == 0, "/proc/version reports the kernel version");
    if (version)
        fclose(version);

    version = fopen("/etc/os-release", "r");
    int have_release = 0;
    while (version && fgets(line, sizeof(line), version))
        if (strcmp(line, "VERSION_ID=\"" SCHOS_VERSION "\"\n") == 0)
            have_release = 1;
    check(have_release, "/etc/os-release reports the system version");
    if (version)
        fclose(version);

    char old[65];
    strncpy(old, u.nodename, sizeof old);
    check(sethostname("abitest-host", 12) == 0, "sethostname as root");
    check(uname(&u) == 0 && strcmp(u.nodename, "abitest-host") == 0,
          "uname reports the new name");
    sethostname(old, strlen(old));
}

// Run fn in a child; 1 if it was killed by SIGSEGV. A protection that does not
// hold shows up as the child exiting normally.
static int
segfaults(void (*fn)(void *), void *arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        fn(arg);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
}

static void poke(void *p)  { *(volatile char *)p = 1; }
static void peek(void *p)  { (void)*(volatile char *)p; }

static int
recurse(int n)
{
    volatile char pad[512];
    pad[0] = (char)n;
    return recurse(n + 1) + pad[0];
}
static void *overflow(void *a) { (void)a; return (void *)(long)recurse(0); }
static void
overflow_thread(void *a)
{
    (void)a;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 * 1024);
    pthread_create(&t, &at, overflow, 0);
    pthread_join(t, 0);
}

static void
test_mprotect(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    char *p = mmap(0, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap four pages");
    strcpy(p, "kept");

    check(mprotect(p, pg, PROT_READ) == 0, "mprotect a page read-only");
    check(p[0] == 'k', "it can still be read");
    check(segfaults(poke, p), "writing it is SIGSEGV (in a child, so fork kept it)");
    check(!segfaults(poke, p + pg), "the page after it is still writable");

    check(mprotect(p, pg, PROT_NONE) == 0, "mprotect it PROT_NONE");
    check(segfaults(peek, p), "reading it is SIGSEGV");
    int fd = open("/proc/self/stat", O_RDONLY);
    errno = 0;
    check(read(fd, p, 16) < 0 && errno == EFAULT,
          "a syscall told to write there gets EFAULT, and the kernel survives");
    close(fd);
    check(mprotect(p, pg, PROT_READ | PROT_WRITE) == 0 && strcmp(p, "kept") == 0,
          "opened up again, the contents are still there");
    poke(p);
    check(1, "and writable");

    // A lazily reserved region: musl's thread stacks are made this way.
    char *r = mmap(0, 4 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(r != MAP_FAILED, "mmap 4 MB PROT_NONE");
    check(segfaults(poke, r + (1 << 20)), "touching PROT_NONE memory is SIGSEGV");
    check(mprotect(r + (1 << 20), pg, PROT_READ | PROT_WRITE) == 0,
          "mprotect one page of it read-write");
    poke(r + (1 << 20));
    check(r[1 << 20] == 1, "that page works");
    check(segfaults(poke, r + (1 << 20) + pg), "its neighbour still faults");

    // Through the raw syscall: musl's mprotect() rounds the address down to a
    // page itself, so the kernel never sees an unaligned one from it.
    errno = 0;
    check(syscall(SYS_mprotect, p + 1, pg, PROT_READ) < 0 && errno == EINVAL,
          "an unaligned address is EINVAL");
    munmap(r, 4 << 20);
    errno = 0;
    check(mprotect(r, pg, PROT_READ) < 0 && errno == ENOMEM,
          "an unmapped range is ENOMEM");

    // The case all of this exists for: a thread that runs off its stack hits
    // the guard page below it instead of whatever memory is there.
    check(segfaults(overflow_thread, 0), "a thread's stack overflow is SIGSEGV");

    // A memfd mapped private and read-only is the segment's own pages.
    int mfd = memfd_create("abitest", 0);
    ftruncate(mfd, pg);
    char *m = mmap(0, pg, PROT_READ, MAP_PRIVATE, mfd, 0);
    errno = 0;
    check(m != MAP_FAILED && mprotect(m, pg, PROT_READ | PROT_WRITE) < 0 &&
          errno == EACCES, "a private read-only memfd mapping cannot be made writable");
    close(mfd);
    munmap(p, 4 * pg);
}

// --- NX ----------------------------------------------------------------------
//
// One byte of code: `ret`. Called through a pointer, it returns at once where
// the memory may execute, and faults where it may not.
typedef void (*fnptr)(void);
static void run_at(void *p) { ((volatile unsigned char *)p)[0] = 0xc3; ((fnptr)p)(); }
static void run_on_stack(void *a) { (void)a; unsigned char code[16]; run_at(code); }
static void run_on_heap(void *a) { (void)a; run_at(malloc(64)); }

static volatile int handled;
static void on_usr1(int s) { (void)s; handled++; }

static void
test_nx(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    char *d = mmap(0, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(segfaults(run_at, d), "running code in read-write memory is SIGSEGV");
    check(segfaults(run_on_stack, 0), "running code on the stack is SIGSEGV");
    check(segfaults(run_on_heap, 0), "running code on the heap is SIGSEGV");

    char *x = mmap(0, pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(!segfaults(run_at, x), "PROT_EXEC memory runs");
    check(mprotect(d, pg, PROT_READ | PROT_WRITE | PROT_EXEC) == 0 && !segfaults(run_at, d),
          "mprotect(PROT_EXEC) makes memory runnable");
    d[0] = (char)0xc3;
    check(mprotect(d, pg, PROT_READ | PROT_EXEC) == 0 && !segfaults((void (*)(void *))((fnptr)d), 0),
          "read-execute code runs");
    munmap(d, pg);
    munmap(x, pg);

    // A handler returns through musl's restorer now, not code on the stack.
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    raise(SIGUSR1);
    check(handled == 2, "a signal handler runs and returns, twice");
}

// --- socket timeouts -----------------------------------------------------------

static void
test_timeouts(void)
{
    int sv[2];
    char c;
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    struct timeval tv = { 0, 300000 }, got;
    socklen_t gl = sizeof got;
    check(setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0,
          "SO_RCVTIMEO is accepted");
    check(getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &got, &gl) == 0 &&
          got.tv_sec == 0 && got.tv_usec == 300000, "and reads back as set");

    double t0 = secs(CLOCK_MONOTONIC);
    errno = 0;
    ssize_t n = read(sv[0], &c, 1);
    double dt = secs(CLOCK_MONOTONIC) - t0;
    check(n < 0 && errno == EAGAIN, "a read with nothing to read gives up with EAGAIN");
    check(dt >= 0.29 && dt < 0.6, "after the 0.3 s it was given");

    pid_t pid = fork();
    if (pid == 0) {
        usleep(100000);
        write(sv[1], "x", 1);
        _exit(0);
    }
    t0 = secs(CLOCK_MONOTONIC);
    n = read(sv[0], &c, 1);
    dt = secs(CLOCK_MONOTONIC) - t0;
    waitpid(pid, 0, 0);
    check(n == 1 && dt < 0.2, "data arriving first is read at once, not at the deadline");
    close(sv[0]);
    close(sv[1]);

    // The same over TCP, on loopback.
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(18099);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    check(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0, "listen on loopback");
    int cl = socket(AF_INET, SOCK_STREAM, 0);
    check(connect(cl, (struct sockaddr *)&a, sizeof a) == 0, "connect");
    int sc = accept(l, 0, 0);
    tv.tv_usec = 200000;
    check(setsockopt(sc, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0, "SO_RCVTIMEO on TCP");
    t0 = secs(CLOCK_MONOTONIC);
    errno = 0;
    n = recv(sc, &c, 1, 0);
    dt = secs(CLOCK_MONOTONIC) - t0;
    check(n < 0 && errno == EAGAIN && dt >= 0.19 && dt < 0.5, "a TCP read times out too");
    write(cl, "y", 1);
    check(recv(sc, &c, 1, 0) == 1 && c == 'y', "and the connection still works after it");
    close(sc);
    close(cl);
    close(l);
}

// --- utime, madvise, sigaltstack -------------------------------------------------

static volatile int caught_on_altstack;
static char *altstack_base;
static void
on_segv(int s)
{
    (void)s;
    char here;
    caught_on_altstack = &here >= altstack_base && &here < altstack_base + 65536;
    _exit(caught_on_altstack ? 42 : 43);
}
static int deep(int n) { volatile char pad[4096]; pad[0] = (char)n; return deep(n + 1) + pad[0]; }

static void
test_misc(void)
{
    // utimes and utime set the time; they returned 0 and did nothing.
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    close(fd);
    struct timeval tv[2] = { { 1000000000, 0 }, { 1200000000, 0 } };
    struct stat st;
    check(utimes(path, tv) == 0 && stat(path, &st) == 0 && st.st_mtime == 1200000000,
          "utimes sets the modification time");
    struct utimbuf ub = { 1300000000, 1400000000 };
    check(utime(path, &ub) == 0 && stat(path, &st) == 0 && st.st_mtime == 1400000000,
          "utime sets it too");
    unlink(path);

    // MADV_DONTNEED: anonymous memory reads back as zeros afterwards.
    long pg = sysconf(_SC_PAGESIZE);
    char *m = mmap(0, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(m, 0x5a, 4 * pg);
    check(madvise(m + pg, pg, MADV_DONTNEED) == 0, "madvise(MADV_DONTNEED)");
    check(m[pg] == 0 && m[2 * pg - 1] == 0, "the page it named reads back as zeros");
    check(m[0] == 0x5a && m[2 * pg] == 0x5a, "and its neighbours are untouched");
    munmap(m, 4 * pg);

    // sigaltstack: a SIGSEGV handler on the alternate stack survives the
    // overflow of the stack that caused it -- what Rust and Go install it for.
    stack_t ss, old;
    altstack_base = malloc(65536);
    ss.ss_sp = altstack_base; ss.ss_size = 65536; ss.ss_flags = 0;
    check(sigaltstack(&ss, 0) == 0 && sigaltstack(0, &old) == 0 &&
          old.ss_sp == altstack_base && old.ss_size == 65536 && old.ss_flags == 0,
          "sigaltstack stores the stack and reports it back");
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_segv;
        sa.sa_flags = SA_ONSTACK;
        sigaction(SIGSEGV, &sa, 0);
        deep(0);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42,
          "a stack overflow is caught by a handler running on the alternate stack");
}

// A handler that is told where the fault was, opens the page up, and returns:
// the write that faulted runs again and goes through. This is how a JIT or a
// garbage collector uses faults, and it needs the siginfo, the right address,
// and a return to the faulting instruction with every register as it was.
static char *fault_page;
static volatile void *fault_seen;
static void
on_segv_fix(int s, siginfo_t *si, void *uc)
{
    (void)s; (void)uc;
    fault_seen = si->si_addr;
    mprotect(fault_page, 4096, PROT_READ | PROT_WRITE);
}

static void
fault_and_fix(void *a)
{
    (void)a;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv_fix;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    fault_page = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    volatile char *target = fault_page + 123;
    *target = 7;                              // faults; the handler opens the page
    _exit(fault_seen == (void *)(fault_page + 123) && *target == 7 ? 0 : 1);
}

static void
test_fault_handlers(void)
{
    pid_t pid = fork();
    if (pid == 0)
        fault_and_fix(0);
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a SIGSEGV handler gets si_addr, fixes the page, and the write runs again");
}

// sa_mask: while a handler runs, its sa_mask and the signal itself are blocked
// on top of the mask it interrupted; when it returns, that mask is back. The
// kernel used to apply neither, and zsh -- which blocks every signal in its
// handlers -- saw masks Linux never shows, and handed one to its children.
static volatile unsigned long mask_in_handler;
static void
on_usr2(int s)
{
    (void)s;
    sigset_t cur;
    sigprocmask(SIG_SETMASK, 0, &cur);
    mask_in_handler = (sigismember(&cur, SIGUSR2) ? 1 : 0) |
                      (sigismember(&cur, SIGHUP)  ? 2 : 0) |
                      (sigismember(&cur, SIGQUIT) ? 4 : 0);
}

static void
test_sa_mask(void)
{
    struct sigaction sa;
    sigset_t before, after;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr2;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGHUP);
    sigaction(SIGUSR2, &sa, 0);
    sigprocmask(SIG_SETMASK, 0, &before);
    raise(SIGUSR2);
    sigprocmask(SIG_SETMASK, 0, &after);
    check(mask_in_handler == 3,
          "in a handler, the signal and its sa_mask are blocked, and nothing else");
    check(!sigismember(&after, SIGUSR2) && !sigismember(&after, SIGHUP) &&
          sigismember(&after, SIGQUIT) == sigismember(&before, SIGQUIT),
          "after it, the mask is what it was before");
}

// System time: measured now, and it was always 0.
static double
stime_s(void)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

static void
test_stime(void)
{
    static char buf[65536];
    int fd = open("/dev/zero", O_RDONLY);
    double s0 = stime_s(), t0 = secs(CLOCK_MONOTONIC);
    while (secs(CLOCK_MONOTONIC) - t0 < 0.5)
        read(fd, buf, sizeof buf);          // kernel work: copying zeros out
    close(fd);
    double busy = stime_s() - s0;
    check(busy > 0.05, "a loop of syscalls shows up as system time");
    double s1 = stime_s();
    usleep(500000);
    check(stime_s() - s1 < 0.05, "sleeping in a syscall is not system time");
}

int
main(void)
{
    test_positioned_io();
    test_shmctl();
    test_clocks();
    test_uname();
    test_mprotect();
    test_nx();
    test_timeouts();
    test_misc();
    test_fault_handlers();
    test_sa_mask();
    test_stime();
    if (failed) {
        printf("abitest: FAILED\n");
        return 1;
    }
    printf("abitest: all checks passed\n");
    return 0;
}
