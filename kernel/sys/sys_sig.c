#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/proc.h"
#include "arch/x86.h"
#include "core/syscall.h"
#include "core/uaccess.h"
#include "uapi/errno.h"

#define SA_ONSTACK 0x08000000   // Linux's: run the handler on the sigaltstack()
#define SA_SIGINFO 0x00000004   // the handler takes (sig, siginfo_t *, ucontext_t *)
#define SA_NODEFER 0x40000000   // do not block the signal itself while its handler runs

// Linux x86-64's siginfo_t (128 bytes) and the part of ucontext_t a handler
// reads: uc_stack at 16, the general registers at 40 in REG_* order, the
// signal mask at 296. The whole structure is under 1 KB; 1 KB is reserved.
#define SIGFRAME_INFO 128
#define SIGFRAME_UC   1024
static void
build_sigframe(struct proc *p, struct trapframe *tf, int sig, uint8 *info, uint8 *uc)
{
    memset(info, 0, SIGFRAME_INFO);
    memset(uc, 0, SIGFRAME_UC);
    *(int *)(info + 0) = sig;                       // si_signo
    if (p->fault_sig == sig) {
        // SEGV_MAPERR (1) for an address nothing is mapped at, SEGV_ACCERR (2)
        // for one the access was not allowed to: the present bit says which.
        // The same codes are right enough for SIGBUS, SIGFPE and SIGILL here.
        *(int *)(info + 8) = (p->fault_err & 1) ? 2 : 1;   // si_code
        *(uint64 *)(info + 16) = p->fault_addr;            // si_addr
    } else {
        *(int *)(info + 8) = 0;                     // SI_USER: sent, not a fault
    }
    *(uint64 *)(uc + 16) = p->altstack_sp;          // uc_stack
    *(int *)(uc + 24) = p->altstack_size ? 0 : 2;   // SS_DISABLE when none
    *(uint64 *)(uc + 32) = p->altstack_size;
    uint64 *g = (uint64 *)(uc + 40);                // uc_mcontext.gregs
    g[0] = tf->r8;  g[1] = tf->r9;  g[2] = tf->r10; g[3] = tf->r11;
    g[4] = tf->r12; g[5] = tf->r13; g[6] = tf->r14; g[7] = tf->r15;
    g[8] = tf->rdi; g[9] = tf->rsi; g[10] = tf->rbp; g[11] = tf->rbx;
    g[12] = tf->rdx; g[13] = tf->rax; g[14] = tf->rcx; g[15] = tf->rsp;
    g[16] = tf->rip; g[17] = tf->rflags; g[18] = tf->cs;
    g[19] = p->fault_sig == sig ? p->fault_err : 0;
    g[20] = p->fault_sig == sig ? tf->trapno : 0;
    g[21] = p->signal_mask >> 1;                    // oldmask, Linux's bit order
    g[22] = p->fault_sig == sig ? p->fault_addr : 0;   // cr2
    *(uint64 *)(uc + 296) = p->signal_mask >> 1;    // uc_sigmask
}
#include "uapi/posix.h"   /* SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK, signal numbers */

// Linux sigset_t puts signal N at bit N-1; kernel-internal masks
// (pending_signals / signal_mask / deliver_signals) put signal N at bit N.
// Convert at the user boundary — storing user sets raw silently shifted
// every mask by one signal (blocking SIGCHLD actually blocked SIGCONT),
// which let mksh's SIGCHLD handler run inside the very critical sections
// sigprocmask() was guarding, wrecking its job table.
static uint64 sigset_from_user(uint64 uset) { return uset << 1; }
static uint64 sigset_to_user(uint64 kset)   { return kset >> 1; }

addr_t
sys_sigfillset(void)
{
    addr_t setp;
    argaddr(0, &setp);
    uint64 all = ~0ULL;
    return copy_to_user(setp, &all, sizeof(all)) < 0 ? -1 : 0;
}

addr_t
sys_sigprocmask(void)
{
    int how;
    addr_t setp, oldsetp;
    argint(0, &how);
    argaddr(1, &setp);
    argaddr(2, &oldsetp);

    // The new set is read before the old one is written: POSIX lets both
    // point at the same buffer, and writing first replaced the set being
    // installed with the mask it was meant to replace. And a set that cannot
    // be read is EFAULT -- it was skipped and the call still said 0, so a
    // mask change that never happened looked like one that had.
    uint64 uset = 0, old = sigset_to_user(myproc()->signal_mask);
    if (setp && copy_from_user(&uset, setp, sizeof(uset)) < 0)
        return -EFAULT;
    if (setp && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK)
        return -EINVAL;
    if (oldsetp && put_user(old, oldsetp) < 0)
        return -EFAULT;
    if (setp) {
        uint64 set = sigset_from_user(uset);
        if (how == SIG_BLOCK)        myproc()->signal_mask |= set;
        else if (how == SIG_UNBLOCK) myproc()->signal_mask &= ~set;
        else                         myproc()->signal_mask  = set;
    }
    return 0;
}

addr_t
sys_sigwait(void)
{
    addr_t setp, sigp;
    uint64 uset;
    int got = -1;
    argaddr(0, &setp);
    argaddr(1, &sigp);
    if (copy_from_user(&uset, setp, sizeof(uset)) < 0 || !sigp)
        return -1;
    uint64 set = sigset_from_user(uset);
    acquire(&tickslock);
    while (!(myproc()->pending_signals & set)) {
        if (myproc()->killed) { release(&tickslock); return -1; }
        sleep(myproc(), &tickslock);
    }
    for (int i = 0; i < 64; i++) {
        if ((myproc()->pending_signals & set) & (1ULL << i)) {
            myproc()->pending_signals &= ~(1ULL << i);
            got = i;
            break;
        }
    }
    release(&tickslock);
    // Copied out after the lock: copying may fault a page in, which may sleep.
    return copy_to_user(sigp, &got, sizeof(got)) < 0 ? -1 : 0;
}

// The native musl hands over its own struct sigaction (musl 1.2.5 signal.h):
// sa_handler at 0, a 128-byte sigset_t, sa_flags (4 bytes) at 136, then
// sa_restorer at 144.
//
// A Linux-ABI process does not. Its musl converts to the kernel's
// k_sigaction first -- handler at 0, flags at 8, restorer at 16, mask at 24,
// thirty-two bytes in all -- and this used the native offsets for both, so
// every Alpine program that asked for the old action had 8 bytes written 112
// bytes past the end of the struct, into whatever its stack held there.
#define SA_HANDLER_OFF 0
#define SA_FLAGS_OFF(p)    ((p)->syscall_map ? 8 : 136)
#define SA_RESTORER_OFF(p) ((p)->syscall_map ? 16 : 144)
// sa_mask: 8 bytes at 24 in Linux's k_sigaction; at 8 in the native struct.
#define SA_MASK_OFF(p)     ((p)->syscall_map ? 24 : 8)

// rt_sigaction: store the handler + restorer so deliver_signals() (called
// from syscall()'s tail, kernel/sys/syscall.c) can actually jump to user
// code instead of silently doing nothing. sig 0 is invalid (matches
// sigaction(2)); we don't validate against NSIG beyond our own array size.
//
// User accesses go through copy_from_user/put_user (uaccess.h), which are
// page-safe. An earlier version bulk-copied the ~152-byte struct through a
// single uva2ka() translation of its start address; when the user's
// act/oldact pointer landed close enough to a page boundary, the write ran
// past the mapped page into an unrelated physical page, silently crashing
// every freshly exec'd /bin/sh (mksh calls sigaction() during startup).
addr_t
sys_rt_sigaction(void)
{
    int sig;
    addr_t actp, oldactp;
    argint(0, &sig);
    argaddr(1, &actp);
    argaddr(2, &oldactp);
    if (sig <= 0 || sig >= KNSIG) return -EINVAL;

    struct proc *p = myproc();
    if (oldactp) {
        put_user(p->sighand->handler[sig], oldactp + SA_HANDLER_OFF);
        put_user(p->sighand->restorer[sig], oldactp + SA_RESTORER_OFF(p));
        uint64 om = sigset_to_user(p->sighand->mask[sig]);
        put_user(om, oldactp + SA_MASK_OFF(p));
        if (p->syscall_map) {
            put_user(p->sighand->flags[sig], oldactp + SA_FLAGS_OFF(p));
        } else {
            uint32 fl = (uint32)p->sighand->flags[sig];
            put_user(fl, oldactp + SA_FLAGS_OFF(p));
        }
    }
    if (actp) {
        uint64 h, r, um = 0, fl = 0;
        if (copy_from_user(&h, actp + SA_HANDLER_OFF, sizeof(h)) < 0 ||
            copy_from_user(&r, actp + SA_RESTORER_OFF(p), sizeof(r)) < 0 ||
            copy_from_user(&um, actp + SA_MASK_OFF(p), sizeof(um)) < 0 ||
            copy_from_user(&fl, actp + SA_FLAGS_OFF(p),
                           p->syscall_map ? 8 : 4) < 0)
            return -EFAULT;
        // SIGKILL and SIGSTOP cannot be caught or ignored.
        if (sig == SIGKILL || sig == SIGSTOP)
            return -EINVAL;
        p->sighand->handler[sig] = h;
        p->sighand->restorer[sig] = r;
        p->sighand->flags[sig] = fl;
        // The handler's sa_mask, blocked while it runs. SIGKILL and SIGSTOP
        // cannot be blocked, by this or anything else.
        p->sighand->mask[sig] = sigset_from_user(um) & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    }
    return 0;
}

// rt_sigreturn: entered via `syscall` (rax=15) from musl's __restore_rt
// trampoline, which is exactly what we set as the manufactured return
// address in deliver_signals() below — the handler function's own `ret`
// lands here once it's done. Restore the trapframe deliver_signals()
// stashed before redirecting to the handler, so syscall()'s normal
// sysretq path resumes the interrupted code exactly where it left off.
addr_t
sys_rt_sigreturn(void)
{
    addr_t saved_rax = myproc()->saved_sigtf.rax;
    struct trapframe *tf = myproc()->tf;
    *tf = myproc()->saved_sigtf;
    // The handler's ucontext, which it may have changed. Only the general
    // registers and the arithmetic flags are taken; the rest of rflags and
    // the segments stay what the kernel saved. A frame that came from a
    // syscall leaves by sysretq, which takes rip from rcx, so rcx follows rip.
    if (myproc()->sigframe_uc) {
        uint64 g[18];
        if (copyin(myproc()->pgdir, myproc()->sigframe_uc + 40, g, sizeof g) >= 0) {
            tf->r8 = g[0];   tf->r9 = g[1];   tf->r10 = g[2];  tf->r11 = g[3];
            tf->r12 = g[4];  tf->r13 = g[5];  tf->r14 = g[6];  tf->r15 = g[7];
            tf->rdi = g[8];  tf->rsi = g[9];  tf->rbp = g[10]; tf->rbx = g[11];
            tf->rdx = g[12]; tf->rax = g[13]; tf->rsp = g[15]; tf->rip = g[16];
            tf->rflags = (tf->rflags & ~0xDD5ULL) | (g[17] & 0xDD5ULL);
            tf->rcx = tf->cs == 0 ? tf->rip : g[14];
            saved_rax = tf->rax;
        }
        myproc()->sigframe_uc = 0;
    }
    fxrstor(myproc()->sigfpu);      // what the interrupted code had
    myproc()->in_signal = 0;
    // If this handler interrupted a sigsuspend(), put its pre-suspend
    // signal mask back now that the handler has finished.
    // The mask from before the handler ran: sigsuspend's saved one when the
    // handler interrupted a sigsuspend, otherwise the one delivery saved.
    if (myproc()->sigsusp_active) {
        myproc()->signal_mask = myproc()->sigsusp_oldmask;
        myproc()->sigsusp_active = 0;
    } else {
        myproc()->signal_mask = myproc()->handler_oldmask;
    }
    // syscall() does `tf->rax = <our return value>` right after this
    // returns — hand back the already-restored rax so that assignment is
    // a harmless no-op instead of clobbering what we just restored.
    return saved_rax;
}

// Called from syscall()'s tail (kernel/sys/syscall.c), right before
// returning to user mode, for every syscall a process makes (this is the
// only "check point" we have without also hooking the interrupt-return
// path in trap.c — sufficient for what actually needed this: a process
// blocked in a syscall, like sigsuspend(), waiting for its own next
// syscall return to notice a signal arrived).
//
// If there's a pending, unblocked signal with a registered handler,
// redirect tf to it: rdi = signal number (SysV ABI first arg), rip =
// handler.
//
// The return address (what the handler's own `ret` lands on) can't be
// sig_restorer[sig] — this musl build has no SA_RESTORER defined at all
// (checked: not defined anywhere in musl 1.2.5), so sigaction() never
// fills it in; it's always 0. Pushing 0 as a return address is exactly
// what crashed every mksh instance the first time a signal was ever
// actually delivered (handler ran, `ret` jumped to address 0). Instead,
// inject a tiny trampoline directly onto the user's own stack — 7 bytes
// of machine code for `mov eax, 15; syscall` (rt_sigreturn) — below the
// current stack pointer (clear of the SysV red zone) and point the
// return address at that, the standard way a kernel supplies sigreturn
// when the C library doesn't hand it one itself.
void
deliver_signals(struct trapframe *tf)
{
    if (myproc()->in_signal) return; // no nested delivery
    uint64 deliverable = myproc()->pending_signals & ~myproc()->signal_mask;
    if (!deliverable) goto no_handler;

    for (int sig = 1; sig < KNSIG; sig++) {
        if (!(deliverable & (1ULL << sig))) continue;

        // SIG_DFL is 0 and SIG_IGN is 1 -- neither is an address to jump to.
        //
        // Only the 0 case was checked here. A process that had asked to
        // ignore a signal got its handler "called" at address 1, which is a
        // page fault at rip=0x1 and a dead process. Nothing sent SIGPIPE
        // until pipes learned to, at which point every shell that ignores
        // SIGPIPE -- which is every shell -- died the first time a pipeline
        // ended early. `cat big | head -c 5` was enough.
        //
        // The default action for a signal with no handler has already been
        // applied by sigsend(); all that is left here is to stop it being
        // pending, which the old `continue` never did, so an ignored signal
        // was re-examined on the way out of every syscall forever after.
        //
        // Except for a signal that was blocked when it arrived: sigsend()
        // left it pending without acting, and now that it is deliverable its
        // default action happens here.
        // SIGSTOP cannot be caught or ignored; the other three stop only by
        // default. Stopped here and resumed here, by SIGCONT or SIGKILL.
        if (sig == SIGSTOP ||
            (sig_default_stops(sig) && myproc()->sighand->handler[sig] == 0)) {
            myproc()->pending_signals &= ~(1ULL << sig);
            proc_stop(sig);
            if (myproc()->killed)
                exit(W_EXITCODE(0, myproc()->killsig ? myproc()->killsig : SIGKILL));
            continue;
        }
        if (myproc()->sighand->handler[sig] <= 1) {
            myproc()->pending_signals &= ~(1ULL << sig);
            if (myproc()->sighand->handler[sig] == 0 && sig_default_kills(sig)) {
                myproc()->killed = 1;
                if (myproc()->killsig == 0)
                    myproc()->killsig = sig;
            }
            continue;
        }

        // SA_ONSTACK: the handler runs on the alternate stack when there is
        // one and the thread is not already on it -- which is the only way a
        // handler can run at all after the thread's own stack has overflowed
        // into its guard page.
        uint64 base = tf->rsp;
        struct proc *me = myproc();
        if ((me->sighand->flags[sig] & SA_ONSTACK) && me->altstack_size &&
            !(tf->rsp > me->altstack_sp && tf->rsp <= me->altstack_sp + me->altstack_size))
            base = me->altstack_sp + me->altstack_size;
        // SA_SIGINFO: the siginfo and the ucontext go first, past the red
        // zone, and the return address below them.
        int with_info = (me->sighand->flags[sig] & SA_SIGINFO) != 0;
        uint64 frame = 0;
        if (with_info) {
            frame = (base - 128 - SIGFRAME_UC - SIGFRAME_INFO) & ~0xFULL;
            base = frame;
        }
        uint64 tramp_addr = (base - 256) & ~0xFULL;
        uint64 sp = tramp_addr - 8;

        // The handler returns into the C library's restorer when it gave one.
        // musl always does -- its sigaction() sets SA_RESTORER and points it
        // at __restore_rt, which is `mov $15, %eax; syscall`, the code below.
        // (SA_RESTORER is in musl's internal ksigaction.h, not its public
        // headers, which is why this was once believed never to be set.)
        // Since the stack stopped being executable that is not a nicety: code
        // written onto an NX stack cannot run. Linux has no stack trampoline
        // on x86-64 at all; the native ABI's programs still need this one.
        uint64 restorer = myproc()->sighand->restorer[sig];
        // A native program may give one too, by setting SA_RESTORER (a
        // thread on a stack that is not executable needs to).
        if (restorer > 1 && (myproc()->syscall_map ||
                             (myproc()->sighand->flags[sig] & 0x04000000))) {
            if (copy_to_user(sp, &restorer, 8) < 0) continue;
            goto frame_ready;
        }
        uint8 tramp[7];

        // The return trampoline: `mov eax, <rt_sigreturn> ; syscall`.
        //
        // **Which number depends on the process's ABI**, and it used to be
        // hardcoded to 15. Fifteen is Linux's rt_sigreturn, which is right for
        // anything musl-linked -- every port, and the shells. It is *native*
        // syscall 15 for a first-party binary, and native 15 is `open`. So a
        // handler in any cmd/ program ran, returned into the trampoline, called
        // open() with the handler's leftover registers as arguments, got
        // -ENOENT, and carried on executing the bytes after the trampoline --
        // which are stack, not code.
        //
        // See table.inc: SYSCALL(97, 15, rt_sigreturn). syscall_map is the
        // thing that says which numbering this process speaks.
        uint32 sret = myproc()->syscall_map ? 15 : SYS_rt_sigreturn;
        tramp[0] = 0xb8;                            // mov eax, imm32
        tramp[1] = (uint8)(sret      );
        tramp[2] = (uint8)(sret >>  8);
        tramp[3] = (uint8)(sret >> 16);
        tramp[4] = (uint8)(sret >> 24);
        tramp[5] = 0x0f; tramp[6] = 0x05;           // syscall
        // Can't deliver safely: try another pending signal.
        if (copy_to_user(tramp_addr, tramp, sizeof tramp) < 0 ||
            copy_to_user(sp, &tramp_addr, 8) < 0)
            continue;
    frame_ready:
        if (with_info) {
            // Built in a page of its own: 1 KB is too much for the kernel
            // stack, and a static buffer would be shared by every CPU.
            uint8 *pg = (uint8 *)kalloc();
            if (!pg)
                continue;
            build_sigframe(me, tf, sig, pg + SIGFRAME_UC, pg);
            int bad = copy_to_user(frame, pg, SIGFRAME_UC) < 0 ||
                      copy_to_user(frame + SIGFRAME_UC, pg + SIGFRAME_UC, SIGFRAME_INFO) < 0;
            kfree((char *)pg);
            if (bad)
                continue;
        }
        if (me->fault_sig == sig)
            me->fault_sig = 0;

        myproc()->pending_signals &= ~(1ULL << sig);
        myproc()->saved_sigtf = *tf;
        me->sigframe_uc = with_info ? frame : 0;
        // The handler is free to use %xmm; the code it interrupted had values
        // there. Put back by rt_sigreturn.
        fxsave(myproc()->sigfpu);
        myproc()->in_signal = 1;
        // While the handler runs: its sa_mask, and the signal itself unless it
        // asked for SA_NODEFER, are blocked on top of what already was. This
        // was never done -- the mask a handler ran under was just the
        // interrupted code's, or sigsuspend's temporary one -- and a program
        // that relies on its sa_mask (zsh blocks every signal in its
        // handlers) saw a mask Linux would never show it.
        me->handler_oldmask = me->signal_mask;
        me->signal_mask |= me->sighand->mask[sig];
        if (!(me->sighand->flags[sig] & SA_NODEFER))
            me->signal_mask |= 1ULL << sig;
        me->signal_mask &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));

        tf->rsp = sp;
        tf->rdi = (uint64)sig;
        if (with_info) {
            tf->rsi = frame + SIGFRAME_UC;          // siginfo_t *
            tf->rdx = frame;                        // ucontext_t *
        }
        // Both return paths must point at the handler: iretq-based returns
        // use tf->rip, but syscall_trapret exits via sysretq, which takes
        // the user RIP from RCX and *discards* tf->rip (trapasm.S pops rcx
        // from the frame, then `addq $40` throws rip/cs/rflags away). With
        // only tf->rip set, the "delivered" handler never actually ran on
        // the syscall path: user code resumed at the old rcx with the
        // shifted rsp, and its ret fell into the sigreturn trampoline,
        // silently undoing everything. exec() handles this same quirk by
        // setting tf->rcx = elf.entry.
        tf->rip = myproc()->sighand->handler[sig];
        tf->rcx = myproc()->sighand->handler[sig];
        return;
    }

no_handler:
    // Nothing was handed to a handler. If sigsuspend() left its temporary mask
    // in place for one, there is no rt_sigreturn coming to restore the old
    // mask, so it is restored here.
    if (myproc()->sigsusp_active) {
        myproc()->signal_mask = myproc()->sigsusp_oldmask;
        myproc()->sigsusp_active = 0;
    }
}

// sigaltstack(ss, old_ss). Linux's stack_t: ss_sp, ss_flags (int, padded),
// ss_size. This returned 0 and kept nothing, so a program that installed a
// stack-overflow handler -- Rust and Go do, on every thread -- believed it had
// one, and the overflow it was for faulted again on the stack that had
// overflowed.
#define SS_ONSTACK  1
#define SS_DISABLE  2
#define MINSIGSTKSZ 2048
struct linux_stack { uint64 sp; int flags; int pad; uint64 size; };

addr_t sys_sigaltstack(void)
{
    addr_t ssp, oldp;
    struct proc *p = myproc();
    struct linux_stack ss, old;

    argaddr(0, &ssp);
    argaddr(1, &oldp);
    uint64 rsp = p->tf->rsp;
    int on = p->altstack_size && rsp > p->altstack_sp && rsp <= p->altstack_sp + p->altstack_size;

    old.sp = p->altstack_sp;
    old.size = p->altstack_size;
    old.flags = p->altstack_size ? (on ? SS_ONSTACK : 0) : SS_DISABLE;
    old.pad = 0;
    if (ssp) {
        if (copy_from_user(&ss, ssp, sizeof(ss)) < 0)
            return -EFAULT;
        if (on)
            return -EPERM;              // cannot change the stack it is running on
        if (ss.flags & ~(SS_DISABLE | SS_ONSTACK))
            return -EINVAL;
        if (ss.flags & SS_DISABLE) {
            p->altstack_sp = p->altstack_size = 0;
        } else {
            if (ss.size < MINSIGSTKSZ)
                return -ENOMEM;
            p->altstack_sp = ss.sp;
            p->altstack_size = ss.size;
        }
    }
    if (oldp && copy_to_user(oldp, &old, sizeof(old)) < 0)
        return -EFAULT;
    return 0;
}

// rt_sigpending: write the set of pending signals to user buffer.
addr_t sys_rt_sigpending(void)
{
    addr_t setp;
    argaddr(0, &setp);
    if (setp) {
        uint64 pend = sigset_to_user(myproc()->pending_signals);
        put_user(pend, setp);
    }
    return 0;
}

// rt_sigtimedwait(set, info, timeout): sigwaitinfo() and sigtimedwait().
// Takes one pending signal from the set -- without running its handler --
// and says where it came from in Linux's 128-byte siginfo_t.
//
// It was a stub that said "nothing yet" at once, and musl's SIGEV_THREAD
// timers are a thread sitting in sigwaitinfo() for SI_TIMER: it spun, and no
// timer callback ever ran (LKL's clock among them).
//
// A NULL timeout waits for ever; a zero one only looks. A signal outside the
// set that has a handler to run ends the wait with EINTR, as on Linux.
addr_t
sys_rt_sigtimedwait(void)
{
    addr_t setp, infop, tsp;
    uint64 uset;
    struct proc *p = myproc();

    if (argaddr(0, &setp) < 0 || argaddr(1, &infop) < 0 || argaddr(2, &tsp) < 0)
        return -EINVAL;
    if (copy_from_user(&uset, setp, sizeof(uset)) < 0)
        return -EFAULT;
    uint64 set = sigset_from_user(uset) & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));

    int have_deadline = 0;
    uint deadline = 0;
    if (tsp) {
        int64 ts[2];
        if (copy_from_user(ts, tsp, sizeof(ts)) < 0)
            return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000)
            return -EINVAL;
        uint64 tick_ns = 1000000000ULL / HZ;
        uint64 n = (uint64)ts[0] * HZ + ((uint64)ts[1] + tick_ns - 1) / tick_ns;
        have_deadline = 1;
        deadline = ticks + (uint)(n > 0x7fffffff ? 0x7fffffff : n);
    }

    int sig = 0, code = 0, timer = 0;
    uint64 value = 0;
    acquire(&tickslock);
    for (;;) {
        uint64 hit = p->pending_signals & set;
        if (hit) {
            sig = __builtin_ctzll(hit);
            p->pending_signals &= ~(1ULL << sig);
            code = p->sig_code[sig];
            timer = p->sig_timer[sig];
            value = p->sig_value[sig];
            break;
        }
        if (p->killed) {
            release(&tickslock);
            return -EINTR;
        }
        uint64 other = p->pending_signals & ~p->signal_mask & ~set;
        for (int s = 1; s < KNSIG && other; s++)
            if ((other & (1ULL << s)) && p->sighand->handler[s] > 1) {
                release(&tickslock);
                return -EINTR;          // the handler runs on the way out
            }
        if (have_deadline && (int)(ticks - deadline) >= 0) {
            release(&tickslock);
            return -EAGAIN;
        }
        sleep(&ticks, &tickslock);
    }
    release(&tickslock);

    if (infop) {
        int32 info[32];
        memset(info, 0, sizeof(info));
        info[0] = sig;                  // si_signo
        info[2] = code;                 // si_code
        if (code == -2) {               // SI_TIMER: si_tid, si_overrun, si_value
            info[4] = timer;
            *(uint64 *)&info[6] = value;
        }
        if (copy_to_user(infop, info, sizeof(info)) < 0)
            return -EFAULT;
    }
    return sig;
}

// rt_sigsuspend: atomically replace the signal mask and suspend until a
// signal not blocked by the *temporary* mask is pending, then return -EINTR.
//
// The atomic mask swap is the entire point of sigsuspend(2): mksh blocks
// SIGCHLD while it inspects its job table, then calls sigsuspend() with the
// old (SIGCHLD-unblocked) mask to wait for a child. The previous stub
// ignored the mask argument and just slept one tick — SIGCHLD stayed
// blocked, deliver_signals() could never fire the handler, and the shell
// hung forever after running any external command (unreaped zombie child,
// shell parked in sigsuspend: the "can't type after a command" hang).
//
// The temporary mask must still be in effect when deliver_signals() runs at
// syscall()'s tail (that's what allows the delivery), so the old mask can't
// be restored here — sys_rt_sigreturn() restores it once the handler
// finishes, via sigsusp_oldmask/sigsusp_active.
addr_t sys_rt_sigsuspend(void)
{
    addr_t maskp;
    uint64 newmask;
    argaddr(0, &maskp);

    uint64 oldmask = myproc()->signal_mask;
    if (maskp && copy_from_user(&newmask, maskp, sizeof(newmask)) == 0)
        myproc()->signal_mask = sigset_from_user(newmask);

    acquire(&tickslock);
    while (!(myproc()->pending_signals & ~myproc()->signal_mask) && !myproc()->killed)
        sleep(&ticks, &tickslock);
    release(&tickslock);

    // Will any pending signal actually reach a handler? If so, the mask is
    // restored by sigreturn after the handler runs; otherwise (no handler
    // installed, or we were killed) restore it right now.
    uint64 deliverable = myproc()->pending_signals & ~myproc()->signal_mask;
    int will_deliver = 0;
    // A handler, not SIG_IGN: handler 1 is "ignore", and counting it here kept
    // the temporary mask for a handler that never ran -- so nothing restored
    // the old one, and an interactive shell (which ignores SIGTERM, SIGQUIT
    // and SIGTTOU) that got one of those during a sigsuspend kept the
    // sigsuspend mask for good. Everything it started inherited it: xinit
    // waited for ever for a SIGUSR1 it had blocked, timeout(1)'s SIGALRM
    // never came, and no trap ran. deliver_signals() also puts the mask back
    // whenever no handler is set up, so no other path can strand it.
    for (int sig = 1; sig < KNSIG; sig++)
        if ((deliverable & (1ULL << sig)) && myproc()->sighand->handler[sig] > 1)
            { will_deliver = 1; break; }

    if (will_deliver && !myproc()->in_signal) {
        myproc()->sigsusp_oldmask = oldmask;
        myproc()->sigsusp_active = 1;
    } else {
        myproc()->signal_mask = oldmask;
    }
    return -EINTR;
}
