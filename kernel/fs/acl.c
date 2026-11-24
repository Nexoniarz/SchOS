// SPDX-License-Identifier: GPL-2.0-or-later
//
// POSIX access control lists, as Linux keeps and enforces them.
//
// An ACL is stored as the extended attribute system.posix_acl_access (and, on
// a directory, system.posix_acl_default for what new entries inherit), in
// Linux's binary format: a 4-byte header holding version 2, then 8-byte
// entries of { u16 tag, u16 perm, u32 id }, sorted by tag and then id. So
// getfacl, setfacl, cp -a and tar --acls work unchanged, and a volume moved to
// Linux keeps its ACLs.
//
// The rules are POSIX.1e's, which are Linux's:
//
//   * the owner gets the USER_OBJ entry, and nothing else is consulted;
//   * a named USER entry for the caller gets its perms, limited by MASK;
//   * otherwise, if the caller is in the owning group or a named GROUP, any one
//     of those entries granting everything asked for is enough (limited by
//     MASK); matching some and being granted by none is a refusal;
//   * everyone else gets OTHER.
//
// The mode bits stay in step: the group bits *are* the MASK (or GROUP_OBJ
// when there is no mask), so chmod changes the ACL and setting an ACL changes
// the mode. An ACL that says no more than the mode is not stored at all.
//
// Only SchFS keeps ACLs. A filesystem whose inodes never set I_ACL_ACCESS
// costs nothing here: inode_permission does not come in.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "uapi/errno.h"
#include "uapi/stat.h"   /* T_DIR */

#define ACL_VERSION    2
#define ACL_USER_OBJ   0x01
#define ACL_USER       0x02
#define ACL_GROUP_OBJ  0x04
#define ACL_GROUP      0x08
#define ACL_MASK       0x10
#define ACL_OTHER      0x20
#define ACL_UNDEF_ID   0xffffffffu

// Enough for every ACL anyone writes by hand, and small enough to stay inline
// in the attribute record and on the stack: 4 + 32 * 8 = 260 bytes.
#define ACL_MAX_ENTRIES 32

struct acl_entry {
  ushort tag;
  ushort perm;
  uint   id;
};

struct acl {
  int              n;
  struct acl_entry e[ACL_MAX_ENTRIES];
};

static const char ACCESS_NAME[]  = "system.posix_acl_access";
static const char DEFAULT_NAME[] = "system.posix_acl_default";

static uint
rd32(const uchar *p)
{
  return (uint)p[0] | (uint)p[1] << 8 | (uint)p[2] << 16 | (uint)p[3] << 24;
}

static void
wr32(uchar *p, uint v)
{
  p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

// Parse and check, as posix_acl_valid does. Returns 0 or -EINVAL.
int
acl_parse(const void *buf, int len, struct acl *a)
{
  const uchar *p = buf;
  if (len < 4 || (len - 4) % 8 != 0 || rd32(p) != ACL_VERSION)
    return -EINVAL;
  a->n = (len - 4) / 8;
  if (a->n > ACL_MAX_ENTRIES)
    return -EINVAL;
  int have_user_obj = 0, have_group_obj = 0, have_other = 0, have_mask = 0;
  int named = 0;
  for (int i = 0; i < a->n; i++) {
    const uchar *q = p + 4 + 8 * i;
    a->e[i].tag  = (ushort)(q[0] | q[1] << 8);
    a->e[i].perm = (ushort)(q[2] | q[3] << 8);
    a->e[i].id   = rd32(q + 4);
    if (a->e[i].perm & ~7)
      return -EINVAL;
    // Sorted by tag, then by id within USER and GROUP: what libacl writes and
    // what the kernel insists on.
    if (i && (a->e[i].tag < a->e[i - 1].tag ||
              (a->e[i].tag == a->e[i - 1].tag &&
               (a->e[i].tag != ACL_USER && a->e[i].tag != ACL_GROUP))))
      return -EINVAL;
    if (i && a->e[i].tag == a->e[i - 1].tag && a->e[i].id <= a->e[i - 1].id)
      return -EINVAL;
    switch (a->e[i].tag) {
    case ACL_USER_OBJ:  have_user_obj++;  break;
    case ACL_GROUP_OBJ: have_group_obj++; break;
    case ACL_OTHER:     have_other++;     break;
    case ACL_MASK:      have_mask++;      break;
    case ACL_USER:
    case ACL_GROUP:     named++;          break;
    default:            return -EINVAL;
    }
  }
  if (have_user_obj != 1 || have_group_obj != 1 || have_other != 1 ||
      have_mask > 1 || (named && !have_mask))
    return -EINVAL;
  return 0;
}

static int
acl_encode(const struct acl *a, uchar *buf)
{
  wr32(buf, ACL_VERSION);
  for (int i = 0; i < a->n; i++) {
    uchar *q = buf + 4 + 8 * i;
    q[0] = a->e[i].tag; q[1] = a->e[i].tag >> 8;
    q[2] = a->e[i].perm; q[3] = a->e[i].perm >> 8;
    wr32(q + 4, a->e[i].id);
  }
  return 4 + 8 * a->n;
}

static struct acl_entry *
find_tag(struct acl *a, int tag)
{
  for (int i = 0; i < a->n; i++)
    if (a->e[i].tag == tag)
      return &a->e[i];
  return 0;
}

// The entry the group bits of the mode stand for.
static struct acl_entry *
group_bits_entry(struct acl *a)
{
  struct acl_entry *m = find_tag(a, ACL_MASK);
  return m ? m : find_tag(a, ACL_GROUP_OBJ);
}

// Three entries and no mask: the ACL says exactly what the mode says.
static int
acl_is_minimal(const struct acl *a)
{
  return a->n == 3;
}

static int
acl_load(struct inode *ip, const char *name, struct acl *a)
{
  uchar buf[4 + 8 * ACL_MAX_ENTRIES];
  unsigned len = 0;
  int r = schfs_kattr_get(ip->dev, ip->inum, name, strlen(name), buf,
                          sizeof(buf), &len);
  if (r != 1)
    return -ENODATA;
  return acl_parse(buf, (int)len, a);
}

static int
acl_store(struct inode *ip, const char *name, const struct acl *a)
{
  uchar buf[4 + 8 * ACL_MAX_ENTRIES];
  int len = acl_encode(a, buf);
  return schfs_kattr_set(ip->dev, ip->inum, name, strlen(name), buf,
                         (unsigned)len, 0) == 0 ? 0 : -EIO;
}

// The ACL part of inode_permission. Called with the inode locked, for a caller
// that is not root, only when the inode carries an access ACL. Returns 0,
// -EACCES, or 1 to mean "no usable ACL: use the mode bits".
int
acl_permission(struct inode *ip, int mask, uint who, int real)
{
  struct acl a;
  if (acl_load(ip, ACCESS_NAME, &a) != 0)
    return 1;

  struct acl_entry *m = find_tag(&a, ACL_MASK);
  uint maskperm = m ? m->perm : 7;

  if (who == ip->uid) {
    struct acl_entry *e = find_tag(&a, ACL_USER_OBJ);
    return (e->perm & mask) == (uint)mask ? 0 : -EACCES;
  }
  for (int i = 0; i < a.n; i++)
    if (a.e[i].tag == ACL_USER && a.e[i].id == who)
      return ((a.e[i].perm & maskperm) & mask) == (uint)mask ? 0 : -EACCES;

  int matched = 0;
  for (int i = 0; i < a.n; i++) {
    int hit = 0;
    if (a.e[i].tag == ACL_GROUP_OBJ)
      hit = in_group(ip->gid, real);
    else if (a.e[i].tag == ACL_GROUP)
      hit = in_group(a.e[i].id, real);
    if (!hit)
      continue;
    matched = 1;
    if (((a.e[i].perm & maskperm) & mask) == (uint)mask)
      return 0;
  }
  if (matched)
    return -EACCES;

  struct acl_entry *o = find_tag(&a, ACL_OTHER);
  return (o->perm & mask) == (uint)mask ? 0 : -EACCES;
}

// setxattr of system.posix_acl_access or _default, before anything is stored.
// Checks the value and keeps the mode in step. Returns 0 to store the value as
// given, 1 when it was absorbed into the mode and must not be stored (an ACL
// no richer than the mode), or a negative errno.
int
acl_set_hook(struct inode *ip, const char *name, const void *val, int len)
{
  int is_default = strcmp(name, DEFAULT_NAME) == 0;
  if (!is_default && strcmp(name, ACCESS_NAME) != 0)
    return 0;
  if (is_default && ip->type != T_DIR)
    return len ? -EACCES : 0;
  struct acl a;
  int r = acl_parse(val, len, &a);
  if (r < 0)
    return r;
  if (is_default) {
    ip->acl |= I_ACL_DEFAULT;
    return 0;
  }
  uint perm = inode_mode_bits(ip) & ~0777u;
  perm |= (uint)find_tag(&a, ACL_USER_OBJ)->perm << 6;
  perm |= (uint)group_bits_entry(&a)->perm << 3;
  perm |= (uint)find_tag(&a, ACL_OTHER)->perm;
  ip->mode = perm ? perm : 01000000;
  if (acl_is_minimal(&a)) {
    ip->acl &= ~I_ACL_ACCESS;
    schfs_kattr_del(ip->dev, ip->inum, ACCESS_NAME, sizeof(ACCESS_NAME) - 1);
    return 1;
  }
  ip->acl |= I_ACL_ACCESS;
  return 0;
}

// removexattr of an ACL: the flag goes with it.
void
acl_remove_hook(struct inode *ip, const char *name)
{
  if (strcmp(name, ACCESS_NAME) == 0)
    ip->acl &= ~I_ACL_ACCESS;
  else if (strcmp(name, DEFAULT_NAME) == 0)
    ip->acl &= ~I_ACL_DEFAULT;
}

// chmod on an inode with an access ACL rewrites the three entries the mode
// bits stand for, as posix_acl_chmod does: the group bits become the MASK.
void
acl_chmod(struct inode *ip)
{
  if (!(ip->acl & I_ACL_ACCESS))
    return;
  struct acl a;
  if (acl_load(ip, ACCESS_NAME, &a) != 0)
    return;
  uint m = inode_mode_bits(ip);
  find_tag(&a, ACL_USER_OBJ)->perm = (m >> 6) & 7;
  group_bits_entry(&a)->perm       = (m >> 3) & 7;
  find_tag(&a, ACL_OTHER)->perm    = m & 7;
  acl_store(ip, ACCESS_NAME, &a);
}

// A new inode in a directory with a default ACL inherits it, as
// posix_acl_create does: the umask is not applied, the requested mode limits
// the inherited entries instead, and a new directory inherits the default ACL
// as its own default. Returns the mode the inode ends up with. Both inodes are
// locked; `ip` has its number but no name yet.
uint
acl_inherit(struct inode *dp, struct inode *ip, uint mode)
{
  struct acl a;
  if (!(dp->acl & I_ACL_DEFAULT) || acl_load(dp, DEFAULT_NAME, &a) != 0)
    return mode & ~myproc()->umask;

  if (ip->type == T_DIR && acl_store(ip, DEFAULT_NAME, &a) == 0)
    ip->acl |= I_ACL_DEFAULT;

  struct acl_entry *u = find_tag(&a, ACL_USER_OBJ);
  struct acl_entry *g = group_bits_entry(&a);
  struct acl_entry *o = find_tag(&a, ACL_OTHER);
  u->perm &= (mode >> 6) & 7;
  g->perm &= (mode >> 3) & 7;
  o->perm &= mode & 7;
  uint out = (mode & ~0777u) | (uint)u->perm << 6 | (uint)g->perm << 3 | o->perm;
  if (!acl_is_minimal(&a) && acl_store(ip, ACCESS_NAME, &a) == 0)
    ip->acl |= I_ACL_ACCESS;
  return out;
}
