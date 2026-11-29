#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/date.h"
#include "core/spinlock.h"
#include "core/proc.h"
#include "arch/x86.h"
#include "core/syscall.h"
#include "uapi/posix.h"
#include "core/uaccess.h"
#include "uapi/errno.h"

// Timer values in ticks, rounding a nonzero time up: POSIX says a timer set
// to 1 us goes off, not that it is disarmed.
static uint
tv_ticks(struct timeval *tv)
{
    if (tv->tv_sec < 0 || tv->tv_usec < 0)
        return 0;
    uint64 t = (uint64)tv->tv_sec * HZ +
               ((uint64)tv->tv_usec + USEC_PER_TICK - 1) / USEC_PER_TICK;
    return t > 0x7fffffff ? 0x7fffffff : (uint)t;
}

static void
ticks_tv(uint t, struct timeval *tv)
{
    tv->tv_sec  = t / HZ;
    tv->tv_usec = (t % HZ) * USEC_PER_TICK;
}

// The seconds left on the previous alarm, rounded up, as POSIX asks.
addr_t
sys_alarm(void)
{
    int seconds;
    if (argint(0, &seconds) < 0)
        return -1;
    struct proc *p = myproc();
    uint left = alarm_left(p);
    alarm_arm(p, seconds > 0 ? (uint)seconds * HZ : 0, 0);
    return (left + HZ - 1) / HZ;
}

addr_t
sys_gettimeofday(void)
{
    // A null pointer is allowed, as on Linux (the timezone half is unused).
    addr_t tvaddr;
    argaddr(0, &tvaddr);
    if (tvaddr) {
        // Real time, from the hardware clock read at boot plus uptime -- not
        // uptime alone, which is what this used to return and why every machine
        // thought it was 1970. See kernel/core/time.c.
        struct timeval tv;
        uint64 sec, usec;
        wallclock(&sec, &usec);
        tv.tv_sec  = (long)sec;
        tv.tv_usec = (long)usec;
        return copy_to_user(tvaddr, &tv, sizeof(tv));
    }
    return 0;
}

// Sleep for a timespec, in ticks, rounded up.
//
// Only tv_sec was ever read: `sleep 0.5` returned at once and every
// sub-second sleep -- cmatrix's frame delay, a game loop's -- was no sleep at
// all. And a signal could not end one: Ctrl-Z on `sleep 100` did nothing.
static addr_t
sleep_ticks(uint64 want, addr_t remaddr)
{
    struct proc *p = myproc();
    acquire(&tickslock);
    uint t0 = ticks;
    while ((uint64)(uint)(ticks - t0) < want) {
        if (p->killed || sig_attention(p)) {
            release(&tickslock);
            int e = p->killed ? -EINTR : sig_blocking_check();
            if (e) {
                if (remaddr) {
                    uint64 left = want - (uint)(ticks - t0);
                    struct timespec r = { (long)(left / HZ),
                                          (long)((left % HZ) * (1000000000 / HZ)) };
                    copy_to_user(remaddr, &r, sizeof(r));
                }
                return e;
            }
            acquire(&tickslock);
            continue;
        }
        sleep(&ticks, &tickslock);
    }
    release(&tickslock);
    return 0;
}

static int
timespec_ticks(const struct timespec *ts, uint64 *out)
{
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000)
        return -EINVAL;
    uint64 sec = (uint64)ts->tv_sec;
    if (sec > 0xFFFFFFFFULL / HZ)
        sec = 0xFFFFFFFFULL / HZ;          // a few years: forever enough
    *out = sec * HZ + ((uint64)ts->tv_nsec * HZ + 999999999) / 1000000000;
    return 0;
}

addr_t
sys_nanosleep(void)
{
    addr_t tsaddr, remaddr;
    struct timespec ts;
    uint64 want;
    argaddr(0, &tsaddr);
    argaddr(1, &remaddr);
    if (copy_from_user(&ts, tsaddr, sizeof(ts)) < 0)
        return -EFAULT;
    int e = timespec_ticks(&ts, &want);
    if (e)
        return e;
    return sleep_ticks(want, remaddr);
}

addr_t
sys_clock_gettime(void)
{
    int clkid;
    addr_t tpaddr;
    struct timespec tsv, *tp = &tsv;
    argint(0, &clkid);
    argaddr(1, &tpaddr);
    // The realtime clocks count from the epoch and the rest from boot; see
    // clock_read(). Returning boot-relative values for CLOCK_REALTIME is what
    // once made timestamps land in 1970. Linux's clockids stop at 11.
    if (clkid < 0 || clkid > 11)
        return -EINVAL;
    uint64 sec, usec;
    // The realtime clock to the nanosecond, so a timestamp taken here and
    // one a file got from the same clock can be compared exactly.
    if (clock_is_realtime(clkid)) {
        uint64 nsec;
        wallclock_ns(&sec, &nsec);
        tp->tv_sec  = (long)sec;
        tp->tv_nsec = (long)nsec;
        return copy_to_user(tpaddr, tp, sizeof(*tp));
    }
    clock_read(clkid, &sec, &usec);
    tp->tv_sec  = (long)sec;
    tp->tv_nsec = (long)(usec * 1000);
    return copy_to_user(tpaddr, tp, sizeof(*tp));
}

// Setting the clock: `date -s`, an NTP client, `hwclock -s`. These did not
// exist, so the clock was whatever the RTC said at boot, forever. Root only,
// as everywhere. The RTC is not written; the next boot reads it again.
static int
settime(long sec, long usec)
{
    if (!capable())
        return -EPERM;
    if (sec < 0 || usec < 0 || usec >= 1000000)
        return -EINVAL;
    wallclock_set((uint64)sec, (uint64)usec);
    return 0;
}

addr_t
sys_settimeofday(void)
{
    addr_t tvp;
    struct timeval tv;

    argaddr(0, &tvp);
    if (tvp == 0)
        return capable() ? 0 : -EPERM;  // only a timezone, which the kernel ignores
    if (copy_from_user(&tv, tvp, sizeof tv) < 0)
        return -EFAULT;
    return settime(tv.tv_sec, tv.tv_usec);
}

addr_t
sys_clock_settime(void)
{
    int clkid;
    addr_t tsp;
    struct timespec ts;

    argint(0, &clkid);
    argaddr(1, &tsp);
    if (clkid != 0)                     // only CLOCK_REALTIME can be set
        return -EINVAL;
    if (copy_from_user(&ts, tsp, sizeof ts) < 0)
        return -EFAULT;
    if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
        return -EINVAL;
    return settime(ts.tv_sec, ts.tv_nsec / 1000);
}

// ITIMER_REAL only. ITIMER_VIRTUAL and ITIMER_PROF count CPU time, which
// nothing here measures per tick, and are refused rather than accepted and
// never fired -- which is what all three used to be.
static int
itimer_get(struct proc *p, struct itimerval *iv)
{
    ticks_tv(p->alarm_every, &iv->it_interval);
    ticks_tv(alarm_left(p), &iv->it_value);
    return 0;
}

addr_t
sys_getitimer(void)
{
    int which;
    addr_t curp;
    argint(0, &which); argaddr(1, &curp);
    if (which != 0)
        return -EINVAL;
    struct itimerval iv;
    itimer_get(myproc(), &iv);
    if (copy_to_user(curp, &iv, sizeof(iv)) != 0)
        return -EFAULT;
    return 0;
}

addr_t
sys_setitimer(void)
{
    int which;
    addr_t newp, oldp;
    argint(0, &which); argaddr(1, &newp); argaddr(2, &oldp);
    if (which != 0)
        return -EINVAL;
    struct proc *p = myproc();
    struct itimerval iv;
    if (oldp) {
        itimer_get(p, &iv);
        if (copy_to_user(oldp, &iv, sizeof(iv)) != 0)
            return -EFAULT;
    }
    if (newp == 0)
        return 0;
    if (copy_from_user(&iv, newp, sizeof(iv)) != 0)
        return -EFAULT;
    alarm_arm(p, tv_ticks(&iv.it_value), tv_ticks(&iv.it_interval));
    return 0;
}

addr_t
sys_time(void)
{
    addr_t tloc;
    argaddr(0, &tloc);
    uint64 sec;
    wallclock(&sec, 0);
    long t = (long)sec;
    if (tloc)
        put_user(t, tloc);
    return (addr_t)t;
}

addr_t
sys_clock_getres(void)
{
    addr_t tpaddr;
    argaddr(1, &tpaddr);
    if (!tpaddr)
        return 0;
    struct timespec tp = { 0, 10000000L };      // 10ms resolution
    return copy_to_user(tpaddr, &tp, sizeof(tp));
}

addr_t
sys_clock_nanosleep(void)
{
    // clock_nanosleep(clockid, flags, rqtp, rmtp). TIMER_ABSTIME (1) makes
    // rqtp a time on that clock rather than an interval.
    int clkid, flags;
    addr_t tsaddr, remaddr;
    struct timespec ts;
    uint64 want;
    argint(0, &clkid);
    argint(1, &flags);
    argaddr(2, &tsaddr);
    argaddr(3, &remaddr);
    if (copy_from_user(&ts, tsaddr, sizeof(ts)) < 0)
        return -EFAULT;
    if (flags & 1) {
        uint64 sec, usec;
        clock_read(clkid, &sec, &usec);
        long dsec = ts.tv_sec - (long)sec;
        long dns  = ts.tv_nsec - (long)(usec * 1000);
        if (dns < 0) { dns += 1000000000; dsec--; }
        if (dsec < 0)
            return 0;                       // already past
        ts.tv_sec = dsec;
        ts.tv_nsec = dns;
        remaddr = 0;                        // never written for an absolute sleep
    }
    int e = timespec_ticks(&ts, &want);
    if (e)
        return e;
    return sleep_ticks(want, remaddr);
}

// --- POSIX timers: timer_create() and friends --------------------------------
//
// Linux's per-process timers. Each one, when it expires, sends a signal --
// to the process (SIGEV_SIGNAL), or to one thread (SIGEV_THREAD_ID, which is
// how musl builds SIGEV_THREAD: a helper thread waits in sigwaitinfo() for a
// signal with si_code SI_TIMER and runs the callback). Or nothing
// (SIGEV_NONE), for a timer only read with timer_gettime().
//
// They were missing, and LKL -- the Linux kernel as a library, which runs its
// clock on one -- waited in start_kernel for a tick that never came.
//
// Checked once a tick, by alarmd (kernel/proc/proc.c), so they are as fine as
// HZ: a 1 ms timer fires on the next tick. The ids are slots of one table,
// owned by a thread group; a slot whose owner is gone is taken back.

#define NPTIMER         128
#define SIGEV_SIGNAL    0
#define SIGEV_NONE      1
#define SIGEV_THREAD_ID 4
#define TIMER_ABSTIME   1

struct ptimer {
  int    used;
  int    tgid;              // the owning process
  int    clock;
  int    notify, signo, tid;
  uint64 value;             // sigev_value, handed back in the siginfo
  uint64 next_ns;           // 0: disarmed
  uint64 interval_ns;
  int    overrun;           // expiries missed while the last was pending
};

static struct ptimer ptimers[NPTIMER];
static struct spinlock ptlock;
static int ptlock_ready, ptimers_armed;

struct ksigevent {          // Linux's struct sigevent, the part the kernel reads
  uint64 value;
  int    signo;
  int    notify;
  int    tid;
};

struct kitimerspec {
  int64 interval_sec, interval_nsec;
  int64 value_sec, value_nsec;
};

static uint64
pt_now(int clock)
{
  uint64 sec, usec;
  clock_read(clock, &sec, &usec);
  return sec * 1000000000ULL + usec * 1000ULL;
}

static void
pt_init(void)
{
  if (!ptlock_ready) {
    initlock(&ptlock, "ptimer");
    ptlock_ready = 1;
  }
}

// The caller's timer `id`, with ptlock held; 0 if it is not one.
static struct ptimer *
pt_get(int id)
{
  if (id < 0 || id >= NPTIMER || !ptimers[id].used ||
      ptimers[id].tgid != myproc()->tgid)
    return 0;
  return &ptimers[id];
}

static void
pt_current(struct ptimer *t, struct kitimerspec *cur)
{
  memset(cur, 0, sizeof(*cur));
  cur->interval_sec  = (int64)(t->interval_ns / 1000000000ULL);
  cur->interval_nsec = (int64)(t->interval_ns % 1000000000ULL);
  if (t->next_ns) {
    uint64 now = pt_now(t->clock);
    uint64 left = t->next_ns > now ? t->next_ns - now : 1;
    cur->value_sec  = (int64)(left / 1000000000ULL);
    cur->value_nsec = (int64)(left % 1000000000ULL);
  }
}

addr_t
sys_timer_create(void)
{
  int clock;
  addr_t usev, uid;
  struct ksigevent sev;
  if (argint(0, &clock) < 0 || argaddr(1, &usev) < 0 || argaddr(2, &uid) < 0)
    return -EINVAL;
  // REALTIME, MONOTONIC, BOOTTIME (7) and the *_ALARM ones (8, 9) -- the
  // last three are MONOTONIC and REALTIME here. CPU-time clocks are not kept.
  if (clock == 7 || clock == 9) clock = CLOCK_MONOTONIC;
  if (clock == 8) clock = CLOCK_REALTIME;
  if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
    return -EINVAL;
  if (usev) {
    if (copy_from_user(&sev, usev, sizeof(sev)) < 0)
      return -EFAULT;
  } else {
    sev.notify = SIGEV_SIGNAL;       // POSIX's default: SIGALRM, the id as value
    sev.signo = SIGALRM;
    sev.tid = 0;
    sev.value = (uint64)-1;          // filled in below
  }
  if (sev.notify != SIGEV_SIGNAL && sev.notify != SIGEV_NONE &&
      sev.notify != SIGEV_THREAD_ID)
    return -EINVAL;
  if (sev.notify != SIGEV_NONE && (sev.signo <= 0 || sev.signo >= KNSIG))
    return -EINVAL;
  struct proc *me = myproc();
  if (sev.notify == SIGEV_THREAD_ID) {
    // A thread of this process.
    if (!proc_in_group(sev.tid, me->tgid))
      return -EINVAL;
  }

  pt_init();
  int id = -1;
  acquire(&ptlock);
  for (int pass = 0; pass < 2 && id < 0; pass++) {
    for (int i = 0; i < NPTIMER; i++) {
      // The second pass takes back slots of processes that have ended.
      if (pass && ptimers[i].used && !proc_exists(ptimers[i].tgid)) {
        if (ptimers[i].next_ns)
          ptimers_armed--;
        ptimers[i].used = 0;
      }
      if (!ptimers[i].used) { id = i; break; }
    }
  }
  if (id < 0) {
    release(&ptlock);
    return -EAGAIN;
  }
  ptimers[id] = (struct ptimer){
    .used = 1, .tgid = me->tgid, .clock = clock, .notify = sev.notify,
    .signo = sev.signo, .tid = sev.notify == SIGEV_THREAD_ID ? sev.tid : me->tgid,
    .value = usev ? sev.value : (uint64)id,
  };
  release(&ptlock);

  int kid = id;
  if (copy_to_user(uid, &kid, sizeof(kid)) < 0) {
    acquire(&ptlock);
    ptimers[id].used = 0;
    release(&ptlock);
    return -EFAULT;
  }
  return 0;
}

addr_t
sys_timer_settime(void)
{
  int id, flags;
  addr_t unew, uold;
  struct kitimerspec nv, ov;
  if (argint(0, &id) < 0 || argint(1, &flags) < 0 ||
      argaddr(2, &unew) < 0 || argaddr(3, &uold) < 0)
    return -EINVAL;
  if (copy_from_user(&nv, unew, sizeof(nv)) < 0)
    return -EFAULT;
  if (nv.value_nsec < 0 || nv.value_nsec >= 1000000000 || nv.value_sec < 0 ||
      nv.interval_nsec < 0 || nv.interval_nsec >= 1000000000 || nv.interval_sec < 0)
    return -EINVAL;

  pt_init();
  acquire(&ptlock);
  struct ptimer *t = pt_get(id);
  if (!t) {
    release(&ptlock);
    return -EINVAL;
  }
  pt_current(t, &ov);
  uint64 value = (uint64)nv.value_sec * 1000000000ULL + (uint64)nv.value_nsec;
  int was = t->next_ns != 0;
  t->interval_ns = (uint64)nv.interval_sec * 1000000000ULL + (uint64)nv.interval_nsec;
  t->overrun = 0;
  if (value == 0)
    t->next_ns = 0;
  else if (flags & TIMER_ABSTIME)
    t->next_ns = value ? value : 1;
  else
    t->next_ns = pt_now(t->clock) + value;
  ptimers_armed += (t->next_ns != 0) - was;
  release(&ptlock);

  if (uold && copy_to_user(uold, &ov, sizeof(ov)) < 0)
    return -EFAULT;
  return 0;
}

addr_t
sys_timer_gettime(void)
{
  int id;
  addr_t ucur;
  struct kitimerspec cur;
  if (argint(0, &id) < 0 || argaddr(1, &ucur) < 0)
    return -EINVAL;
  pt_init();
  acquire(&ptlock);
  struct ptimer *t = pt_get(id);
  if (!t) {
    release(&ptlock);
    return -EINVAL;
  }
  pt_current(t, &cur);
  release(&ptlock);
  return copy_to_user(ucur, &cur, sizeof(cur)) < 0 ? -EFAULT : 0;
}

addr_t
sys_timer_getoverrun(void)
{
  int id, n;
  if (argint(0, &id) < 0)
    return -EINVAL;
  pt_init();
  acquire(&ptlock);
  struct ptimer *t = pt_get(id);
  n = t ? t->overrun : -EINVAL;
  release(&ptlock);
  return n;
}

addr_t
sys_timer_delete(void)
{
  int id;
  if (argint(0, &id) < 0)
    return -EINVAL;
  pt_init();
  acquire(&ptlock);
  struct ptimer *t = pt_get(id);
  if (!t) {
    release(&ptlock);
    return -EINVAL;
  }
  if (t->next_ns)
    ptimers_armed--;
  t->used = 0;
  t->next_ns = 0;
  release(&ptlock);
  return 0;
}

// Once a tick, from alarmd. Due timers are collected under the lock and
// signalled after it, since sending takes ptable.lock.
void
ptimer_tick(void)
{
  struct { int tid, sig, id; uint64 value; } due[16];
  int n = 0;

  if (!ptlock_ready || ptimers_armed == 0)
    return;
  uint64 now_rt = pt_now(CLOCK_REALTIME), now_mono = pt_now(CLOCK_MONOTONIC);
  acquire(&ptlock);
  for (int i = 0; i < NPTIMER && n < (int)NELEM(due); i++) {
    struct ptimer *t = &ptimers[i];
    if (!t->used || !t->next_ns)
      continue;
    uint64 now = t->clock == CLOCK_REALTIME ? now_rt : now_mono;
    if (now < t->next_ns)
      continue;
    if (t->interval_ns) {
      // Expiries that fell between two ticks count as overruns, as on Linux.
      uint64 missed = (now - t->next_ns) / t->interval_ns;
      t->overrun = missed > 0x7fffffff ? 0x7fffffff : (int)missed;
      t->next_ns += (missed + 1) * t->interval_ns;
    } else {
      t->next_ns = 0;
      ptimers_armed--;
    }
    if (t->notify != SIGEV_NONE)
      due[n++] = (typeof(due[0])){ t->tid, t->signo, i, t->value };
  }
  release(&ptlock);

  for (int i = 0; i < n; i++)
    if (sigsend_timer(due[i].tid, due[i].sig, due[i].id, due[i].value) < 0) {
      // The thread is gone. Its timer is the process's still, but no one is
      // left to hear it: disarm it rather than retry every tick.
      acquire(&ptlock);
      if (ptimers[due[i].id].used && ptimers[due[i].id].next_ns) {
        ptimers[due[i].id].next_ns = 0;
        ptimers_armed--;
      }
      release(&ptlock);
    }
}
