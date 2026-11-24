#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "arch/x86.h"
#include "uapi/errno.h"
#include "dev/pty.h"
#include "dev/usbdev.h"

extern int consoleread(struct inode*, uint64, char*, int);
extern int consolewrite(struct inode*, uint64, char*, int);
extern int mouseread(struct inode*, uint64, char*, int);

// --- /dev/random and /dev/urandom -------------------------------------------
//
// This was a linear congruential generator seeded with a constant, which means
// **every boot produced the same bytes in the same order**. Not weak: the same.
// A program asking for a key, a nonce, a temporary filename or a hash seed got
// one it shared with every other SchOS machine that had ever run.
//
// What is here now is seeded from something real (below) and generates with
// ChaCha20 (random_bytes, further down).
static uint64 rseed;
static int    rseed_ready;
static void   rseed_init(void);

// RDRAND, if this CPU has it. CPUID leaf 1, ECX bit 30.
//
// Checked rather than assumed: the instruction faults with #UD on a CPU that
// does not implement it, and "the random device is a kernel panic" is a worse
// failure than a weak seed.
static int
rdrand64(uint64 *out)
{
  uint32 a, b, c, d;
  unsigned char ok = 0;
  uint64 v = 0;

  cpuid_leaf(1, &a, &b, &c, &d);
  if (!(c & (1u << 30)))
    return 0;

  // Ten tries, per Intel's own guidance: the instruction is allowed to fail
  // when its entropy pool is momentarily empty, and it says so in CF.
  for (int i = 0; i < 10; i++) {
    asm volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) :: "cc");
    if (ok) { *out = v; return 1; }
  }
  return 0;
}

// Seeded at boot rather than on the first read.
//
// Lazy would work, but it puts the one line that says where the entropy came
// from in the middle of whatever the machine was doing hours later, and it
// makes the first reader pay for the CPUID. Called from main(); the lazy path
// stays as a belt-and-braces for anything that reads before init runs.
void
random_init(void)
{
  if (!rseed_ready)
    rseed_init();
}

static void
rseed_init(void)
{
  uint64 v;

  rseed_ready = 1;
  if (rdrand64(&v)) {
    rseed = v;
    kinfo("random: seeded from RDRAND\n");
    return;
  }

  // No RDRAND. The cycle counter is the only thing here that is different on
  // every boot and not written down anywhere -- it is not entropy in any
  // serious sense, but it is not a constant either, which was the whole
  // problem. Mixed with the wall clock so that two machines starting at the
  // same instant do not agree.
  rseed = rdtsc();
  rseed ^= boot_epoch * 0x9E3779B97F4A7C15ULL;
  rseed ^= (uint64)(uintptr_t)&rseed;
  if (rseed == 0)
    rseed = 0x9E3779B97F4A7C15ULL;
  kinfo("random: no RDRAND; seeded from the cycle counter and the clock\n");
}

int
nullwrite(struct inode *ip, uint64 off, char *dst, int n)
{
  return n;
}

int
nullread(struct inode *ip, uint64 off, char *dst, int n)
{
  return 0;
}

int
zeroread(struct inode *ip, uint64 off, char *dst, int n)
{
  memset(dst, 0, n);
  return n;
}

// --- The generator: ChaCha20, with fast key erasure ---------------------------
//
// The LCG that was here could be run forward from any 8 bytes of its output,
// and getrandom(2) used a second one seeded from a pointer and the pid. Both
// now come from one generator, built the way Linux's and the BSDs' are: ChaCha20
// keyed with 256 bits, each request answered from the keystream, and the key
// replaced by the first 32 bytes of that stream before anything is handed out
// -- so a key read out of memory later tells nothing about what went before.
// Every request also folds in RDRAND (where the CPU has it) and the cycle
// counter, so the state does not depend on the seed alone.
static uint32 ckey[8];
static uint64 cctr;
static struct spinlock rlock;
static int rlock_ready;

#define ROTL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define QR(a, b, c, d) (a += b, d ^= a, d = ROTL(d, 16), c += d, b ^= c, b = ROTL(b, 12), \
                        a += b, d ^= a, d = ROTL(d, 8),  c += d, b ^= c, b = ROTL(b, 7))

static void
chacha_block(const uint32 key[8], uint64 ctr, uint32 out[16])
{
  uint32 x[16], in[16] = {
    0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
    key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
    (uint32)ctr, (uint32)(ctr >> 32), 0, 0
  };
  for (int i = 0; i < 16; i++) x[i] = in[i];
  for (int r = 0; r < 10; r++) {
    QR(x[0], x[4], x[8], x[12]); QR(x[1], x[5], x[9], x[13]);
    QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
    QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
    QR(x[2], x[7], x[8], x[13]); QR(x[3], x[4], x[9], x[14]);
  }
  for (int i = 0; i < 16; i++) out[i] = x[i] + in[i];
}

static void
rkey_init(void)
{
  if (!rseed_ready)
    rseed_init();
  // The seed and whatever else differs between boots; the per-request
  // stirring below is what the rest rests on.
  for (int i = 0; i < 8; i++) {
    uint64 v = 0;
    if (!rdrand64(&v))
      v = rdtsc() * 0x9E3779B97F4A7C15ULL;
    ckey[i] = (uint32)(v ^ (v >> 32) ^ (rseed >> (i * 4)));
  }
  ckey[0] ^= (uint32)boot_epoch;
}

// `n` random bytes into kernel memory.
void
random_bytes(void *buf, int n)
{
  if (!rlock_ready) {
    initlock(&rlock, "random");
    rlock_ready = 1;
  }
  acquire(&rlock);
  static int keyed;
  if (!keyed) {
    rkey_init();
    keyed = 1;
  }
  // Fresh input folded into the key: RDRAND and the cycle counter.
  uint64 v = 0;
  rdrand64(&v);
  v ^= rdtsc();
  ckey[6] ^= (uint32)v;
  ckey[7] ^= (uint32)(v >> 32);

  uint32 blk[16];
  // Fast key erasure: the first block's first half becomes the next key.
  chacha_block(ckey, cctr++, blk);
  for (int i = 0; i < 8; i++)
    ckey[i] = blk[i];
  unsigned char *o = buf;
  int have = 32;                       // blk[8..15] are still unused
  unsigned char *src = (unsigned char *)&blk[8];
  while (n > 0) {
    if (have == 0) {
      chacha_block(ckey, cctr++, blk);
      src = (unsigned char *)blk;
      have = 64;
    }
    int k = n < have ? n : have;
    memmove(o, src, k);
    o += k; src += k; n -= k; have -= k;
  }
  memset(blk, 0, sizeof blk);
  release(&rlock);
}

int
randomread(struct inode *ip, uint64 off, char *dst, int n)
{
  random_bytes(dst, n);
  return n;
}

// /dev/full — reads as an endless run of zero bytes, every write fails with
// ENOSPC. Programs use it to exercise their out-of-disk-space paths.
int
fullwrite(struct inode *ip, uint64 off, char *dst, int n)
{
  return -ENOSPC;
}

int
mousewrite(struct inode *ip, uint64 off, char *dst, int n)
{
  return n;
}

int
memread(struct inode *ip, uint64 off, char *dst, int n)
{
  switch(ip->minor) {
    case 1: return consoleread(ip, off, dst, n); 
    case 2: return nullread(ip, off, dst, n);    
    case 3: return consoleread(ip, off, dst, n);
    /* 10 = /dev/tty, 11..22 = /dev/tty1..tty12. consoleread resolves the
       minor to a terminal; see vt_for_minor(). */
    case 10: case 11: case 12: case 13: case 14: case 15: case 16:
    case 17: case 18: case 19: case 20: case 21: case 22:
            return consoleread(ip, off, dst, n);
    case 5: return zeroread(ip, off, dst, n);
    case 7: return zeroread(ip, off, dst, n);   // /dev/full reads as zeros
    case 8: 
    case 9: return randomread(ip, off, dst, n);  
    // Not "operation not permitted", which is what -1 means once it reaches
    // userspace. There is no device on this minor.
    default: return -ENODEV;
  }
}

int
memwrite(struct inode *ip, uint64 off, char *dst, int n)
{
  switch(ip->minor) {
    case 1: return consolewrite(ip, off, dst, n);
    case 10: case 11: case 12: case 13: case 14: case 15: case 16:
    case 17: case 18: case 19: case 20: case 21: case 22:
            return consolewrite(ip, off, dst, n);
    case 7: return fullwrite(ip, off, dst, n);   // /dev/full: always ENOSPC
    case 3:                                      // /dev/keyboard: discarded
    case 2:
    case 5:
    case 8:
    case 9: return nullwrite(ip, off, dst, n); 
    default: return -ENODEV;
  }
}

int  drmread(struct inode *, uint64, char *, int);
int  drmwrite(struct inode *, uint64, char *, int);
int  drmready(struct inode *);
void drmclose(struct inode *);
void drmopen(struct inode *);

struct devsw devsw[] = {
  [0] = { 0, 0 },
  [1] = { memread,   memwrite   },
  // /dev/fb0 (major 2) — the framebuffer, kernel/dev/fb.c. This used to be
  // { nullread, nullwrite }, so writing pixels to it succeeded and did
  // nothing.
  // The close hook gives the text console its screen back when whatever was
  // drawing on the framebuffer exits — see fbclose().
  [2] = { fbread,    fbwrite,   0, fbclose },
  [3] = { mouseread, mousewrite },
  [4] = { 0, 0 },
  // /dev/tty (major 5) — alias for the console
  [5] = { memread,   memwrite   },
  // /proc status files (major 6) — see kernel/dev/procfs.c
  [6] = { procread,  procwrite  },
  // /dev/input/eventN (major 7) — raw evdev events, kernel/dev/input.c. The
  // minor is the device index, so event0 is the keyboard and event1 the mouse.
  [7] = { inputread, inputwrite, inputready, inputclose, inputopen },
  // /dev/hdN (major 8) — raw disks, kernel/dev/disk.c. The minor is the IDE
  // device number. No `ready` hook: a disk is always ready, which is what
  // fileread assumes when one is absent.
  [8] = { diskread,  diskwrite  },
  // /dev/pci (major 9) -- PCI devices reachable from userspace, for drivers
  // that do not live in the kernel. Registers arrive through mmap and
  // everything else through ioctl; see include/dev/pciuser.h.
  [9] = { pciuser_read, pciuser_write, pciuser_ready },
  // /dev/dbg (major 10) -- ask the kernel a question. Write a line, read the
  // answer; see include/core/dbg.h and docs/architecture/debugging.md.
  [10] = { dbg_read, dbg_write },
  // /dev/netdev (major 11) -- a process, being a network interface. The
  // reverse of major 9: that hands a device to a process, this lets a process
  // be one. See include/net/netuser.h.
  [11] = { netuser_read, netuser_write, netuser_ready },
  // /dev/dsp (major 12) -- UNIX audio, kernel/dev/audio.c. Write PCM to it.
  // The close hook plays out what is still queued: a program that writes a
  // sound and exits expects to hear the end of it.
  [12] = { dspread,   dspwrite,   0, dspclose },
  // Pseudo-terminals, kernel/dev/pty.c. /dev/ptmx (13) is never read or
  // written: open() swaps it for a new master (14) before it gets the chance.
  // The slaves (15) are /dev/pts/N.
  [PTMX_MAJOR] = { 0, 0 },
  [PTM_MAJOR]  = { ptm_read, ptm_write, ptm_ready, ptm_close, ptm_open },
  [PTS_MAJOR]  = { pts_read, pts_write, pts_ready, pts_close, pts_open },
  // /dev/bus/usb/BBB/DDD -- usbfs, kernel/drivers/usb/core/usb.c. Read gives
  // the descriptors; everything else is ioctl. See include/dev/usbdev.h.
  [USBDEV_MAJOR] = { usbdev_read, usbdev_write, 0, usbdev_close },
  // /dev/dri/card0 -- KMS over the boot display, kernel/dev/drm.c. Read gives
  // page-flip and vblank events; everything else is ioctl and mmap.
  [DRM_MAJOR] = { drmread, drmwrite, drmready, drmclose, drmopen },
};
