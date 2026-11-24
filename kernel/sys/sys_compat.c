// POSIX and Linux-ABI calls that belong nowhere else: uname and the host
// name, resource limits, prctl, the kernel log, getrandom and the like.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "arch/traps.h"
#include "core/proc.h"
#include "arch/x86.h"
#include "core/syscall.h"
#include "uapi/posix.h"
#include "core/uaccess.h"
#include "uapi/errno.h"
#include "core/klog.h"   /* KLOG_BYTES, for syslog(2) action 10 */

extern int linux_syscall_map[];
extern int linux_syscall_map_size;

// enable_linux_abi: switch this process to Linux syscall numbering.
addr_t
sys_enable_linux_abi(void)
{
    myproc()->syscall_map = linux_syscall_map;
    myproc()->map_size    = linux_syscall_map_size;
    return 0;
}

// set_tid_address: musl calls this at startup to register its TID location.
addr_t
sys_set_tid_address(void)
{
    // The word zeroed and woken when this thread exits -- what pthread_join
    // waits on. It used to be *written*, with the tid, which is CHILD_SETTID's
    // job and not this one's.
    addr_t tidp;
    argaddr(0, &tidp);
    myproc()->clear_child_tid = tidp;
    return myproc()->pid;
}

// set_robust_list: robust mutex cleanup on exit — stub.
addr_t sys_set_robust_list(void) { return 0; }

// futex: used by musl for single-threaded lock primitives.
addr_t
sys_futex(void)
{
    addr_t uaddr, utime, uaddr2;
    int op, val, val3;
    argaddr(0, &uaddr);
    argint(1, &op);
    argint(2, &val);
    argaddr(3, &utime);
    argaddr(4, &uaddr2);
    argint(5, &val3);
    return futex_op(uaddr, op, val, utime, uaddr2, val3);
}

// arch_prctl: save FS_BASE for TLS.
addr_t
sys_arch_prctl(void)
{
    int code;
    addr_t addr;
    argint(0, &code);
    argaddr(1, &addr);
    if (code == ARCH_SET_FS) {
        myproc()->fs_base = addr;
        return 0;
    }
    if (code == ARCH_GET_FS) {
        if (put_user(myproc()->fs_base, addr) < 0)
            return -EFAULT;
        return 0;
    }
    return -EINVAL;
}

// Limits are reported, not enforced: everything is unlimited except what the
// kernel actually has a ceiling for. RLIMIT_NOFILE was "unlimited" too, and
// musl turns that into sysconf(_SC_OPEN_MAX) == -1 -- after which zsh decided
// it had no descriptors at all, and `exec {fd}<file` failed on the first try.
#define RLIMIT_NOFILE_ 7

static void
rlimit_of(int resource, struct rlimit *r)
{
    r->rlim_cur = r->rlim_max = (uint64)-1;
    if (resource == RLIMIT_NOFILE_)
        r->rlim_cur = r->rlim_max = NOFILE;
}

addr_t
sys_getrlimit(void)
{
    int resource;
    addr_t rlp;
    struct rlimit rl;
    argint(0, &resource);
    argaddr(1, &rlp);
    rlimit_of(resource, &rl);
    return copy_to_user(rlp, &rl, sizeof(rl)) < 0 ? -1 : 0;
}

addr_t
sys_prlimit(void)
{
    int resource;
    addr_t oldrlp;
    argint(1, &resource);
    argaddr(3, &oldrlp);
    if (oldrlp) {
        struct rlimit rl;
        rlimit_of(resource, &rl);
        if (copy_to_user(oldrlp, &rl, sizeof(rl)) < 0)
            return -EFAULT;
    }
    return 0;
}

// The machine's name, as sethostname and setdomainname leave it. uname used to
// say "schos" whatever anyone asked, and `hostname foo` failed.
static char hostname[65] = "schos";
static char domainname[65] = "(none)";
static struct spinlock utslock;
static int utslock_ready;

static int
set_uts(char *dst)
{
    addr_t namep;
    int len;
    char buf[65];

    argaddr(0, &namep);
    argint(1, &len);
    if (!capable())
        return -EPERM;
    if (len < 0 || len > 64)
        return -EINVAL;
    if (len > 0 && copy_from_user(buf, namep, (uint64)len) < 0)
        return -EFAULT;
    buf[len] = 0;
    if (!utslock_ready) {
        initlock(&utslock, "uts");
        utslock_ready = 1;
    }
    acquire(&utslock);
    memset(dst, 0, 65);
    memmove(dst, buf, len);
    release(&utslock);
    return 0;
}

addr_t sys_sethostname(void)   { return set_uts(hostname); }
addr_t sys_setdomainname(void) { return set_uts(domainname); }

// uname(2).
//
// The release is a Linux one, with SchIFT's own version after it, because that
// is what the programs reading it are asking: "which Linux interfaces may I
// use". It was "0.1.0", which libusb refuses outright (it wants 2.6.32 or
// newer) and which every version check reads as a kernel from before Linux 1.
// FreeBSD's Linux layer answers the same way. 4.19 is the Linux whose headers
// SchOS's own ports are built against (ports/linux-headers), so a program that
// gates a feature on a version sees an old kernel and stays conservative;
// anything newer it wants is found by asking for it, and gets ENOSYS.
#define UTS_RELEASE "4.19.0-schift-" SCHIFT_VERSION
addr_t
sys_uname(void)
{
    struct utsname {
        char sysname[65];
        char nodename[65];
        char release[65];
        char version[65];
        char machine[65];
        char domainname[65];
    };
    addr_t ubuf;
    argaddr(0, &ubuf);
    struct utsname uv, *u = &uv;                // 390 bytes; the stack has 8 KiB
    memset(u, 0, sizeof(*u));
    memmove(u->sysname,    "SchIFT",   7);
    memmove(u->release,    UTS_RELEASE, sizeof(UTS_RELEASE));
    memmove(u->version,    "#1 SMP",   7);
    memmove(u->machine,    "x86_64",   7);
    if (utslock_ready) acquire(&utslock);
    memmove(u->nodename,   hostname,   65);
    memmove(u->domainname, domainname, 65);
    if (utslock_ready) release(&utslock);
    return copy_to_user(ubuf, u, sizeof(*u));
}

// socket/bind/listen/accept/connect live in sys_net.c now that they do
// something.

// syslog(2) -- what `dmesg` actually calls.
//
// This returned 0 for every action, and 0 to action 10 means "the log buffer
// is zero bytes". So `dmesg` printed nothing, on a system whose boot banner
// says *"or dmesg once you are in"* and whose entire quiet-boot design is
// "put the detail in the kernel log and tell them how to read it". The detail
// was there the whole time -- `cat /proc/kmsg` has always worked -- but the
// one command anybody would reach for could not see it.
//
// dmesg does not read /proc/kmsg. It calls klogctl(10) for the buffer size and
// klogctl(3) to read, which is this syscall, and a stub that answers 0 is
// indistinguishable from a machine that logged nothing.
//
// Only the actions that mean something here are implemented. The rest say so
// rather than returning 0: a console log level this kernel does not have is
// not a request that succeeded.
#define SYSLOG_CLOSE        0
#define SYSLOG_OPEN         1
#define SYSLOG_READ         2
#define SYSLOG_READ_ALL     3
#define SYSLOG_CLEAR        5
#define SYSLOG_SIZE_UNREAD  9
#define SYSLOG_SIZE_BUFFER 10

addr_t sys_syslog(void)
{
    int type, len;
    addr_t bufaddr;

    argint(0, &type);
    argaddr(1, &bufaddr);
    argint(2, &len);

    switch (type) {
    case SYSLOG_CLOSE:
    case SYSLOG_OPEN:
        return 0;                       // genuinely nothing to do, as on Linux

    case SYSLOG_SIZE_BUFFER:
        return KLOG_BYTES;

    case SYSLOG_SIZE_UNREAD:
        return (addr_t)klog_len();

    case SYSLOG_READ_ALL: {
        addr_t dst;

        if (len < 0)
            return -EINVAL;
        if (len == 0 || klog_len() == 0)
            return 0;
        argaddr(1, &dst);
        return (addr_t)klog_render_syslog(dst, len);
    }

    // Reading destructively needs a per-reader cursor the ring does not carry,
    // and clearing needs the ring to forget -- which is the one thing it exists
    // not to do, since its whole purpose is surviving the kernel that wrote it.
    case SYSLOG_READ:
    case SYSLOG_CLEAR:
    default:
        return -EINVAL;
    }
}

// getrandom: fill buffer with pseudo-random bytes.
addr_t sys_getrandom(void)
{
    addr_t bufaddr;
    int len, flags;
    argaddr(0, &bufaddr); argint(1, &len); argint(2, &flags);
    if (len <= 0) return 0;
    // From the kernel's generator (ChaCha20, kernel/dev/cdev.c), a block at a
    // time through a kernel buffer. This was an LCG seeded from a pointer and
    // the pid: anyone could work out what a program's "random" key had been.
    char kb[256];
    int done = 0;
    while (done < len) {
        int k = len - done < (int)sizeof kb ? len - done : (int)sizeof kb;
        random_bytes(kb, k);
        if (copy_to_user(bufaddr + done, kb, k) < 0) {
            memset(kb, 0, sizeof kb);
            return done ? done : -EFAULT;
        }
        done += k;
    }
    memset(kb, 0, sizeof kb);
    return len;
}

// pselect6 / ppoll live in sys_poll.c alongside select/poll.

// epoll, eventfd, timerfd and signalfd live in sys_event.c.
