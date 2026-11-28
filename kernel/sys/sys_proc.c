#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "core/hwinfo.h"
#include "arch/mmu.h"
#include "core/proc.h"
#include "dev/swap.h"
#include "arch/x86.h"
#include "core/syscall.h"
#include "uapi/posix.h"
#include "core/uaccess.h"
#include "uapi/errno.h"
#include "dev/acpi.h"
#include "fs/fat.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/buf.h"

addr_t sys_fork(void)      { return fork(); }
addr_t sys_wait(void)      { return wait(); }

// _exit(status)/exit_group(status): the low 8 bits of the argument are what
// wait() reports back through WEXITSTATUS.
addr_t
sys_exit(void)
{
    int code = 0;
    argint(0, &code);
    // Linux's exit is one thread's: pthread_exit, and a thread returning
    // from its start function. The program ends with exit_group -- or here,
    // when the caller is the process leader or the last thread.
    struct proc *p = myproc();
    if (p->tgid != p->pid && proc_thread_count(p->tgid) > 1)
        thread_exit();
    exit(W_EXITCODE(code, 0));
    return 0;
}

addr_t
sys_exit_group(void)
{
    int code = 0;
    argint(0, &code);
    exit(W_EXITCODE(code, 0));
    return 0;
}


addr_t
sys_kill(void)
{
    int pid, sig;
    argint(0, &pid);
    argint(1, &sig);
    if (sig < 0 || sig >= KNSIG)
        return -EINVAL;

    // POSIX target selection:
    //   pid  > 0  -> that process
    //   pid == 0  -> every process in the caller's own group
    //   pid == -1 -> every process we may signal (approximated as our group)
    //   pid  < -1 -> the process group with id -pid
    {
        int r = 0;
        if (pid == 0 || pid == -1)
            r = sigsend_pgrp_user(myproc()->pgid, sig);
        else if (pid < -1)
            r = sigsend_pgrp_user(-pid, sig);
        else
            goto single;
        return r == -2 ? -EPERM : r < 0 ? -ESRCH : 0;
    }
single:
    // sig == 0: existence check only
    if (sig == 0)
        return proc_exists(pid) ? 0 : -ESRCH;

    // Raise the signal for real: pending bit + wakeup, handler delivery on
    // the target's next syscall boundary, default action if unhandled.
    {
        int r = sigsend_user(pid, sig);
        return r == -2 ? -EPERM : r < 0 ? -ESRCH : 0;
    }
}

// Defined with getrusage() further down; wait4() needs it too.
static void rusage_fill(struct rusage *ru, uint64 ut, uint64 st);

// A process is its thread group: getpid is the group's id, gettid the thread's.
addr_t sys_getpid(void)  { return myproc()->tgid; }
addr_t sys_getppid(void) { return myproc()->parent ? myproc()->parent->tgid : 1; }
addr_t sys_gettid(void)  { return myproc()->pid; }

addr_t
sys_waitpid(void)
{
    int pid, options;
    addr_t statusp;
    // status is optional (NULL is standard, valid usage — waitpid(pid, NULL,
    // WNOHANG) — so this must NOT go through argptr(), which rejects a NULL/
    // unmapped pointer outright).
    if (argint(0, &pid) < 0 || argaddr(1, &statusp) < 0 || argint(2, &options) < 0)
        return -1;
    int status;
    int wpid = waitpid(pid, &status, options, 0, 0);
    if (wpid > 0 && statusp)
        put_user(status, statusp);
    return wpid;
}

// wait4(2) -- and its fourth argument is a `struct rusage *`.
//
// It was read off the stack and thrown away. So a caller that passed a buffer
// got it back untouched, and read whatever had been there before: zsh's
// `time` reported 16777216.01s user for every command, which is 2^24 seconds,
// which is uninitialised memory that happened to look like a number. The
// figure did not vary with the workload because it was never written.
//
// wait3() is the same syscall with pid -1, and it is the one shells actually
// call, so this is the path every `time` goes through.
addr_t
sys_wait4(void)
{
    int pid, options;
    addr_t statusp, rup;
    uint64 ut = 0, st = 0;

    argint(0, &pid);
    argaddr(1, &statusp);
    argint(2, &options);
    argaddr(3, &rup);

    int status;
    int wpid = waitpid(pid, &status, options, &ut, &st);
    if (wpid <= 0)
        return wpid;
    if (statusp)
        put_user(status, statusp);
    if (rup) {
        struct rusage ru;
        rusage_fill(&ru, ut, st);
        copy_to_user(rup, &ru, sizeof(ru));
    }
    return wpid;
}

// Capabilities: all of them for root, none for anyone else -- which is what
// the permission checks here amount to. glycin asks before it sandboxes an
// image loader, and stopped at ENOSYS.
addr_t
sys_capget(void)
{
    addr_t hdrp, datap;
    uint32 hdr[2];
    argaddr(0, &hdrp);
    argaddr(1, &datap);
    if (copy_from_user(hdr, hdrp, sizeof(hdr)) < 0)
        return -EFAULT;
    if (hdr[0] != 0x19980330 && hdr[0] != 0x20071026 && hdr[0] != 0x20080522) {
        hdr[0] = 0x20080522;            // the version this kernel speaks
        put_user(hdr[0], hdrp);
        return -EINVAL;
    }
    if (datap == 0)
        return 0;
    int words = hdr[0] == 0x19980330 ? 1 : 2;
    uint32 all = myproc()->euid == 0 ? 0xffffffffu : 0;
    for (int i = 0; i < words; i++) {
        uint32 d[3] = { all, all, 0 };  // effective, permitted, inheritable
        if (copy_to_user(datap + i * sizeof(d), d, sizeof(d)) < 0)
            return -EFAULT;
    }
    return 0;
}

// Dropping capabilities is accepted and changes nothing: there are none to
// drop that the uid does not already decide.
addr_t sys_capset(void) { return 0; }

addr_t
sys_clone(void)
{
    uint64 flags, stack, ptid, ctid, tls;
    argaddr(0, &flags);
    argaddr(1, &stack);
    argaddr(2, &ptid);
    argaddr(3, &ctid);
    argaddr(4, &tls);
    return clone_proc(flags, stack, ptid, ctid, tls);
}

addr_t
sys_sleep(void)
{
    int n;
    uint ticks0;
    if (argint(0, &n) < 0)
        return -1;
    acquire(&tickslock);
    ticks0 = ticks;
    while (ticks - ticks0 < (uint)n) {
        if (myproc()->killed) { release(&tickslock); return -1; }
        sleep(&ticks, &tickslock);
    }
    release(&tickslock);
    return 0;
}

addr_t
sys_uptime(void)
{
    uint xticks;
    acquire(&tickslock);
    xticks = ticks;
    release(&tickslock);
    return xticks;
}

addr_t sys_reboot(void)
{
    if (!capable())
        return -EPERM;
    cprintf("System is rebooting...\n");
    // A stick left mounted should come back readable, and marked clean.
    schfs_ksync_all();
    fat_ksync_all(1);
    // The FADT's reset register first: it is the one the board's designer
    // wired up. Then the PCI reset port and the keyboard controller, which
    // are what nearly every PC has had since there were PCs.
    acpi_reboot();
    outb(0xCF9, 0x06);
    outb(0x64, 0xFE);
    return 0;
}

addr_t sys_shutdown(void)
{
    if (!capable())
        return -EPERM;
    cprintf("System is shutting down...\n");
    // S5, through the firmware's own PM1 registers and its _PTS. The port
    // writes after it are QEMU's, Bochs' and VirtualBox's fixed addresses,
    // kept for a machine whose AML did not load; a real board answers none
    // of them.
    schfs_ksync_all();
    fat_ksync_all(1);
    acpi_poweroff();
    outw(0x604, 0x2000);
    outw(0xB004, 0x2000);
    outw(0x4004, 0x3400);
    return 0;
}

// Linux's reboot(2): the call `reboot -f`, `poweroff -f` and every init make.
// It was missing, so they failed with ENOSYS -- and plain `reboot`, which asks
// process 1 by signal, found a process 1 that ignored it (cmd/schinit now
// answers). The two magic numbers are checked as Linux checks them, so a
// stray call with the wrong arguments does not take the machine down.
#define LINUX_REBOOT_MAGIC1         0xfee1deadU
#define LINUX_REBOOT_MAGIC2         672274793U
#define LINUX_REBOOT_MAGIC2A        85072278U
#define LINUX_REBOOT_MAGIC2B        369367448U
#define LINUX_REBOOT_MAGIC2C        537993216U
#define LINUX_REBOOT_CMD_RESTART    0x01234567U
#define LINUX_REBOOT_CMD_HALT       0xCDEF0123U
#define LINUX_REBOOT_CMD_POWER_OFF  0x4321FEDCU
#define LINUX_REBOOT_CMD_CAD_ON     0x89ABCDEFU
#define LINUX_REBOOT_CMD_CAD_OFF    0x00000000U

addr_t sys_linux_reboot(void)
{
    int m1, m2, cmd;
    argint(0, &m1);
    argint(1, &m2);
    argint(2, &cmd);
    if (!capable())
        return -EPERM;
    if ((uint)m1 != LINUX_REBOOT_MAGIC1 ||
        ((uint)m2 != LINUX_REBOOT_MAGIC2 && (uint)m2 != LINUX_REBOOT_MAGIC2A &&
         (uint)m2 != LINUX_REBOOT_MAGIC2B && (uint)m2 != LINUX_REBOOT_MAGIC2C))
        return -EINVAL;
    switch ((uint)cmd) {
    case LINUX_REBOOT_CMD_RESTART:
        return sys_reboot();
    case LINUX_REBOOT_CMD_HALT:
    case LINUX_REBOOT_CMD_POWER_OFF:
        return sys_shutdown();
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:
        return 0;                   // Ctrl-Alt-Del is the console's, not ours
    default:
        return -EINVAL;
    }
}

// --- Sessions and process groups ---------------------------------------
// Job control is defined entirely in terms of these. They used to be stubs
// returning the caller's own pid, which made every process look like its own
// group leader and left a shell's wait loop unable to make progress.

addr_t sys_setsid(void) { return proc_setsid(); }

addr_t
sys_getsid(void)
{
    int pid;
    argint(0, &pid);
    if (pid == 0 || pid == myproc()->pid)
        return myproc()->sid;
    return proc_exists(pid) ? (addr_t)myproc()->sid : (addr_t)-ESRCH;
}

addr_t
sys_getpgid(void)
{
    int pid;
    argint(0, &pid);
    if (pid == 0 || pid == myproc()->pid)
        return myproc()->pgid;
    int g = proc_pgid(pid);
    return g < 0 ? (addr_t)-ESRCH : (addr_t)g;
}

addr_t
sys_setpgid(void)
{
    int pid, pgid;
    argint(0, &pid);
    argint(1, &pgid);
    return proc_setpgid(pid, pgid);
}

addr_t sys_getpgrp(void) { return myproc()->pgid; }

// --- User and group identity -------------------------------------------
// Tracked for real now. Nothing *enforces* permissions with these yet -- the
// on-disk format has no owner field until SchFS -- but they are no longer
// invented, so getuid() after setuid() reports what actually happened.

addr_t sys_getuid(void)  { return myproc()->uid;  }
addr_t sys_geteuid(void) { return myproc()->euid; }
addr_t sys_getgid(void)  { return myproc()->gid;  }
addr_t sys_getegid(void) { return myproc()->egid; }

// Privileged (euid 0) callers may set any id; an unprivileged caller may only
// switch between its real and saved ids. Standard POSIX rule.
addr_t
sys_setuid(void)
{
    int uid;
    argint(0, &uid);
    if (uid < 0)
        return -EINVAL;
    if (myproc()->euid == 0) {
        myproc()->uid = myproc()->euid = myproc()->suid = (uint)uid;
        return 0;
    }
    if ((uint)uid != myproc()->uid && (uint)uid != myproc()->suid)
        return -EPERM;
    myproc()->euid = (uint)uid;
    return 0;
}

addr_t
sys_setgid(void)
{
    int gid;
    argint(0, &gid);
    if (gid < 0)
        return -EINVAL;
    if (myproc()->euid == 0) {
        myproc()->gid = myproc()->egid = myproc()->sgid = (uint)gid;
        return 0;
    }
    if ((uint)gid != myproc()->gid && (uint)gid != myproc()->sgid)
        return -EPERM;
    myproc()->egid = (uint)gid;
    return 0;
}

addr_t sys_umask(void)
{
    int mask;
    argint(0, &mask);
    uint old = myproc()->umask;
    myproc()->umask = (uint)mask & 0777;
    return old;
}

addr_t
sys_setreuid(void)
{
    int ruid, euid;
    struct proc *p = myproc();
    argint(0, &ruid); argint(1, &euid);
    if (p->euid != 0) {
        if (ruid >= 0 && (uint)ruid != p->uid && (uint)ruid != p->euid)
            return -EPERM;
        if (euid >= 0 && (uint)euid != p->uid && (uint)euid != p->euid &&
            (uint)euid != p->suid)
            return -EPERM;
    }
    if (ruid >= 0 || (euid >= 0 && (uint)euid != p->uid))
        p->suid = euid >= 0 ? (uint)euid : p->euid;
    if (ruid >= 0) p->uid  = (uint)ruid;
    if (euid >= 0) p->euid = (uint)euid;
    return 0;
}

addr_t
sys_setregid(void)
{
    int rgid, egid;
    struct proc *p = myproc();
    argint(0, &rgid); argint(1, &egid);
    if (p->euid != 0) {
        if (rgid >= 0 && (uint)rgid != p->gid && (uint)rgid != p->egid)
            return -EPERM;
        if (egid >= 0 && (uint)egid != p->gid && (uint)egid != p->egid &&
            (uint)egid != p->sgid)
            return -EPERM;
    }
    if (rgid >= 0 || (egid >= 0 && (uint)egid != p->gid))
        p->sgid = egid >= 0 ? (uint)egid : p->egid;
    if (rgid >= 0) p->gid  = (uint)rgid;
    if (egid >= 0) p->egid = (uint)egid;
    return 0;
}

addr_t
sys_setresuid(void)
{
    int r, e, sv;
    struct proc *p = myproc();
    argint(0, &r); argint(1, &e); argint(2, &sv);
    // Unprivileged, each id may be set only to one the process already has.
    if (p->euid != 0) {
        int ids[3] = { r, e, sv };
        for (int i = 0; i < 3; i++)
            if (ids[i] >= 0 && (uint)ids[i] != p->uid &&
                (uint)ids[i] != p->euid && (uint)ids[i] != p->suid)
                return -EPERM;
    }
    if (r  >= 0) p->uid  = (uint)r;
    if (e  >= 0) p->euid = (uint)e;
    if (sv >= 0) p->suid = (uint)sv;
    return 0;
}

addr_t
sys_setresgid(void)
{
    int r, e, sv;
    struct proc *p = myproc();
    argint(0, &r); argint(1, &e); argint(2, &sv);
    if (p->euid != 0) {
        int ids[3] = { r, e, sv };
        for (int i = 0; i < 3; i++)
            if (ids[i] >= 0 && (uint)ids[i] != p->gid &&
                (uint)ids[i] != p->egid && (uint)ids[i] != p->sgid)
                return -EPERM;
    }
    if (r  >= 0) p->gid  = (uint)r;
    if (e  >= 0) p->egid = (uint)e;
    if (sv >= 0) p->sgid = (uint)sv;
    return 0;
}

// Linux-specific; the fs id follows the effective id here.
addr_t sys_setfsuid(void) { return myproc()->euid; }
addr_t sys_setfsgid(void) { return myproc()->egid; }

addr_t
sys_getresuid(void)
{
    addr_t rp, ep, sp;
    argaddr(0, &rp); argaddr(1, &ep); argaddr(2, &sp);
    if (rp) put_user(myproc()->uid,  rp);
    if (ep) put_user(myproc()->euid, ep);
    if (sp) put_user(myproc()->suid, sp);
    return 0;
}

addr_t
sys_getresgid(void)
{
    addr_t rp, ep, sp;
    argaddr(0, &rp); argaddr(1, &ep); argaddr(2, &sp);
    if (rp) put_user(myproc()->gid,  rp);
    if (ep) put_user(myproc()->egid, ep);
    if (sp) put_user(myproc()->sgid, sp);
    return 0;
}

addr_t sys_getgroups(void)
{
    int size;
    addr_t list;
    struct proc *p = myproc();
    argint(0, &size);
    argaddr(1, &list);
    if (size < 0)
        return -EINVAL;
    if (size == 0)
        return p->ngroups;            // how many there are
    if (size < p->ngroups)
        return -EINVAL;
    if (p->ngroups && copy_to_user(list, p->groups, p->ngroups * sizeof(uint)) < 0)
        return -EFAULT;
    return p->ngroups;
}

addr_t sys_setgroups(void)
{
    int size;
    addr_t list;
    uint tmp[NGROUPS_MAX];
    struct proc *p = myproc();
    argint(0, &size);
    argaddr(1, &list);
    if (p->euid != 0)
        return -EPERM;
    if (size < 0 || size > NGROUPS_MAX)
        return -EINVAL;
    if (size && copy_from_user(tmp, list, size * sizeof(uint)) < 0)
        return -EFAULT;
    p->ngroups = size;
    memmove(p->groups, tmp, size * sizeof(uint));
    return 0;
}

// --- Process/scheduling extensions ---

// A real yield. It returned 0 without giving anything up, which cost nothing
// while every timer tick was a yield anyway; with the fair scheduler a tick
// only preempts once the slice is spent, so a spin-and-yield loop (musl's
// locks, a polling driver in userland) would hold the CPU for all of it.
addr_t sys_sched_yield(void) { yield(); return 0; }

// Every processor that started, since nothing here pins a process anywhere.
//
// This wrote "CPU 0" and returned 0 -- and the return value is the number of
// bytes of mask the kernel wrote, which musl uses to clear the rest. Zero
// meant all of it, so the mask came back empty and nproc, make -j and every
// thread pool sized from sysconf(_SC_NPROCESSORS_ONLN) saw one processor.
addr_t sys_sched_getaffinity(void)
{
    int pid, cpusetsize;
    addr_t maskp;
    uchar m[(NCPU + 63) / 64 * 8];
    argint(0, &pid); argint(1, &cpusetsize); argaddr(2, &maskp);
    if (cpusetsize < (int)sizeof m || (cpusetsize & 7))
        return -EINVAL;
    memset(m, 0, sizeof m);
    for (int i = 0; i < ncpu && i < NCPU; i++)
        if (cpus[i].started)
            m[i / 8] |= 1 << (i % 8);
    if (copy_to_user(maskp, m, sizeof m) < 0)
        return -EFAULT;
    return sizeof m;
}
addr_t sys_sched_setaffinity(void) { return 0; }

addr_t sys_prctl(void)
{
    int op;
    addr_t arg2;
    argint(0, &op);
    argaddr(1, &arg2);
    if (op == PR_SET_NAME) {
        char *name;
        if (argstr(1, &name) < 0) return -1;
        safestrcpy(myproc()->name, name, sizeof(myproc()->name));
        return 0;
    }
    if (op == PR_GET_NAME) {
        char buf[16];
        safestrcpy(buf, myproc()->name, 16);
        return copy_to_user(arg2, buf, 16);
    }
    return 0; // all other prctl ops: silently succeed
}

addr_t sys_tgkill(void)
{
    int tgid, tid, sig;
    argint(0, &tgid); argint(1, &tid); argint(2, &sig);
    // To one thread: musl's pthread_kill, and raise(), which is tgkill on
    // the calling thread.
    if (tid <= 0 || sig < 0 || sig >= KNSIG) return -EINVAL;
    if (sig == 0) return proc_exists(tid) ? 0 : -ESRCH;
    {
        int r = sigsend_user(tid, sig);
        return r == -2 ? -EPERM : r < 0 ? -ESRCH : 0;
    }
}

addr_t sys_tkill(void)
{
    int tid, sig;
    argint(0, &tid); argint(1, &sig);
    if (tid <= 0 || sig < 0 || sig >= KNSIG) return -EINVAL;
    if (sig == 0) return proc_exists(tid) ? 0 : -ESRCH;
    {
        int r = sigsend_user(tid, sig);
        return r == -2 ? -EPERM : r < 0 ? -ESRCH : 0;
    }
}

addr_t sys_pause(void)
{
    // Sleep until next timer tick and return -EINTR (no real signal delivery).
    acquire(&tickslock);
    uint t0 = ticks;
    while (ticks == t0 && !myproc()->killed)
        sleep(&ticks, &tickslock);
    release(&tickslock);
    return -EINTR;
}

// getrusage(2).
//
// This used to ignore `who` entirely and report the machine's *uptime* as the
// caller's user time. Every process of every age answered with the same
// number, and RUSAGE_CHILDREN answered with it too -- so a shell timing a
// command got the age of the machine, and `time` on a pipeline was
// meaningless rather than merely imprecise.
//
// Ticks, converted at the boundary. The kernel counts whole timer ticks
// because that is what the sampling gives it; microseconds are what the
// interface asks for, so the multiply happens here rather than pretending to a
// resolution the counter does not have.
static void
rusage_fill(struct rusage *ru, uint64 ut, uint64 st)
{
    memset(ru, 0, sizeof(*ru));
    ru->ru_utime.tv_sec  = (long)(ut / HZ);
    ru->ru_utime.tv_usec = (long)((ut % HZ) * (1000000 / HZ));
    ru->ru_stime.tv_sec  = (long)(st / HZ);
    ru->ru_stime.tv_usec = (long)((st % HZ) * (1000000 / HZ));
}

addr_t sys_getrusage(void)
{
    int who;
    addr_t rup;
    struct rusage ru;
    argint(0, &who);
    argaddr(1, &rup);

    switch (who) {
    case RUSAGE_SELF:
        rusage_fill(&ru, myproc()->utime, myproc()->stime);
        return copy_to_user(rup, &ru, sizeof(ru));
    case RUSAGE_CHILDREN:
        rusage_fill(&ru, myproc()->cutime, myproc()->cstime);
        return copy_to_user(rup, &ru, sizeof(ru));
    default:
        // RUSAGE_THREAD is -1 and would be RUSAGE_SELF here, since a process
        // has exactly one thread. It is refused rather than aliased: answering
        // it would imply threads exist.
        return -EINVAL;
    }
}

addr_t sys_times(void)
{
    addr_t bufaddr;
    argaddr(0, &bufaddr);
    // The tms fields are in clock ticks, which is what the kernel counts, so
    // this one needs no conversion -- USER_HZ and HZ are both 100. They used
    // to be memset to zero, which is why `times()` agreed with nothing.
    if (bufaddr) {
        struct tms t;
        t.tms_utime  = (long)myproc()->utime;
        t.tms_stime  = (long)myproc()->stime;
        t.tms_cutime = (long)myproc()->cutime;
        t.tms_cstime = (long)myproc()->cstime;
        if (copy_to_user(bufaddr, &t, sizeof(t)) < 0)
            return -EFAULT;
    }
    // USER_HZ units, measured from the TSC.
    //
    // musl answers sysconf(_SC_CLK_TCK) with 100 unconditionally, so a shell's
    // `time` builtin divides whatever this returns by 100. Deriving it from
    // the tick count made `time` under-report whenever ticks were being lost
    // -- which is how a 20-second command came to print 3.12s.
    uint64 tsec, tusec;
    monotonic(&tsec, &tusec);
    return (addr_t)(tsec * USER_HZ + (tusec * USER_HZ) / 1000000);
}

addr_t sys_sysinfo(void)
{
    addr_t bufaddr;
    argaddr(0, &bufaddr);
    struct sysinfo siv, *si = &siv;
    memset(si, 0, sizeof(*si));
    // TSC, like everything else that reports elapsed time.
    uint64 upsec, upusec;
    monotonic(&upsec, &upusec);
    si->uptime    = (long)upsec;
    // Real values: the RAM the page allocator was given, and how much of it is
    // still on the free list. These used to be the constants 256MB/128MB, and
    // then PHYSTOP, an address, which counted the PCI hole as memory.
    si->totalram  = ram_total_bytes();
    si->freeram   = kalloc_free_bytes();
    // The buffer cache, so free(1) does not count it as used by nothing.
    uint nbuf, maxbuf;
    bcache_size(&nbuf, &maxbuf);
    si->bufferram = (uint64)nbuf * BSIZE;
    // Swap areas that are on (kernel/core/swap.c): free(1) and top read these.
    uint64 swt, swf;
    swap_totals(&swt, &swf);
    si->totalswap = swt * 1024;
    si->freeswap  = swf * 1024;
    si->mem_unit  = 1;
    si->procs     = (uint16)proc_num();
    return copy_to_user(bufaddr, si, sizeof(*si));
}

addr_t sys_waitid(void)
{
    // Simplified: wait for any child, ignore idtype/id/options.
    int wpid = wait();
    if (wpid < 0) return -ECHILD;
    // siginfo_t pointer (arg 2) — zero-fill if provided.
    addr_t infop;
    argaddr(2, &infop);
    if (infop) {
        char zero[128];                 // sizeof(siginfo_t)
        memset(zero, 0, sizeof zero);
        if (copy_to_user(infop, zero, sizeof zero) < 0)
            return -EFAULT;
    }
    return 0;
}
