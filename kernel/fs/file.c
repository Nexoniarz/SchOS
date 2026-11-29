#include "core/types.h"
#include "core/defs.h"
#include "arch/mmu.h"
#include "uapi/stat.h"
#include "core/param.h"
#include "core/proc.h"
#include "fs/fs.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/file.h"
#include "dev/usbdev.h"
#include "core/uaccess.h"
#include "fs/fsstat.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "uapi/inotify.h"
#include "core/kmem.h"
#include "dev/pty.h"
#include "dev/pciuser.h"
#include "dev/input.h"
#include "net/netuser.h"

extern struct devsw devsw[];

// Open file descriptions, shared by every process. NFILE of them in the
// kernel image and more from a slab cache once those are all open; a closed
// one goes on the free list. This was NFILE and then ENFILE, which a few
// processes each holding a hundred descriptors -- an editor, a build, a
// shell -- were already a third of the way to.
struct {
  struct spinlock lock;
  struct file file[NFILE];
  struct file *free;
  struct kmem_cache *more;
  uint n;
  uint64 serial;        // the last ino handed out
} ftable;

void
fileinit(void)
{
  initlock(&ftable.lock, "ftable");
  for(int i = NFILE - 1; i >= 0; i--){
    ftable.file[i].fnext = ftable.free;
    ftable.free = &ftable.file[i];
  }
  ftable.n = NFILE;
}

uint
file_slots(void)
{
  return ftable.n;
}

struct file*
filealloc(void)
{
  struct file *f;

  acquire(&ftable.lock);
  if((f = ftable.free) != 0){
    ftable.free = f->fnext;
  } else {
    // The slab allocator takes only its own lock and kalloc's.
    if(ftable.more == 0)
      ftable.more = kmem_cache_create("file", sizeof(struct file));
    if(ftable.more == 0 || (f = kmem_cache_alloc(ftable.more)) == 0){
      release(&ftable.lock);
      return 0;
    }
    memset(f, 0, sizeof *f);
    ftable.n++;
  }
  f->ref = 1;
  f->ino = ++ftable.serial;
  f->path = 0;
  FSSTAT_TAKE(fsstat.file_used, fsstat.file_peak);   // 0 -> 1
  // Cleared here rather than left to the caller: every creator sets
  // readable/writable/off, but only open() sets nonblock, so a struct file
  // recycled from a non-blocking device would hand its flag to the next
  // pipe or socket that happened to land in this slot.
  f->nonblock = 0;
  f->append = 0;
  release(&ftable.lock);
  return f;
}

struct file*
filedup(struct file *f)
{
  acquire(&ftable.lock);
  if(f->ref < 1)
    panic("filedup");
  f->ref++;
  release(&ftable.lock);
  return f;
}

void
fileclose(struct file *f)
{
  struct file ff;

  acquire(&ftable.lock);
  if(f->ref < 1)
    panic("fileclose");
  if(--f->ref > 0){
    release(&ftable.lock);
    return;
  }
  // Its flock() and OFD locks go with it, before the slot can be handed to
  // someone else: they are keyed by this address.
  lock_close_file(f);
  ff = *f;
  f->ref = 0;
  f->path = 0;
  f->type = FD_NONE;
  f->fnext = ftable.free;
  ftable.free = f;
  FSSTAT_DROP(fsstat.file_used);                          // 1 -> 0
  release(&ftable.lock);

  // Before the path goes: the directory's watchers want the name.
  if(ff.type == FD_INODE && ff.writable && ff.ip && ff.ip->type == T_FILE)
    inotify_file(&ff, IN_CLOSE_WRITE);
  if(ff.path)
    kmfree(ff.path);

  if(ff.type == FD_MEMFD)
    shm_detach(ff.memfd_seg);           // the last mapper frees the pages
  else if(ff.type == FD_EVENT)
    ev_close(ff.ev);
  else if(ff.type == FD_PIPE)
    pipeclose(ff.pipe, ff.writable);
  else if(ff.type == FD_SOCKET)
    sockclose(ff.sock);
  else if(ff.type == FD_INODE){
    // Give a device a chance to put the hardware back before the inode goes.
    // Done here rather than in exit() because a program that closes the
    // framebuffer without exiting has finished with it just as thoroughly.
    if(ff.ip && ff.ip->type == T_DEV && ff.ip->major == PCIUSER_MAJOR)
      pciuser_file_closed(f);
    if(ff.ip && ff.ip->type == T_DEV && ff.ip->major >= 0 &&
       ff.ip->major < NDEV && devsw[ff.ip->major].close)
      devsw[ff.ip->major].close(ff.ip);

    iput(ff.ip);
  }
}

// What /proc/<pid>/fd/N points at, in Linux's spelling: the path, or
// "socket:[ino]", "pipe:[ino]", "anon_inode:[eventpoll]". Returns the length.
// ftable.lock is what keeps `path` alive: fileclose() takes it from the file
// under the lock and frees it after.
int
file_describe(struct file *f, char *buf, int cap)
{
  const char *pre = 0, *s = 0;
  int n = 0;

  acquire(&ftable.lock);
  if(f->ref > 0){
    switch(f->type){
    case FD_INODE:  s = f->path; if(!s) pre = "inode:["; break;
    case FD_SOCKET: pre = "socket:["; break;
    case FD_PIPE:   pre = "pipe:["; break;
    case FD_MEMFD:  s = "/memfd: (deleted)"; break;
    case FD_EVENT:  s = ev_kind_name(f->ev); break;
    default:        break;
    }
  }
  if(pre){
    char num[24];
    int k = 0;
    uint64 v = f->type == FD_INODE && f->ip ? f->ip->inum : f->ino;
    do { num[k++] = '0' + v % 10; v /= 10; } while(v);
    while(*pre && n < cap) buf[n++] = *pre++;
    while(k && n < cap) buf[n++] = num[--k];
    if(n < cap) buf[n++] = ']';
  } else if(s){
    while(*s && n < cap) buf[n++] = *s++;
  }
  release(&ftable.lock);
  return n;
}

int
filestat(struct file *f, struct stat *st)
{
  // A memfd has no inode, so the size is the only field with an answer. It is
  // the field that matters: mmap length and ftruncate round-trips are checked
  // against it, and a caller that fstat()s to find out how big the buffer is
  // gets the truth.
  if(f->type == FD_MEMFD){
    memset(st, 0, sizeof(*st));
    st->type = T_FILE;
    st->size = memfd_size(f->memfd_seg);
    st->nlink = 1;
    return 0;
  }
  if(f->type == FD_INODE){
    ilock(f->ip);
    stati(f->ip, st);
    iunlock(f->ip);
    return 0;
  }
  // An eventfd, timerfd, signalfd or epoll set: Linux calls these anonymous
  // inodes, and fstat succeeds on them with nothing much to say. A program
  // that fstat()s every descriptor it is handed should not fail on one.
  if(f->type == FD_EVENT){
    memset(st, 0, sizeof(*st));
    st->nlink = 1;
    return 0;
  }
  return -1;
}

// read(2) and write(2) on an open file, to or from *user* memory at `uaddr`.
//
// Only the copy routines touch user memory. A regular file and a memfd take
// the user address down to code that copies with them (readi/writei with
// user = 1, memfd_rw likewise, and the event descriptors, whose reads are
// already copy_to_user); a pipe, a socket and a device work in kernel memory,
// so their bytes go through a page here. Handing an event descriptor a kernel
// page made its own copy_to_user refuse it, every eventfd read failed, and a
// daemon spinning on that starved the disk driver's timed waits. A
// read through the page returns at most a page -- a short read, which POSIX
// allows of anything that is not a regular file, and only when the source has
// no more ready (see bounce_read) -- and a write goes a page at
// a time until it is all in, which keeps a pipe write of up to PIPE_BUF
// (4096, the page) atomic. These used to be handed the user address and
// write through it as if it were the kernel's own memory.

// `rd` a page at a time, copied out to `uaddr`: on while each page came back
// full and `more` says the source has the next one ready -- so a read never
// blocks where the same read into a large buffer would not have, and
// /dev/zero answers a 1 MiB read with 1 MiB as Linux does, not with a page.
static int
bounce_read(addr_t uaddr, int n, int (*rd)(struct file *, char *, int), struct file *f,
            int (*more)(struct file *))
{
  char *k = kalloc();
  if(!k)
    return -ENOMEM;
  int done = 0, r = 0;
  while(done < n){
    int c = n - done > PGSIZE ? PGSIZE : n - done;
    r = rd(f, k, c);
    if(r <= 0)
      break;
    if(copy_to_user(uaddr + done, k, (uint64)r) < 0){
      r = -EFAULT;
      break;
    }
    done += r;
    if(r < c || !more || !more(f))
      break;
  }
  kfree(k);
  return done > 0 ? done : r;
}

// `wr` a page at a time from `uaddr` until all `n` bytes are taken or it
// takes fewer than it was given.
static int
bounce_write(addr_t uaddr, int n, int (*wr)(struct file *, char *, int), struct file *f)
{
  char *k = kalloc();
  if(!k)
    return -ENOMEM;
  int done = 0, r = 0;
  while(done < n){
    int c = n - done > PGSIZE ? PGSIZE : n - done;
    if(copy_from_user(k, uaddr + done, (uint64)c) < 0){
      r = -EFAULT;
      break;
    }
    r = wr(f, k, c);
    if(r <= 0)
      break;
    done += r;
    if(r < c)
      break;
  }
  kfree(k);
  return done > 0 ? done : r;
}

static int k_pipe_read(struct file *f, char *k, int n) { return piperead(f->pipe, k, n); }
static int more_pipe(struct file *f) { return pipe_poll(f->pipe, f->readable, f->writable) & POLLIN; }
static int more_sock(struct file *f) { return sockreadable(f->sock); }
// A device with a readiness test is asked. The memory devices always have
// more: major 1's null, zero, full, random and urandom (minors 2, 5, 7, 8, 9)
// -- not the rest of major 1, which is the console and the terminals, where
// asking for a second page would wait for more typing. Anything else gets one
// page, which is a short read and allowed.
static int
more_dev(struct file *f)
{
  int m = f->ip->major, mi = f->ip->minor;
  if(m == PCIUSER_MAJOR)
    return pciuser_fready(f);
  if(devsw[m].ready)
    return devsw[m].ready(f->ip);
  return m == 1 && (mi == 2 || mi == 5 || mi == 7 || mi == 8 || mi == 9);
}
static int k_pipe_write(struct file *f, char *k, int n){ return pipewrite(f->pipe, k, n); }
static int k_sock_read(struct file *f, char *k, int n) { return sockread(f->sock, k, n); }
static int k_sock_write(struct file *f, char *k, int n){ return sockwrite(f->sock, k, n); }

// A device: the inode lock held across the call, the offset moved by it.
static int
k_dev_read(struct file *f, char *k, int n)
{
  ilock(f->ip);
  // /dev/pci's interrupts are the descriptor's own (pciuser.c, struct irqdev).
  int r = f->ip->major == PCIUSER_MAJOR ? pciuser_fread(f, f->ip, k, n)
                                        : devsw[f->ip->major].read(f->ip, f->off, k, n);
  if(r > 0)
    f->off += r;
  iunlock(f->ip);
  return r;
}

static int
k_input_read(struct file *f, char *k, int n)
{
  return input_read_at(f->ip->minor, &f->off, k, n);
}

static int
k_dev_write(struct file *f, char *k, int n)
{
  ilock(f->ip);
  int r = f->ip->major == PCIUSER_MAJOR ? pciuser_fwrite(f, n)
                                        : devsw[f->ip->major].write(f->ip, f->off, k, n);
  // An evdev file's offset is its read cursor. Writes such as keyboard
  // LED updates do not enqueue an input event or move that cursor.
  if(r > 0 && f->ip->major != INPUT_MAJOR)
    f->off += r;
  iunlock(f->ip);
  return r;
}

int
fileread(struct file *f, addr_t uaddr, int n)
{
  int r;

  if(f->readable == 0)
    return -1;
  // Before any lock below: see user_prefault().
  if(n > 0)
    user_prefault(uaddr, (uint64)n);

  if(f->type == FD_EVENT)
    return ev_read(f, (char *)uaddr, n);   /* copies with copy_to_user itself */

  // A memfd is a file: read() and write() move bytes in and out of the shared
  // pages, and the descriptor carries its own offset like any other. mmap is
  // what it is usually for, but a descriptor that refuses read() is a surprise
  // nobody needs.
  if(f->type == FD_MEMFD){
    r = memfd_rw(f->memfd_seg, 1, uaddr, f->off, n, 0);
    if(r > 0)
      f->off += r;
    return r;
  }

  // O_NONBLOCK on a pipe or a socket. Reported here rather than inside
  // piperead/sockread so that the blocking implementations stay unchanged:
  // this is a check of the same condition their sleep loops wait on, made one
  // level up. Writes still block -- fcntl documents that.
  if(f->type == FD_PIPE){
    // POLLHUP counts as readable here, and leaving it out was a bug: a pipe
    // whose writers have all gone is not "nothing yet", it is end of file, and
    // the answer to a read is 0. Told EAGAIN instead, a caller that polls and
    // reads spins forever waiting for an end that has already happened.
    // sockreadable() has always included the equivalent condition.
    if(f->nonblock &&
       !(pipe_poll(f->pipe, f->readable, f->writable) & (POLLIN | POLLHUP)))
      return -EAGAIN;
    return bounce_read(uaddr, n, k_pipe_read, f, more_pipe);
  }

  if(f->type == FD_SOCKET){
    if(f->nonblock && !sockreadable(f->sock))
      return -EAGAIN;
    return bounce_read(uaddr, n, k_sock_read, f, more_sock);
  }

  if(f->type == FD_INODE){
    ilock(f->ip);
    if(f->ip->type == 3){
      if(f->ip->major < 0 || f->ip->major >= NDEV || !devsw[f->ip->major].read){
        iunlock(f->ip);
        return -1;
      }

      // O_NONBLOCK. Without this a game that opens an input device
      // non-blocking and drains it once per frame stops dead on the first
      // frame -- it blocks in read() waiting for a key, and the result looks
      // exactly like a hung renderer rather than a blocking read.
      if(f->nonblock && devsw[f->ip->major].ready &&
         (f->ip->major == INPUT_MAJOR ? !input_ready_at(f->ip->minor, f->off)
          : f->ip->major == PCIUSER_MAJOR ? !pciuser_fready(f)
                                      : !devsw[f->ip->major].ready(f->ip))){
        iunlock(f->ip);
        return -EAGAIN;
      }
      iunlock(f->ip);
      // /dev/input reads from this file's own position: see input_read_at().
      if(f->ip->major == INPUT_MAJOR)
        return bounce_read(uaddr, n, k_input_read, f, 0);
      return bounce_read(uaddr, n, k_dev_read, f, more_dev);
    }

    if((f->ip->rwmode & 2) == 0){
      cprintf("SchOS: %s (pid %d): permission denied (read) on inode %d:%ld, rwmode %d\n",
              myproc()->name, myproc()->pid, (int)f->ip->dev, (long)f->ip->inum,
              (int)f->ip->rwmode);
      iunlock(f->ip);
      return -1;
    }

    // The on-disk `showmode` field (the old "recycle bin") is never consulted.
    // The filesystem copies straight to the caller; a buffer the program may
    // not write is EFAULT before anything is read, rather than a bare failure
    // from somewhere inside the copy.
    if(n > 0 && !access_ok_write(uaddr, (uint64)n)){
      iunlock(f->ip);
      return -EFAULT;
    }
    if((r = readi(f->ip, 1, uaddr, f->off, n)) > 0)
      f->off += r;
    iunlock(f->ip);
    return r;
  }

  panic("fileread");
}

int
filewrite(struct file *f, addr_t uaddr, int n)
{
  int r;

  if(f->writable == 0)
    return -1;
  if(n > 0)
    user_prefault(uaddr, (uint64)n);

  if(f->type == FD_EVENT)
    return ev_write(f, (char *)uaddr, n);  /* copies with copy_from_user itself */

  if(f->type == FD_MEMFD){
    r = memfd_rw(f->memfd_seg, 1, uaddr, f->off, n, 1);
    if(r > 0)
      f->off += r;
    return r;
  }

  if(f->type == FD_PIPE)
    return bounce_write(uaddr, n, k_pipe_write, f);

  // write(fd, buf, 0) on a datagram socket sends an empty datagram, as on
  // Linux: the bounce loop below would never call the socket for zero bytes.
  // udevd's workers report "done" exactly so (eudev's worker_message is an
  // empty struct); dropped, udevd thought every worker busy for ever and
  // stopped handling events after its twelfth -- coldplug, unplugs, all.
  if(f->type == FD_SOCKET && n == 0)
    return sockwrite(f->sock, "", 0);
  if(f->type == FD_SOCKET)
    return bounce_write(uaddr, n, k_sock_write, f);

  if(f->type == FD_INODE){
    ilock(f->ip);

    if(f->ip->type == 3){
      if(f->ip->major < 0 || f->ip->major >= NDEV || !devsw[f->ip->major].write){
        iunlock(f->ip);
        return -1;
      }
      iunlock(f->ip);
      return bounce_write(uaddr, n, k_dev_write, f);
    }

    if((f->ip->rwmode & 1) == 0){
      cprintf("SchOS: %s (pid %d): permission denied (write) on inode %d:%ld, rwmode %d\n",
              myproc()->name, myproc()->pid, (int)f->ip->dev, (long)f->ip->inum,
              (int)f->ip->rwmode);
      iunlock(f->ip);
      return -1;
    }
    iunlock(f->ip);

    // How much may go in one call is the filesystem's business. v1 is bounded
    // by its log; SchFS is not bounded at all and would rather have the lot,
    // because it makes one transaction out of whatever it is given.
    uint max = f->ip->ops->max_write;
    int i = 0;
    r = 0;
    while(i < n){
      int n1 = n - i;
      if(max && (uint)n1 > max)
        n1 = (int)max;

      ilock(f->ip);
      if (f->append)
        f->off = f->ip->size;           // under the lock: the end as it is now
      if ((r = writei(f->ip, 1, uaddr + i, f->off, n1)) > 0)
        f->off += r;

      iunlock(f->ip);

      if(r < 0)
        break;
      i += r;
      // Short means full. v1 and SchFS never wrote short, which is why this
      // was a panic; FAT does, when the volume or its root directory fills.
      // write(2) reports what went in, and the next call gets the error.
      if(r != n1)
        break;
    }
    if(i > 0){
      inotify_file(f, IN_MODIFY);
      return i;
    }
    return r < 0 ? r : -1;
  }
  panic("filewrite");
}

// poll(2) readiness for one open file. Returns a POLL* bitmask restricted
// to the requested events (plus error/hangup conditions, which POSIX says
// are always reported). Pipes and the console tty have real state; other
// inodes (regular files, block-ish devices) are always ready, per POSIX.
int
file_poll(struct file *f, int events)
{
  if(f->type == FD_EVENT)
    return ev_poll(f, events);

  if(f->type == FD_PIPE)
    return pipe_poll(f->pipe, f->readable, f->writable) &
           (events | POLLERR | POLLHUP);

  if(f->type == FD_SOCKET){
    int rev = 0;
    if(sockreadable(f->sock))
      rev |= POLLIN;
    // A stream socket is writable whenever it has a peer. The buffer can
    // still be full, in which case the write blocks -- same latitude poll()
    // has always had, and the same answer a pipe gives.
    if(sock_hup(f->sock))
      rev |= POLLHUP;
    else
      rev |= POLLOUT;
    return rev & (events | POLLERR | POLLHUP);
  }

  if(f->type == FD_INODE){
    // An input device is only readable when an event is waiting. Reporting it
    // always-ready -- which is what the generic answer below does -- turns a
    // poll loop into a busy loop that blocks in read().
    if(f->ip && f->ip->type == T_DEV && f->ip->major == INPUT_MAJOR){
      int rev = 0;
      if((events & POLLIN) && f->readable && input_ready_at(f->ip->minor, f->off))
        rev |= POLLIN;
      if(events & POLLOUT)
        rev |= POLLOUT;
      return rev;
    }

    if(f->ip && f->ip->type == T_DEV &&
       (f->ip->major == PTM_MAJOR || f->ip->major == PTS_MAJOR))
      return pty_poll(f->ip, events, f->readable, f->writable);

    // usbfs: writable when a completed URB is waiting, which is how libusb
    // learns a transfer finished (always-ready would spin its event loop),
    // and POLLERR | POLLHUP once the device is unplugged.
    if(f->ip && f->ip->type == T_DEV && f->ip->major == USBDEV_MAJOR)
      return usbdev_poll(f->ip->minor, events);

    // /dev/dsp is writable when the driver has room. ALSA's OSS plugin waits
    // in poll() for exactly this between periods.
    if(f->ip && f->ip->type == T_DEV && f->ip->major == AUDIO_MAJOR)
      return (events & POLLOUT) && f->writable && dsp_writable() ? POLLOUT : 0;

    if(f->ip && f->ip->type == T_DEV &&
       (f->ip->major == PCIUSER_MAJOR || f->ip->major == NETUSER_MAJOR ||
        f->ip->major == DRM_MAJOR)){
      int rev = (events & POLLIN) && f->readable &&
                devsw[f->ip->major].ready(f->ip) ? POLLIN : 0;
      return rev | ((events & POLLOUT) && f->writable ? POLLOUT : 0);
    }

    if(f->ip && f->ip->type == T_DEV && f->ip->major == CONSOLE){
      int rev = 0;
      if((events & POLLIN) && f->readable && console_input_ready(f->ip ? f->ip->minor : 1))
        rev |= POLLIN;
      if((events & POLLOUT) && f->writable)
        rev |= POLLOUT;
      return rev;
    }
    return events & (POLLIN | POLLOUT);
  }
  return POLLNVAL;
}
