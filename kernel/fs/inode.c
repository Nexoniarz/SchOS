// SPDX-License-Identifier: GPL-2.0-or-later
//
// The VFS core: the inode cache, permissions, path lookup and the mount table.
// Every filesystem -- SchFS, FAT, procfs, devfs, sysfs -- sits under this
// through its struct fs_ops, and nothing above it learns which one it is
// talking to.
//
// This was the top and bottom of fs.c, around the original v1 filesystem
// (blocks, a redo log, extents and an HTree directory index, from xv6 and
// "New File System For XV6"). SchFS replaced v1 as the root, nothing could
// mount v1 any more, and on 2026-11-16 it was deleted; what is here is what
// every filesystem shares. docs/history/kernel.md has the story.

#include "core/types.h"
#include "arch/x86.h"
#include "core/defs.h"
#include "core/param.h"
#include "uapi/stat.h"
#include "core/spinlock.h"
#include "core/proc.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/buf.h"
#include "fs/fsstat.h"
#include "fs/file.h"
#include "fs/pagecache.h"
#include "fs/fat.h"
#include "uapi/errno.h"
#include "core/kmem.h"


// ===========================================================================
// Inode table
// ===========================================================================

// Every inode somebody holds, found by a hash on (dev, inum). One with no
// reference goes on the free list and out of the hash, so a lookup never has
// to skip it.
//
// This was NINODE entries searched end to end on every iget(), and "iget: no
// inodes" -- a panic -- when all 200 were held. Held means open, a cwd, an
// exec'd binary, or a directory some path walk is in the middle of, so 128
// processes with a few files each reached it. The table now starts as those
// NINODE and takes more from a slab cache when they are all held; it never
// gives them back, which costs 280 bytes for each inode that was ever held at
// once, and makes the panic mean "out of kernel memory".
#define INODE_NHASH 4096        // a power of two

struct {
  struct spinlock lock;
  struct inode    inode[NINODE];
  struct inode   *hash[INODE_NHASH];
  struct inode   *free;         // through hnext, ref 0
  struct inode   *all;          // through anext
  struct kmem_cache *more;
  uint            n;
} itable;

static inline uint
ihash(uint dev, uint64 inum)
{
  uint64 h = (inum ^ ((uint64)dev << 40)) * 0x9E3779B97F4A7C15ULL;
  return (uint)(h >> 52) & (INODE_NHASH - 1);
}

static void
inode_new(struct inode *ip)
{
  initsleeplock(&ip->lock, "inode");
  ip->anext = itable.all;
  itable.all = ip;
  ip->hnext = itable.free;
  itable.free = ip;
  itable.n++;
}

void
iinit(void)
{
  initlock(&itable.lock, "itable");
  for (int i = NINODE - 1; i >= 0; i--)
    inode_new(&itable.inode[i]);
}

// How many inode slots exist, for /proc/fsstat.
uint
inode_slots(void)
{
  return itable.n;
}

// The held inode for (dev, inum), or 0. Under itable.lock.
static struct inode *
ifind(uint dev, uint64 inum)
{
  for (struct inode *ip = itable.hash[ihash(dev, inum)]; ip; ip = ip->hnext)
    if (ip->dev == dev && ip->inum == inum)
      return ip;
  return 0;
}

static void
iunhash(struct inode *ip)
{
  struct inode **pp = &itable.hash[ihash(ip->dev, ip->inum)];
  while (*pp && *pp != ip)
    pp = &(*pp)->hnext;
  if (*pp)
    *pp = ip->hnext;
}

struct inode *iget(uint dev, uint64 inum);

// ===========================================================================
// Filesystem dispatch
//
// Every entry point below the syscall layer goes through ip->ops, which iget()
// picks from the device number; the public functions are the thin wrappers at
// the bottom of this file.
//
// The one rule worth stating: a filesystem's hooks are only ever called on
// inodes belonging to that filesystem, so none of them needs to check.
// ===========================================================================

// Defined in fs/schfs/vfs.c, which is only linked when SchFS is built in.
extern const struct fs_ops schfs_ops;
extern const struct fs_ops fat_ops;
// Defined in fs/procfs.c -- the synthetic /proc.
extern const struct fs_ops procfs_ops;
extern const struct fs_ops devfs_ops;
extern const struct fs_ops sysfs_ops;

// Is this filesystem read-only?
//
// A mounted snapshot is. Callers must ask *before* they start mutating: the
// create path allocates an inode and then panics if the dirlink fails, which is
// a reasonable assumption about a writable filesystem and a crash on a
// read-only one.
int
fs_readonly(uint dev)
{
  return SCHFS_IS_SNAP_DEV(dev) || (FAT_IS_DEV(dev) && fat_readonly(dev));
}

// ===========================================================================
// Permissions
// ===========================================================================

// Is `gid` the caller's group, effective or supplementary? `real` asks about
// the real group instead of the effective one -- access(2) does.
int
in_group(uint gid, int real)
{
  struct proc *p = myproc();

  if (p == 0)
    return 1;
  if (gid == (real ? p->gid : p->egid))
    return 1;
  for (int i = 0; i < p->ngroups; i++)
    if (p->groups[i] == gid)
      return 1;
  return 0;
}

// The permission bits of an inode, 07777, as stat reports them. A filesystem
// that keeps real ones (SchFS) supplies them; the rest are made up from the
// type, which is what stat has always done. A mode that was recorded as "no
// bits" is 01000000, which masks to zero here.
uint
inode_mode_bits(struct inode *ip)
{
  if (ip->mode)
    return ip->mode & 07777;
  switch (ip->type) {
  case T_DIR:     return FAT_IS_DEV(ip->dev) ? 0777 : 0755;
  case T_DEV:     return 0666;
  case T_SYMLINK: return 0777;
  case T_SOCK:    return 0755;
  }
  // A volume that cannot say who owns anything is everyone's: FAT on a USB
  // stick was usable by whoever was logged in, and still is.
  if (FAT_IS_DEV(ip->dev))
    return 0777;
  return (ip->rwmode & 2) ? 0755 : 0555;
}

// May the caller do `mask` (4 read, 2 write, 1 execute or search) to this
// inode? 0, or -EACCES. The caller holds the inode lock or knows it will not
// change under it.
//
// Root may read and write anything, and may execute a file only if somebody
// can -- the same rule Linux applies, so that a data file does not become a
// program because root asked.
int
inode_permission(struct inode *ip, int mask, int real)
{
  struct proc *p = myproc();
  uint m = inode_mode_bits(ip);
  uint who = p ? (real ? p->uid : p->euid) : 0;

  if (p == 0 || who == 0) {
    if ((mask & 1) && ip->type != T_DIR && !(m & 0111))
      return -EACCES;
    return 0;
  }
  if (ip->acl & I_ACL_ACCESS) {
    int r = acl_permission(ip, mask, who, real);
    if (r != 1)
      return r;
  }
  if (who == ip->uid)
    m >>= 6;
  else if (in_group(ip->gid, real))
    m >>= 3;
  return ((m & 7) & (uint)mask) == (uint)mask ? 0 : -EACCES;
}

// Superuser-only operations: mount, reboot, settimeofday and the rest.
int
capable(void)
{
  return myproc() == 0 || myproc()->euid == 0;
}

static const struct fs_ops *
ops_for(uint dev)
{
  // Every mounted SchFS volume, and every mounted snapshot. One table serves
  // them all: the operations take an inode, an inode carries its device, and
  // kmount.c turns that device into the right volume.
  if (SCHFS_IS_ANY_DEV(dev)) return &schfs_ops;
  if (dev == PROCFS_DEV) return &procfs_ops;
  if (dev == DEVFS_DEV)  return &devfs_ops;
  if (dev == SYSFS_DEV)  return &sysfs_ops;
  if (FAT_IS_DEV(dev))   return &fat_ops;
  // v1 used to be the answer for everything else. It is gone, so a device
  // number nobody serves is a kernel bug, and reading it as some filesystem's
  // inode would turn that bug into silent corruption.
  panic("ops_for: no filesystem on this device");
}


// ===========================================================================
// iget / idup / ilock / iunlock / iput
// ===========================================================================

struct inode *
iget(uint dev, uint64 inum)
{
  struct inode *ip, *empty;

  acquire(&itable.lock);
  if ((ip = ifind(dev, inum)) != 0) {
    ip->ref++;
    release(&itable.lock);
    return ip;
  }

  if ((empty = itable.free) != 0) {
    itable.free = empty->hnext;
  } else {
    // The slab allocator takes only its own lock and kalloc's.
    if (itable.more == 0)
      itable.more = kmem_cache_create("inode", sizeof(struct inode));
    if (itable.more == 0 || (empty = kmem_cache_alloc(itable.more)) == 0)
      panic("iget: no inodes");
    memset(empty, 0, sizeof *empty);
    inode_new(empty);
    itable.free = empty->hnext;
  }

  ip        = empty;
  ip->hnext = itable.hash[ihash(dev, inum)];
  itable.hash[ihash(dev, inum)] = ip;
  ip->dev   = dev;
  ip->inum  = inum;
  ip->ref   = 1;
  FSSTAT_TAKE(fsstat.inode_used, fsstat.inode_peak);   // 0 -> 1
  ip->valid = 0;
  ip->ops   = ops_for(dev);
  release(&itable.lock);
  return ip;
}

// Is (dev, inum) in the inode cache with a reference? For a filesystem that
// keeps its own table of inode numbers and wants to know which it can drop.
int
iheld(uint dev, uint64 inum)
{
  int held = 0;
  acquire(&itable.lock);
  held = ifind(dev, inum) != 0;
  release(&itable.lock);
  return held;
}

// Is anything on dev held, other than `except` (a mounted root, which the
// mount itself holds)? For umount.
int
ibusy(uint dev, uint64 except)
{
  int busy = 0;
  acquire(&itable.lock);
  for (struct inode *ip = itable.all; ip; ip = ip->anext)
    if (ip->ref > 0 && ip->dev == dev && ip->inum != except) {
      busy = 1;
      break;
    }
  release(&itable.lock);
  return busy;
}

struct inode *
idup(struct inode *ip)
{
  acquire(&itable.lock);
  ip->ref++;
  release(&itable.lock);
  return ip;
}
void
ilock(struct inode *ip)
{
  if (ip == 0 || ip->ref < 1)
    panic("ilock");

  acquiresleep(&ip->lock);

  if (ip->valid == 0) {
    ip->mode = 0;
    ip->uid = ip->gid = 0;
    ip->blockdev = 0;            // only filesystems that keep it set it
    ip->acl = 0;
    ip->ops->iload(ip);
  }
}

void
iunlock(struct inode *ip)
{
  if (ip == 0 || !holdingsleep(&ip->lock) || ip->ref < 1)
    panic("iunlock");
  releasesleep(&ip->lock);
}

void
iput(struct inode *ip)
{
  acquire(&itable.lock);

  if (ip->ref == 1 && ip->valid && ip->nlink == 0) {
    acquiresleep(&ip->lock);
    release(&itable.lock);

    // Its cached pages go with it; one still mapped is freed when unmapped.
    pagecache_forget(ip->dev, ip->inum);
    ip->ops->ifree(ip);
    ip->valid = 0;

    releasesleep(&ip->lock);
    acquire(&itable.lock);
  }

  if (--ip->ref == 0) {
    FSSTAT_DROP(fsstat.inode_used);
    iunhash(ip);
    ip->hnext = itable.free;
    itable.free = ip;
  }
  release(&itable.lock);
}

void
iunlockput(struct inode *ip)
{
  iunlock(ip);
  iput(ip);
}

// ===========================================================================
// stati
// ===========================================================================

void
stati(struct inode *ip, struct stat *st)
{
  struct stat kst;
  memset(&kst, 0, sizeof(kst));

  kst.dev       = ip->dev;
  kst.ino       = ip->inum;
  kst.type      = ip->type;
  kst.nlink     = ip->nlink;
  kst.size      = ip->size;
  kst.rwmode    = ip->rwmode;
  kst.supermode = ip->supermode;
  kst.showmode  = ip->showmode;
  // The native stat carries seconds; Linux programs get the nanoseconds
  // through stati_linux and statx.
  kst.atime     = (uint)ip->atime.tv_sec;
  kst.mtime     = (uint)ip->mtime.tv_sec;
  kst.ctime     = (uint)ip->ctime.tv_sec;

  for (int i = 0; i < NDIRECT + 3; i++)
    kst.addrs[i] = ip->addrs[i];

  memmove(st, &kst, sizeof(kst));
}

// Compare two path components. The bound is the longest name the VFS passes
// around; it was v1's 30-byte DIRSIZ, which nothing stores any more.
int
namecmp(const char *s, const char *t)
{
  return strncmp(s, t, VFS_NAME_MAX + 1);
}

// ===========================================================================
// Path lookup
// ===========================================================================

// Copy the next component of `path` into `name` (VFS_NAME_MAX + 1 bytes) and
// return what follows it, or 0 at the end. A component longer than
// VFS_NAME_MAX sets *toolong and ends the walk.
static char *
skipelem(char *path, char *name, int *toolong)
{
  char *s;
  int  len;

  while (*path == '/')
    path++;
  if (*path == 0)
    return 0;
  s = path;
  while (*path != '/' && *path != 0)
    path++;
  len = path - s;
  if (len > VFS_NAME_MAX) {
    *toolong = 1;
    return 0;
  }
  memmove(name, s, len);
  name[len] = 0;
  while (*path == '/')
    path++;
  return path;
}

// ===========================================================================
// Mount table
//
// A mount is a substitution made during path resolution: when the walk lands on
// a directory that is a mount point, it continues from the mounted filesystem's
// root instead. Nothing on either disk records it, so unmounting is forgetting.
//
// The reverse direction matters as much as the forward one. ".." at the root of
// a mounted filesystem has to leave it, and the mounted filesystem has no idea
// it is mounted anywhere -- SchFS would answer with its own root, which is how
// a subtree becomes a place you can walk into and never out of.
// ===========================================================================

#define NMOUNT 32

static struct {
  struct spinlock lock;
  struct {
    int    used;
    uint   dev;      // device holding the mount point directory
    uint64 inum;     // the mount point directory itself
    uint   fsdev;    // device of the filesystem mounted on it
    uint64 root;     // that filesystem's root inode
    // What userland called it. Resolution never needs these -- it works in
    // (dev, inum) -- but /proc/mounts does, and a path cannot be recovered from
    // an inode without walking the whole tree backwards. So the strings are
    // kept at mount time, when the caller still has them.
    char   path[MAXPATH];
    char   source[MAXPATH];
    char   type[16];
    // The root of whoever mounted it, 0 for the system's. One filesystem can
    // be mounted twice -- /dev, and /dev again inside a chroot -- and ".."
    // out of its root has to know which mount it is leaving. See mount_up().
    uint   ctxdev;
    uint64 ctxinum;
  } m[NMOUNT];
} mtable;

// Copy a string into a fixed field, always NUL-terminating.
static void
mstrcpy(char *dst, const char *src, int cap)
{
  int i = 0;
  if (src)
    for (; i < cap - 1 && src[i]; i++)
      dst[i] = src[i];
  dst[i] = '\0';
}

void
mountinit(void)
{
  initlock(&mtable.lock, "mtable");
}

// Attach `fsdev`:`root` over the directory `dev`:`inum`.
int
mount_add(uint dev, uint64 inum, uint fsdev, uint64 root,
          const char *path, const char *source, const char *type)
{
  // The lookup that found the mount point already crossed any mount on it,
  // so mounting devtmpfs on /dev a second time lands on devtmpfs's own root.
  // That stacked it on itself and listed it twice in /proc/mounts.
  if (dev == fsdev && inum == root)
    return -1;
  acquire(&mtable.lock);
  for (int i = 0; i < NMOUNT; i++)
    if (mtable.m[i].used && mtable.m[i].dev == dev &&
        mtable.m[i].inum == inum) {
      release(&mtable.lock);
      return -1;                        /* already mounted there */
    }
  for (int i = 0; i < NMOUNT; i++)
    if (!mtable.m[i].used) {
      mtable.m[i].used  = 1;
      mtable.m[i].dev   = dev;
      mtable.m[i].inum  = inum;
      mtable.m[i].fsdev = fsdev;
      mtable.m[i].root  = root;
      mstrcpy(mtable.m[i].path,   path,   MAXPATH);
      mstrcpy(mtable.m[i].source, source, MAXPATH);
      mstrcpy(mtable.m[i].type,   type,   16);
      struct inode *r = myproc() ? myproc()->root : 0;
      mtable.m[i].ctxdev  = r ? r->dev : 0;
      mtable.m[i].ctxinum = r ? r->inum : 0;
      release(&mtable.lock);
      return 0;
    }
  release(&mtable.lock);
  return -1;                            /* table full */
}

// Walk the mount table for /proc/mounts. Returns 0 and fills the caller's
// buffers for entry `i`, or -1 when there is no such entry.
//
// An index rather than a callback because the caller formats into a growing
// string buffer and must not hold this lock while doing it.
int
mount_get(int i, char *path, char *source, char *type, uint *fsdev)
{
  if (i < 0 || i >= NMOUNT)
    return -1;
  acquire(&mtable.lock);
  if (!mtable.m[i].used) {
    release(&mtable.lock);
    return -1;
  }
  mstrcpy(path,   mtable.m[i].path,   MAXPATH);
  mstrcpy(source, mtable.m[i].source, MAXPATH);
  mstrcpy(type,   mtable.m[i].type,   16);
  if (fsdev)
    *fsdev = mtable.m[i].fsdev;
  release(&mtable.lock);
  return 0;
}

// Detach by naming the *mounted* filesystem's root, which is what a path to
// the mount point resolves to once the mount exists. Naming the covered
// directory instead is not possible from userland: the whole point of the
// mount is that the path no longer reaches it.
int
mount_del_by_root(uint fsdev, uint64 root)
{
  acquire(&mtable.lock);
  for (int i = 0; i < NMOUNT; i++)
    if (mtable.m[i].used && mtable.m[i].fsdev == fsdev &&
        mtable.m[i].root == root) {
      mtable.m[i].used = 0;
      release(&mtable.lock);
      return 0;
    }
  release(&mtable.lock);
  return -1;
}

// If dev:inum is a mount point, hand back what is mounted on it.
static int
mount_down(uint dev, uint64 inum, uint *fsdev, uint64 *root)
{
  acquire(&mtable.lock);
  for (int i = 0; i < NMOUNT; i++)
    if (mtable.m[i].used && mtable.m[i].dev == dev &&
        mtable.m[i].inum == inum) {
      *fsdev = mtable.m[i].fsdev;
      *root  = mtable.m[i].root;
      release(&mtable.lock);
      return 1;
    }
  release(&mtable.lock);
  return 0;
}

// If dev:inum is a mounted filesystem's root, hand back the directory it
// covers, so ".." can climb out of it.
static int
mount_up(uint dev, uint64 inum, uint *pdev, uint64 *pinum)
{
  // Of several mounts of the same filesystem, the one made under the
  // caller's own root. namex_from() asks this only for a walk that started
  // inside a mount; one that crossed into it knows which mount it took.
  struct inode *r = myproc() ? myproc()->root : 0;
  uint   cdev  = r ? r->dev : 0;
  uint64 cinum = r ? r->inum : 0;
  int found = -1;

  acquire(&mtable.lock);
  for (int i = 0; i < NMOUNT; i++)
    if (mtable.m[i].used && mtable.m[i].fsdev == dev &&
        mtable.m[i].root == inum) {
      if (found < 0 ||
          (mtable.m[i].ctxdev == cdev && mtable.m[i].ctxinum == cinum))
        found = i;
    }
  if (found >= 0) {
    *pdev  = mtable.m[found].dev;
    *pinum = mtable.m[found].inum;
  }
  release(&mtable.lock);
  return found >= 0;
}

// Follow every mount stacked on this inode, releasing each one as we go. A
// loop rather than a single step because nothing stops a second filesystem
// being mounted on the first one's root.
// The mounts one lookup has crossed, innermost last, so that ".." leaves each
// the way the walk came in. See namex_from().
#define NCROSS 16
struct crossing {
  int n;
  struct { uint rdev; uint64 rinum; uint cdev; uint64 cinum; } c[NCROSS];
};

static struct inode *
mount_cross_rec(struct inode *ip, struct crossing *x)
{
  uint   fsdev;
  uint64 root;
  int    hops = 0;

  while (mount_down(ip->dev, ip->inum, &fsdev, &root)) {
    if (++hops > NMOUNT)
      break;                            /* mounts stacked in a cycle */
    if (x && x->n < NCROSS) {
      x->c[x->n].rdev = fsdev;  x->c[x->n].rinum = root;
      x->c[x->n].cdev = ip->dev; x->c[x->n].cinum = ip->inum;
      x->n++;
    }
    struct inode *next = iget(fsdev, root);
    iput(ip);
    ip = next;
  }
  return ip;
}

// Where an absolute path starts: the caller's root, or the system's.
static struct inode *
root_inode(void)
{
  struct proc *p = myproc();
  if (p && p->root)
    return idup(p->root);
  return iget(SCHFS_DEV, schfs_kroot(SCHFS_DEV));
}

static int
is_proc_root(struct inode *ip)
{
  struct proc *p = myproc();
  return p && p->root && ip->dev == p->root->dev && ip->inum == p->root->inum;
}

// Resolves `path` starting from `start` (idup'd internally — caller keeps
// ownership of its own reference) rather than always `myproc()->cwd`. This is
// what makes a real (non-AT_FDCWD) dirfd argument to the *at() syscalls
// actually work: an absolute path still resolves from root either way.
//
// Symlinks are followed the way Linux follows them. One in the middle of the
// path always is; the last component only when `follow` says so, since
// lstat(), readlink(), unlink() and friends want the link itself. A relative
// target is resolved from the directory that holds the link, not from the
// caller's cwd, and more than MAXSYMLINKS of them in one lookup is ELOOP.
//
// The link is read with no directory locked: the walk only ever holds a
// reference to the directory it is in, so re-entering it costs nothing.
#define MAXSYMLINKS 40

static struct inode *
namex_from(struct inode *start, char *path, int nameiparent, char *name,
           int follow, int *err)
{
  struct inode *ip, *next;
  int links = 0, toolong = 0;

  if (err)
    *err = ENOENT;
  if (strnlen(path, VFS_PATH_MAX) >= VFS_PATH_MAX) {
    if (err)
      *err = ENAMETOOLONG;
    return 0;
  }

  // A private copy, because following a link rewrites what is left of it.
  // A page each rather than on the stack: PATH_MAX twice over is the whole of
  // a kernel stack's slack, and a page is exactly PATH_MAX.
  char *safe = kalloc(), *tgt = 0;
  if (!safe) {
    if (err)
      *err = ENOMEM;
    return 0;
  }
  safestrcpy(safe, path, VFS_PATH_MAX);
  char *spath = safe;

  // Root is a SchFS object, not a v1 inode. ops_for(SCHFS_DEV) then routes
  // every operation on it through schfs_ops, which is the whole point: the v1
  // format code in this file is no longer reachable from `/`.
  struct crossing x;
  x.n = 0;
  ip = (*spath == '/') ? root_inode() : idup(start);
  // The root itself can be a mount point, and a relative walk can start on one.
  ip = mount_cross_rec(ip, &x);

  while ((spath = skipelem(spath, name, &toolong)) != 0) {
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
      // ".." at a chroot's root is the root: that is what makes it one.
      if (is_proc_root(ip))
        continue;
      // ".." out of a mounted filesystem's root leaves it. The filesystem down
      // there does not know it is mounted anywhere and would answer with its
      // own root, which turns the mount into a subtree you can enter and never
      // leave. Step up to the covered directory first and resolve ".." there
      // -- the one this walk came in through, if it did, since the same
      // filesystem can be mounted in more than one place.
      uint   pdev;
      uint64 pinum;
      int    up = 0;
      if (x.n > 0 && x.c[x.n - 1].rdev == ip->dev &&
          x.c[x.n - 1].rinum == ip->inum) {
        x.n--;
        pdev = x.c[x.n].cdev;
        pinum = x.c[x.n].cinum;
        up = 1;
      } else {
        up = mount_up(ip->dev, ip->inum, &pdev, &pinum);
      }
      if (up) {
        struct inode *cover = iget(pdev, pinum);
        iput(ip);
        ip = cover;
        // The covered directory may itself be the chroot's root -- a chroot
        // made at a mount point.
        if (is_proc_root(ip))
          continue;
      }
    }

    ilock(ip);
    if (ip->type != T_DIR) {
      iunlockput(ip);
      if (err)
        *err = ENOTDIR;
      goto fail;
    }
    // Searching a directory takes its execute bit. The directory that holds
    // the final name is searched too, even when the caller only wants its
    // inode: nothing under a directory you cannot enter is yours to name.
    if (inode_permission(ip, 1, 0) < 0) {
      iunlockput(ip);
      if (err)
        *err = EACCES;
      goto fail;
    }
    if (nameiparent && *spath == '\0') {
      iunlock(ip);
      goto out;
    }
    if ((next = dirlookup(ip, name, 0)) == 0) {
      iunlockput(ip);
      goto fail;
    }
    iunlock(ip);
    next = mount_cross_rec(next, &x);

    ilock(next);
    if (next->type != T_SYMLINK || (*spath == '\0' && (!follow || nameiparent))) {
      iunlock(next);
      iput(ip);
      ip = next;
      continue;
    }

    // A link: put its target in front of what is left of the path and carry
    // on from the directory it was found in, or from root.
    if (!tgt && !(tgt = kalloc())) {
      iunlockput(next);
      iput(ip);
      if (err)
        *err = ENOMEM;
      goto fail;
    }
    int len = (++links > MAXSYMLINKS) ? -1
            : readi(next, 0, (uint64)tgt, 0, VFS_PATH_MAX - 1);
    iunlockput(next);
    int rest = strlen(spath);
    if (len <= 0 || len + 1 + rest >= VFS_PATH_MAX) {
      iput(ip);
      if (err)
        *err = len < 0 ? ELOOP : len == 0 ? ENOENT : ENAMETOOLONG;
      goto fail;
    }
    tgt[len] = '\0';
    if (rest) {
      tgt[len] = '/';
      memmove(tgt + len + 1, spath, rest + 1);
    }
    memmove(safe, tgt, strlen(tgt) + 1);
    spath = safe;
    if (*spath == '/') {
      iput(ip);
      x.n = 0;
      ip = mount_cross_rec(root_inode(), &x);
    }
  }

  if (toolong) {
    iput(ip);
    if (err)
      *err = ENAMETOOLONG;
    goto fail;
  }
  if (nameiparent) {
    iput(ip);
    goto fail;
  }
out:
  kfree(safe);
  if (tgt)
    kfree(tgt);
  return ip;
fail:
  kfree(safe);
  if (tgt)
    kfree(tgt);
  return 0;
}

static struct inode *
namex(char *path, int nameiparent, char *name)
{
  return namex_from(myproc()->cwd, path, nameiparent, name, 0, 0);
}

struct inode *
namei(char *path)
{
  char name[VFS_NAME_MAX + 1];
  return namex(path, 0, name);
}

struct inode *
nameiparent(char *path, char *name)
{
  return namex(path, 1, name);
}

// dirfd-relative counterparts, for the *at() syscalls (openat/fstatat/
// unlinkat/...) when given a real directory fd instead of AT_FDCWD.
struct inode *
nameifrom(struct inode *start, char *path)
{
  char name[VFS_NAME_MAX + 1];
  return namex_from(start, path, 0, name, 0, 0);
}

struct inode *
nameiparentfrom(struct inode *start, char *path, char *name)
{
  return namex_from(start, path, 1, name, 0, 0);
}

// The lookup open(), stat(), chdir() and exec() want: a final symlink is
// followed too, and on failure `*err` says why (ENOENT, ENOTDIR, ELOOP,
// ENAMETOOLONG), so a loop is not reported as a missing file.
struct inode *
nameifollow(struct inode *start, char *path, int *err)
{
  char name[VFS_NAME_MAX + 1];
  return namex_from(start ? start : myproc()->cwd, path, 0, name, 1, err);
}

// ===========================================================================
// Public entry points
//
// Thin wrappers over ip->ops. Everything above the filesystem layer calls
// these and never learns which filesystem it is talking to; adding another one
// is a new fs_ops table and nothing else.
// ===========================================================================

void
iupdate(struct inode *ip)
{
  ip->ops->istore(ip);
}

// The current time, as the VFS stamps it: the TSC-derived wall clock, to the
// nanosecond.
void
inode_now(struct timespec64 *ts)
{
  uint64 sec = 0, nsec = 0;
  wallclock_ns(&sec, &nsec);
  ts->tv_sec  = (int64)sec;
  ts->tv_nsec = (long)nsec;
}

// Stamp the times `what` names with now and write the inode back, as Linux's
// file_update_time and inode_set_ctime_current do. The caller holds the lock.
// Nothing on a read-only mount: a snapshot's times are its own.
void
itouch(struct inode *ip, int what)
{
  if (fs_readonly(ip->dev))
    return;
  struct timespec64 now;
  inode_now(&now);
  if (what & IT_ATIME) ip->atime = now;
  if (what & IT_MTIME) ip->mtime = now;
  if (what & IT_CTIME) ip->ctime = now;
  iupdate(ip);
}

static int
ts_le(const struct timespec64 *a, const struct timespec64 *b)
{
  return a->tv_sec < b->tv_sec ||
         (a->tv_sec == b->tv_sec && a->tv_nsec <= b->tv_nsec);
}

// relatime, Linux's default since 2.6.30: a read moves atime only when it is
// not already newer than the last change, or is a day old. Every read writing
// metadata would make reading as costly as writing -- on a copy-on-write
// filesystem, a new path to the root per read -- and the cases that actually
// look at atime (mail readers, tmpreaper) only ask "read since modified?".
static void
iaccess(struct inode *ip)
{
  if ((ip->iflags & FS_NOATIME_FL) || fs_readonly(ip->dev))
    return;
  struct timespec64 now;
  inode_now(&now);
  if (ts_le(&ip->atime, &ip->mtime) || ts_le(&ip->atime, &ip->ctime) ||
      now.tv_sec - ip->atime.tv_sec >= 24 * 60 * 60)
    itouch(ip, IT_ATIME);
}

// Reads and writes meet the page cache (kernel/fs/pagecache.c) at these two
// points: stores through a shared mapping reach the file first, and writes
// refresh any cached pages they touch.
static int
readi_data(struct inode *ip, int user_dst, uint64 dst, uint64 off, uint n)
{
  int cached = pagecache_read(ip, user_dst, dst, off, n);
  if (cached < 0 || (uint)cached == n || (cached && off + cached == ip->size))
    return cached;

  int error = pagecache_before_io(ip, off + cached, n - cached);
  if (error)
    return cached ? cached : error;
  int rest = ip->ops->read(ip, user_dst, dst + cached, off + cached, n - cached);
  return rest < 0 ? (cached ? cached : rest) : cached + rest;
}

int
readi(struct inode *ip, int user_dst, uint64 dst, uint64 off, uint n)
{
  if (ip->type != T_FILE)
    return ip->ops->read(ip, user_dst, dst, off, n);
  int r = readi_data(ip, user_dst, dst, off, n);
  // Only reads a program asked for: the kernel reading an ELF header or a
  // script's first line is not somebody reading the file.
  if (r > 0 && user_dst)
    iaccess(ip);
  return r;
}

int
writei(struct inode *ip, int user_src, uint64 src, uint64 off, uint n)
{
  if (ip->type == T_FILE) {
    int error = pagecache_before_io(ip, off, n);
    if (error)
      return error;
  }
  int r = ip->ops->write(ip, user_src, src, off, n);
  if (ip->type == T_FILE && r > 0) {
    pagecache_after_write(ip, off, (uint)r);
    itouch(ip, IT_MTIME | IT_CTIME);
  }
  return r;
}

void
itrunc(struct inode *ip)
{
  if (ip->type == T_FILE)
    pagecache_truncate(ip, 0);
  ip->ops->truncate(ip, 0);
  if (ip->type == T_FILE)
    itouch(ip, IT_MTIME | IT_CTIME);
}

void
itrunc_to(struct inode *ip, uint64 newsize)
{
  if (ip->type == T_FILE)
    pagecache_truncate(ip, newsize);
  ip->ops->truncate(ip, newsize);
  if (ip->type == T_FILE)
    itouch(ip, IT_MTIME | IT_CTIME);
}

struct inode *
dirlookup(struct inode *dp, char *name, uint *poff)
{
  return dp->ops->dirlookup(dp, name, poff);
}

// A directory whose entries change has changed: both of its times move, as
// POSIX requires of link, unlink, rename, mkdir and rmdir. The object the
// entry names gets its ctime from the caller, which holds it.
int
dirlink(struct inode *dp, char *name, uint64 inum)
{
  int r = dp->ops->dirlink(dp, name, inum);
  if (r == 0)
    itouch(dp, IT_MTIME | IT_CTIME);
  return r;
}

int
dirunlink(struct inode *dp, char *name, uint off)
{
  int r = dp->ops->dirunlink(dp, name, off);
  if (r == 0)
    itouch(dp, IT_MTIME | IT_CTIME);
  return r;
}

int
dirempty(struct inode *dp)
{
  return dp->ops->dirempty(dp);
}

int
getdents(struct inode *dp, char *out, int cap, uint64 *poff)
{
  return dp->ops->getdents(dp, out, cap, poff);
}

// The device decides the filesystem, so a caller that wants an object on a
// particular volume names that volume rather than a filesystem.
struct inode *
ialloc(uint dev, short type)
{
  return ops_for(dev)->ialloc(dev, type);
}
