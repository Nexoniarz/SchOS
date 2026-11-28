// SPDX-License-Identifier: GPL-2.0-or-later
//
// lib/ and the small kernel services the DRM core stands on: red-black trees,
// idr/ida/xarray, sorting, strings, user copies, slab caches, rw locks, timers,
// and the data symbols a module only reads. See ldls/kpi/kpi.h, and rule 3:
// the names, arguments and the meaning of each return value are Linux's; the
// implementations are written here, from those contracts.
//
// What "user memory" means here: a hosted driver's ioctls are called by LDLS
// with buffers in this same process, so copy_from_user is a copy. The address
// limit is the user half of the address space, as on Linux.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "btf.h"
#include "kpi.h"

typedef __builtin_va_list va_list;
#define va_start(a, l) __builtin_va_start(a, l)
#define va_end(a)      __builtin_va_end(a)

extern void *kpi_kmalloc(unsigned long n, unsigned int flags);
extern void  kpi_kfree(void *p);
extern unsigned long kpi_alloc_size(const void *p);
extern int   kpi_vsnprintf(char *buf, unsigned long cap, const char *f, va_list ap);
extern char *kpi_kvasprintf(const char *f, va_list ap);
extern int   kpi_start_thread(void (*run)(void *), void *arg, int *clear_tid, void **stack);
extern void  kpi_thread_yield(void);
extern void *kpi_system_wq;

#define ERR_PTR(e) ((void *)(long)(e))
#define KPI_PAGE_TO_VA(p) ((unsigned long)(((unsigned long)(p) >> 6) << 12))
#define KPI_VA_TO_PAGE(v) ((void *)((((unsigned long)(v)) >> 12) << 6))

static unsigned long slen(const char *s) { unsigned long n = 0; while (s && s[n]) n++; return n; }

// --- paravirt -----------------------------------------------------------------------
//
// A paravirt kernel's modules call some privileged operations through pv_ops,
// a table the kernel fills at boot and patches into direct code at module load.
// LDLS does neither, so the calls go through the table: every slot is a bare
// `ret`, except the one these modules use -- irq.save_fl, whose offset comes
// from BTF -- which returns the flags in %rax and touches nothing else, as its
// callee-saved convention requires.
__asm__(".text\n.globl kpi_pv_save_fl\nkpi_pv_save_fl:\n\tpushfq\n\tpopq %rax\n\tret\n"
        ".globl kpi_pv_ret\nkpi_pv_ret:\n\tret\n");
extern void kpi_pv_save_fl(void), kpi_pv_ret(void);
static void *pv_ops_table[256];
static unsigned pv_save_fl = ~0u;

// --- layouts --------------------------------------------------------------------

static struct {
  unsigned xa_head, idr_rt, idr_base, idr_next;
  unsigned tl_expires, tl_function, tl_size;
  unsigned kca_ctor;
  unsigned swq_list;
  unsigned in_size, in_mapping, in_data, in_sb, mnt_sb, sb_size, mnt_size;
  unsigned in_isize, f_size, f_mapping, f_inode, as_gfp, fb_nr, fb_i;
  unsigned fbi_par, fbi_device, fbi_screen_buffer, fbi_fbops, fbi_palette, fbi_fix, fbi_var;
  unsigned fix_line, fix_visual, var_xres, var_yres, var_bpp, ops_fillrect, ops_set_par;
  int ok;
} L;

static unsigned
moff(struct btf *b, const char *type, const char *member, int *bad)
{
  int id = btf_find(b, type, BTF_KIND_STRUCT);
  unsigned o, s;
  if (!id) { *bad = 1; return 0; }
  if (!member) return btf_type_size(b, id);
  if (btf_member_off(b, id, member, &o, &s) < 0) { *bad = 1; return 0; }
  return o;
}

int
kpi_lib_layout(struct btf *b)
{
  int bad = 0, opt = 0;
  L.xa_head     = moff(b, "xarray", "xa_head", &bad);
  L.idr_rt      = moff(b, "idr", "idr_rt", &bad);
  L.idr_base    = moff(b, "idr", "idr_base", &bad);
  L.idr_next    = moff(b, "idr", "idr_next", &bad);
  L.tl_expires  = moff(b, "timer_list", "expires", &bad);
  L.tl_function = moff(b, "timer_list", "function", &bad);
  L.tl_size     = moff(b, "timer_list", 0, &bad);
  L.swq_list    = moff(b, "swait_queue_head", "task_list", &bad);
  {
    int pvbad = 0;
    unsigned irq = moff(b, "paravirt_patch_template", "irq", &pvbad);
    unsigned fl = moff(b, "pv_irq_ops", "save_fl", &pvbad);
    if (!pvbad) pv_save_fl = irq + fl;
  }
  L.in_size     = moff(b, "inode", 0, &bad);
  L.in_mapping  = moff(b, "inode", "i_mapping", &bad);
  L.in_data     = moff(b, "inode", "i_data", &bad);
  L.in_sb       = moff(b, "inode", "i_sb", &bad);
  L.mnt_sb      = moff(b, "vfsmount", "mnt_sb", &bad);
  L.mnt_size    = moff(b, "vfsmount", 0, &bad);
  L.sb_size     = moff(b, "super_block", 0, &bad);
  L.in_isize    = moff(b, "inode", "i_size", &bad);
  L.f_size      = moff(b, "file", 0, &bad);
  L.f_mapping   = moff(b, "file", "f_mapping", &bad);
  L.f_inode     = moff(b, "file", "f_inode", &bad);
  L.as_gfp      = moff(b, "address_space", "gfp_mask", &bad);
  L.fb_nr       = moff(b, "folio_batch", "nr", &bad);
  L.fb_i        = moff(b, "folio_batch", "i", &bad);
  L.fbi_par     = moff(b, "fb_info", "par", &bad);
  L.fbi_device  = moff(b, "fb_info", "device", &bad);
  L.fbi_screen_buffer = moff(b, "fb_info", "screen_buffer", &bad);
  L.fbi_fbops   = moff(b, "fb_info", "fbops", &bad);
  L.fbi_palette = moff(b, "fb_info", "pseudo_palette", &bad);
  L.fbi_fix     = moff(b, "fb_info", "fix", &bad);
  L.fbi_var     = moff(b, "fb_info", "var", &bad);
  L.fix_line    = moff(b, "fb_fix_screeninfo", "line_length", &bad);
  L.fix_visual  = moff(b, "fb_fix_screeninfo", "visual", &bad);
  L.var_xres    = moff(b, "fb_var_screeninfo", "xres", &bad);
  L.var_yres    = moff(b, "fb_var_screeninfo", "yres", &bad);
  L.var_bpp     = moff(b, "fb_var_screeninfo", "bits_per_pixel", &bad);
  L.ops_fillrect = moff(b, "fb_ops", "fb_fillrect", &bad);
  L.ops_set_par = moff(b, "fb_ops", "fb_set_par", &bad);
  L.kca_ctor    = moff(b, "kmem_cache_args", "ctor", &opt);
  if (opt) L.kca_ctor = ~0u;
  if (pv_save_fl != ~0u && pv_save_fl / 8 < 256)
    pv_ops_table[pv_save_fl / 8] = (void *)kpi_pv_save_fl;
  L.ok = !bad;
  return L.ok ? 0 : -1;
}

static uint64 rd64(const void *p, unsigned o) { uint64 v; __builtin_memcpy(&v, (const char *)p + o, 8); return v; }
static uint   rd32(const void *p, unsigned o) { uint v; __builtin_memcpy(&v, (const char *)p + o, 4); return v; }
static void   wr64(void *p, unsigned o, uint64 v) { __builtin_memcpy((char *)p + o, &v, 8); }
static void   wr32(void *p, unsigned o, uint v) { __builtin_memcpy((char *)p + o, &v, 4); }

// --- red-black trees ----------------------------------------------------------------
//
// struct rb_node is three words -- parent-and-colour, right, left -- with the
// colour in bit 0 of the first (0 red, 1 black). That much is the inline code
// in every module (rb_link_node, rb_parent, RB_EMPTY_NODE) and so is a fact.
// The balancing is the textbook algorithm. Augmented trees (drm_mm keeps the
// largest hole below each node) pass a rotate callback, called after each
// rotation with the node that moved down and the one that took its place.

struct rbn { unsigned long pc; struct rbn *right, *left; };
struct rbr { struct rbn *node; };
typedef void (*rb_rot)(struct rbn *old, struct rbn *new_);

static struct rbn *par(struct rbn *n) { return (struct rbn *)(n->pc & ~3UL); }
static int  is_red(struct rbn *n) { return n && !(n->pc & 1); }
static int  is_black(struct rbn *n) { return !n || (n->pc & 1); }
static void set_par(struct rbn *n, struct rbn *p) { n->pc = (unsigned long)p | (n->pc & 1); }
static void set_red(struct rbn *n) { n->pc &= ~1UL; }
static void set_black(struct rbn *n) { n->pc |= 1; }
static void set_color_of(struct rbn *n, struct rbn *from) { n->pc = (n->pc & ~1UL) | (from->pc & 1); }

static void
replace_child(struct rbn *p, struct rbn *old, struct rbn *new_, struct rbr *root)
{
  if (!p) root->node = new_;
  else if (p->left == old) p->left = new_;
  else p->right = new_;
}

// x goes down to the left; its right child y comes up.
static void
rot_left(struct rbn *x, struct rbr *root, rb_rot cb)
{
  struct rbn *y = x->right, *p = par(x);
  x->right = y->left;
  if (y->left) set_par(y->left, x);
  set_par(y, p);
  replace_child(p, x, y, root);
  y->left = x;
  set_par(x, y);
  if (cb) cb(x, y);
}

static void
rot_right(struct rbn *x, struct rbr *root, rb_rot cb)
{
  struct rbn *y = x->left, *p = par(x);
  x->left = y->right;
  if (y->right) set_par(y->right, x);
  set_par(y, p);
  replace_child(p, x, y, root);
  y->right = x;
  set_par(x, y);
  if (cb) cb(x, y);
}

// After rb_link_node has put `n` in as a red leaf.
static void
insert_fix(struct rbn *n, struct rbr *root, rb_rot cb)
{
  set_red(n);
  for (;;) {
    struct rbn *p = par(n);
    if (!p) { set_black(n); return; }
    if (is_black(p)) return;
    struct rbn *g = par(p);
    if (!g) { set_black(p); return; }
    struct rbn *u = (p == g->left) ? g->right : g->left;
    if (is_red(u)) {
      set_black(p); set_black(u); set_red(g);
      n = g;
      continue;
    }
    if (p == g->left) {
      if (n == p->right) { rot_left(p, root, cb); n = p; p = par(n); }
      rot_right(g, root, cb);
    } else {
      if (n == p->left) { rot_right(p, root, cb); n = p; p = par(n); }
      rot_left(g, root, cb);
    }
    set_black(p); set_red(g);
    return;
  }
}

void kpi_rb_insert_color(struct rbn *n, struct rbr *root) { insert_fix(n, root, 0); }
void kpi_rb_insert_augmented(struct rbn *n, struct rbr *root, rb_rot cb) { insert_fix(n, root, cb); }

// The removed node was black, and the place it left -- a child of `p`, which
// is now null or `x` -- is short one black. Restore that.
static void
erase_fix(struct rbn *x, struct rbn *p, struct rbr *root, rb_rot cb)
{
  while (x != root->node && is_black(x) && p) {
    if (x == p->left) {
      struct rbn *w = p->right;
      if (is_red(w)) {
        set_black(w); set_red(p); rot_left(p, root, cb); w = p->right;
      }
      if (is_black(w->left) && is_black(w->right)) {
        set_red(w); x = p; p = par(x);
      } else {
        if (is_black(w->right)) {
          set_black(w->left); set_red(w); rot_right(w, root, cb); w = p->right;
        }
        set_color_of(w, p); set_black(p); set_black(w->right);
        rot_left(p, root, cb);
        x = root->node; p = 0;
      }
    } else {
      struct rbn *w = p->left;
      if (is_red(w)) {
        set_black(w); set_red(p); rot_right(p, root, cb); w = p->left;
      }
      if (is_black(w->right) && is_black(w->left)) {
        set_red(w); x = p; p = par(x);
      } else {
        if (is_black(w->left)) {
          set_black(w->right); set_red(w); rot_left(w, root, cb); w = p->left;
        }
        set_color_of(w, p); set_black(p); set_black(w->left);
        rot_right(p, root, cb);
        x = root->node; p = 0;
      }
    }
  }
  if (x) set_black(x);
}

// Linux's inline erase has already spliced the node out; this rebalances from
// the parent of the hole it left. A null child of `p` is the short side, and
// when both look null the sibling is the one that is not.
void
kpi_rb_erase_color(struct rbn *p, struct rbr *root, rb_rot cb)
{
  erase_fix(0, p, root, cb);
}

void
kpi_rb_erase(struct rbn *z, struct rbr *root)
{
  struct rbn *x, *xp;
  int removed_black;

  if (!z->left || !z->right) {
    x = z->left ? z->left : z->right;
    xp = par(z);
    removed_black = is_black(z);
    replace_child(xp, z, x, root);
    if (x) set_par(x, xp);
  } else {
    struct rbn *y = z->right;
    while (y->left) y = y->left;
    removed_black = is_black(y);
    x = y->right;
    if (par(y) == z) {
      xp = y;
    } else {
      xp = par(y);
      xp->left = x;
      if (x) set_par(x, xp);
      y->right = z->right;
      set_par(z->right, y);
    }
    y->left = z->left;
    set_par(z->left, y);
    replace_child(par(z), z, y, root);
    y->pc = z->pc;                   // z's parent and z's colour
  }
  if (removed_black)
    erase_fix(x, xp, root, 0);
}

static int rb_empty(struct rbn *n) { return n->pc == (unsigned long)n; }

struct rbn *
kpi_rb_next(struct rbn *n)
{
  if (rb_empty(n)) return 0;
  if (n->right) { n = n->right; while (n->left) n = n->left; return n; }
  struct rbn *p;
  while ((p = par(n)) && n == p->right) n = p;
  return p;
}

struct rbn *
kpi_rb_prev(struct rbn *n)
{
  if (rb_empty(n)) return 0;
  if (n->left) { n = n->left; while (n->right) n = n->right; return n; }
  struct rbn *p;
  while ((p = par(n)) && n == p->left) n = p;
  return p;
}

struct rbn *
kpi_rb_first(struct rbr *root)
{
  struct rbn *n = root->node;
  if (n) while (n->left) n = n->left;
  return n;
}

// --- idr, ida, xarray ----------------------------------------------------------------
//
// One sparse map serves all three: a sorted array of (index, entry), kept in
// the xarray's head pointer, which nothing but these functions and the
// inline "is it empty" test read. Head null means empty, as the inline says.

struct smap { unsigned long n, cap; struct { unsigned long idx; void *p; } e[]; };

static struct smap **head_of(void *xa) { return (struct smap **)((char *)xa + L.xa_head); }

static long
sm_find(struct smap *m, unsigned long idx)
{
  long lo = 0, hi = m ? (long)m->n - 1 : -1;
  while (lo <= hi) {
    long mid = (lo + hi) / 2;
    if (m->e[mid].idx == idx) return mid;
    if (m->e[mid].idx < idx) lo = mid + 1; else hi = mid - 1;
  }
  return -(lo + 1);
}

static void *
sm_load(void *xa, unsigned long idx)
{
  struct smap *m = *head_of(xa);
  long i = sm_find(m, idx);
  return i >= 0 ? m->e[i].p : 0;
}

// Store; a null entry erases. Returns the old entry.
static void *
sm_store(void *xa, unsigned long idx, void *p)
{
  struct smap **h = head_of(xa), *m = *h;
  long i = sm_find(m, idx);
  if (i >= 0) {
    void *old = m->e[i].p;
    if (p) { m->e[i].p = p; return old; }
    for (unsigned long k = (unsigned long)i; k + 1 < m->n; k++) m->e[k] = m->e[k + 1];
    m->n--;
    if (m->n == 0) { kpi_kfree(m); *h = 0; }
    return old;
  }
  if (!p) return 0;
  unsigned long at = (unsigned long)(-i - 1);
  if (!m || m->n == m->cap) {
    unsigned long cap = m ? m->cap * 2 : 16;
    struct smap *nm = kpi_kmalloc(sizeof(*nm) + cap * sizeof(nm->e[0]), 0);
    if (!nm) return ERR_PTR(-ENOMEM);
    if (m) {
      __builtin_memcpy(nm, m, sizeof(*m) + m->n * sizeof(m->e[0]));
      kpi_kfree(m);
    }
    nm->cap = cap;
    m = nm;
    *h = m;
  }
  for (unsigned long k = m->n; k > at; k--) m->e[k] = m->e[k - 1];
  m->e[at].idx = idx;
  m->e[at].p = p;
  m->n++;
  return 0;
}

// The lowest free index in [lo, hi].
static long
sm_free_index(void *xa, unsigned long lo, unsigned long hi)
{
  struct smap *m = *head_of(xa);
  unsigned long want = lo;
  for (unsigned long k = 0; m && k < m->n; k++) {
    if (m->e[k].idx < want) continue;
    if (m->e[k].idx > want) break;
    want++;
  }
  return want <= hi ? (long)want : -1;
}

// idr: ids offset by idr_base.
int
kpi_idr_alloc(void *idr, void *ptr, int start, int end, unsigned int gfp)
{
  (void)gfp;
  unsigned base = rd32(idr, L.idr_base);
  void *xa = (char *)idr + L.idr_rt;
  long lo = start < (int)base ? (long)base : start, hi = end <= 0 ? 0x7fffffffL : (long)end - 1;
  long id = sm_free_index(xa, (unsigned long)(lo - base), (unsigned long)(hi - base));
  if (id < 0) return -ENOSPC;
  // An idr may hold a null pointer for a reserved id; store a marker for it.
  void *r = sm_store(xa, (unsigned long)id, ptr ? ptr : (void *)2);
  if (r == ERR_PTR(-ENOMEM)) return -ENOMEM;
  return (int)(id + base);
}

static void *unmark(void *p) { return p == (void *)2 ? 0 : p; }

void *
kpi_idr_find(void *idr, unsigned long id)
{
  unsigned base = rd32(idr, L.idr_base);
  if (id < base) return 0;
  return unmark(sm_load((char *)idr + L.idr_rt, id - base));
}

void *
kpi_idr_remove(void *idr, unsigned long id)
{
  unsigned base = rd32(idr, L.idr_base);
  if (id < base) return 0;
  return unmark(sm_store((char *)idr + L.idr_rt, id - base, 0));
}

void *
kpi_idr_replace(void *idr, void *ptr, unsigned long id)
{
  unsigned base = rd32(idr, L.idr_base);
  void *xa = (char *)idr + L.idr_rt;
  if (id < base) return ERR_PTR(-ENOENT);
  struct smap *m = *head_of(xa);
  long i = sm_find(m, id - base);
  if (i < 0) return ERR_PTR(-ENOENT);
  void *old = m->e[i].p;
  m->e[i].p = ptr ? ptr : (void *)2;
  return unmark(old);
}

int
kpi_idr_for_each(void *idr, int (*fn)(int id, void *p, void *data), void *data)
{
  unsigned base = rd32(idr, L.idr_base);
  struct smap *m = *head_of((char *)idr + L.idr_rt);
  for (unsigned long k = 0; m && k < m->n; k++) {
    int r = fn((int)(m->e[k].idx + base), unmark(m->e[k].p), data);
    if (r) return r;
    m = *head_of((char *)idr + L.idr_rt);    // fn may have removed entries
  }
  return 0;
}

void *
kpi_idr_get_next(void *idr, int *nextid)
{
  unsigned base = rd32(idr, L.idr_base);
  struct smap *m = *head_of((char *)idr + L.idr_rt);
  unsigned long want = *nextid < (int)base ? 0 : (unsigned long)(*nextid - (int)base);
  for (unsigned long k = 0; m && k < m->n; k++)
    if (m->e[k].idx >= want && unmark(m->e[k].p)) {
      *nextid = (int)(m->e[k].idx + base);
      return m->e[k].p;
    }
  return 0;
}

void
kpi_idr_destroy(void *idr)
{
  struct smap **h = head_of((char *)idr + L.idr_rt);
  if (*h) kpi_kfree(*h);
  *h = 0;
}

void kpi_idr_preload(unsigned int gfp) { (void)gfp; }

// ida: an xarray of "used" marks.
int
kpi_ida_alloc_range(void *ida, unsigned int min, unsigned int max, unsigned int gfp)
{
  (void)gfp;
  long id = sm_free_index(ida, min, max);
  if (id < 0) return -ENOSPC;
  sm_store(ida, (unsigned long)id, (void *)2);
  return (int)id;
}

void kpi_ida_free(void *ida, unsigned int id) { sm_store(ida, id, 0); }
void kpi_ida_destroy(void *ida) { struct smap **h = head_of(ida); if (*h) kpi_kfree(*h); *h = 0; }

void *kpi_xa_load(void *xa, unsigned long idx) { return unmark(sm_load(xa, idx)); }
// The reserved-but-null marker never leaves these functions: its low bits
// would read as an xarray error (xa_is_err) to the caller.
void *kpi_xa_store(void *xa, unsigned long idx, void *p, unsigned int gfp)
{
  (void)gfp;
  void *old = sm_store(xa, idx, p ? p : (void *)2);
  return old == ERR_PTR(-ENOMEM) ? old : unmark(old);
}
void *kpi_xa_erase(void *xa, unsigned long idx) { return unmark(sm_store(xa, idx, 0)); }

// __xa_alloc(xa, &id, entry, limit, gfp); limit is struct xa_limit { u32 max,
// min } passed by value, which is one register: max in the low half.
int
kpi_xa_alloc(void *xa, uint *id, void *entry, unsigned long limit, unsigned int gfp)
{
  (void)gfp;
  uint max = (uint)limit, min = (uint)(limit >> 32);
  long i = sm_free_index(xa, min, max);
  if (i < 0) return -EBUSY;
  if (sm_store(xa, (unsigned long)i, entry ? entry : (void *)2) == ERR_PTR(-ENOMEM))
    return -ENOMEM;
  *id = (uint)i;
  return 0;
}

int kpi_radix_tree_tagged(void *root, unsigned int tag) { (void)root; (void)tag; return 0; }

// --- sorting ------------------------------------------------------------------------

static void
swap_bytes(void *a, void *b, int size)
{
  unsigned char *x = a, *y = b;
  for (int i = 0; i < size; i++) { unsigned char t = x[i]; x[i] = y[i]; y[i] = t; }
}

// sort(base, num, size, cmp, swap): heapsort, as Linux's is -- not stable.
void
kpi_sort(void *base, unsigned long num, unsigned long size,
         int (*cmp)(const void *, const void *), void (*swp)(void *, void *, int))
{
  unsigned char *b = base;
#define AT(i) (b + (i) * size)
#define SWAP(i, j) (swp ? swp(AT(i), AT(j), (int)size) : swap_bytes(AT(i), AT(j), (int)size))
  if (num < 2) return;
  for (long start = (long)num / 2 - 1; ; start--) {
    for (unsigned long r = (unsigned long)(start < 0 ? 0 : start), c;
         (c = 2 * r + 1) < num; r = c) {
      if (c + 1 < num && cmp(AT(c), AT(c + 1)) < 0) c++;
      if (cmp(AT(r), AT(c)) >= 0) break;
      SWAP(r, c);
    }
    if (start <= 0) break;
  }
  for (unsigned long end = num - 1; end > 0; end--) {
    SWAP(0, end);
    for (unsigned long r = 0, c; (c = 2 * r + 1) < end; r = c) {
      if (c + 1 < end && cmp(AT(c), AT(c + 1)) < 0) c++;
      if (cmp(AT(r), AT(c)) >= 0) break;
      SWAP(r, c);
    }
  }
#undef AT
#undef SWAP
}

// list_sort(priv, head, cmp): stable. Through an array of the entries, merge
// sorted, then relinked.
struct lh { struct lh *next, *prev; };

void
kpi_list_sort(void *priv, struct lh *head,
              int (*cmp)(void *, const struct lh *, const struct lh *))
{
  unsigned long n = 0;
  for (struct lh *p = head->next; p != head; p = p->next) n++;
  if (n < 2) return;
  struct lh **a = kpi_kmalloc(n * sizeof(*a) * 2, 0), **t = a + n;
  if (!a) return;
  n = 0;
  for (struct lh *p = head->next; p != head; p = p->next) a[n++] = p;
  for (unsigned long w = 1; w < n; w *= 2) {
    for (unsigned long lo = 0; lo < n; lo += 2 * w) {
      unsigned long mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
      unsigned long i = lo, j = mid, k = lo;
      while (i < mid && j < hi)
        t[k++] = cmp(priv, a[i], a[j]) <= 0 ? a[i++] : a[j++];
      while (i < mid) t[k++] = a[i++];
      while (j < hi) t[k++] = a[j++];
    }
    struct lh **s = a; a = t; t = s;
  }
  struct lh *prev = head;
  for (unsigned long i = 0; i < n; i++) { prev->next = a[i]; a[i]->prev = prev; prev = a[i]; }
  prev->next = head;
  head->prev = prev;
  kpi_kfree(a < t ? a : t);
}

// --- strings --------------------------------------------------------------------------

char *
kpi_strchr(const char *s, int c)
{
  for (;; s++) {
    if (*s == (char)c) return (char *)s;
    if (!*s) return 0;
  }
}

char *
kpi_strnchr(const char *s, unsigned long n, int c)
{
  for (; n && *s; s++, n--)
    if (*s == (char)c) return (char *)s;
  return 0;
}

int
kpi_strncmp(const char *a, const char *b, unsigned long n)
{
  for (; n; a++, b++, n--) {
    if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
    if (!*a) return 0;
  }
  return 0;
}

char *
kpi_strsep(char **sp, const char *delim)
{
  char *s = *sp;
  if (!s) return 0;
  for (char *p = s; ; p++) {
    for (const char *d = delim; ; d++) {
      if (*d == *p) {
        if (*p) { *p = 0; *sp = p + 1; } else *sp = 0;
        return s;
      }
      if (!*d) break;
    }
  }
}

long
kpi_simple_strtol(const char *s, char **end, unsigned int base)
{
  int neg = 0;
  long v = 0;
  if (*s == '-') { neg = 1; s++; }
  if (!base) {
    base = 10;
    if (s[0] == '0') { base = 8; if (s[1] == 'x' || s[1] == 'X') { base = 16; s += 2; } }
  }
  for (;; s++) {
    int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'z') ? *s - 'a' + 10 :
            (*s >= 'A' && *s <= 'Z') ? *s - 'A' + 10 : 99;
    if (d >= (int)base) break;
    v = v * base + d;
  }
  if (end) *end = (char *)s;
  return neg ? -v : v;
}

void *
kpi_memchr_inv(const void *s, int c, unsigned long n)
{
  const unsigned char *p = s;
  for (; n; p++, n--)
    if (*p != (unsigned char)c) return (void *)p;
  return 0;
}

void
kpi_memcpy_and_pad(void *dest, unsigned long dlen, const void *src, unsigned long n, int pad)
{
  if (n > dlen) n = dlen;
  __builtin_memcpy(dest, src, n);
  __builtin_memset((char *)dest + n, pad, dlen - n);
}

int
kpi_sysfs_streq(const char *a, const char *b)
{
  while (*a && *a == *b) { a++; b++; }
  if (*a == *b) return 1;
  if (!*a && *b == '\n' && !b[1]) return 1;
  if (!*b && *a == '\n' && !a[1]) return 1;
  return 0;
}

int
kpi_scnprintf(char *buf, unsigned long size, const char *f, ...)
{
  va_list ap;
  va_start(ap, f);
  int n = kpi_vsnprintf(buf, size, f, ap);
  va_end(ap);
  if (size == 0) return 0;
  return n < (int)size ? n : (int)size - 1;
}

int
kpi_sysfs_emit(char *buf, const char *f, ...)
{
  va_list ap;
  va_start(ap, f);
  int n = kpi_vsnprintf(buf, 4096, f, ap);
  va_end(ap);
  return n < 4096 ? n : 4095;
}

char *kpi_kvasprintf_gfp(unsigned int gfp, const char *f, va_list ap) { (void)gfp; return kpi_kvasprintf(f, ap); }

char *
kpi_kstrdup(const char *s, unsigned int gfp)
{
  (void)gfp;
  if (!s) return 0;
  unsigned long n = slen(s) + 1;
  char *d = kpi_kmalloc(n, 0);
  if (d) __builtin_memcpy(d, s, n);
  return d;
}

void *
kpi_kmemdup(const void *s, unsigned long n, unsigned int gfp)
{
  (void)gfp;
  void *d = kpi_kmalloc(n, 0);
  if (d) __builtin_memcpy(d, s, n);
  return d;
}

void *
kpi_memdup_user(const void *s, unsigned long n)
{
  void *d = kpi_kmalloc(n, 0);
  if (!d) return ERR_PTR(-ENOMEM);
  __builtin_memcpy(d, s, n);
  return d;
}

void *
kpi_memdup_user_nul(const void *s, unsigned long n)
{
  char *d = kpi_kmalloc(n + 1, 0);
  if (!d) return ERR_PTR(-ENOMEM);
  __builtin_memcpy(d, s, n);
  d[n] = 0;
  return d;
}

unsigned int kpi_hweight32(unsigned int w) { return (unsigned int)__builtin_popcount(w); }
unsigned long kpi_hweight64(unsigned long w) { return (unsigned long)__builtin_popcountl(w); }

// _ctype: one byte of classes per character -- upper 0x01, lower 0x02,
// digit 0x04, control 0x08, punctuation 0x10, white space 0x20, hex digit
// 0x40, hard space 0x80. The bit meanings are what the inline isalpha() and
// friends test, so they are a fact; the table is built from them.
unsigned char kpi_ctype[256];

static void
ctype_init(void)
{
  for (int c = 0; c < 256; c++) {
    unsigned char v = 0;
    if (c >= 'A' && c <= 'Z') v |= 0x01;
    if (c >= 'a' && c <= 'z') v |= 0x02;
    if (c >= '0' && c <= '9') v |= 0x04;
    if (c < 32 || c == 127) v |= 0x08;
    if ((c >= 33 && c <= 47) || (c >= 58 && c <= 64) || (c >= 91 && c <= 96) || (c >= 123 && c <= 126))
      v |= 0x10;
    if (c == ' ' || (c >= 9 && c <= 13)) v |= 0x20;
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) v |= 0x40;
    if (c == ' ') v |= 0x80;
    kpi_ctype[c] = v;
  }
}

// --- user memory ---------------------------------------------------------------------
//
// The user half of the address space; access_ok() is an inline comparison
// against this variable.
unsigned long kpi_user_ptr_max = 0x00007ffffffff000UL;

unsigned long kpi_copy_user(void *to, const void *from, unsigned long n)
{ __builtin_memcpy(to, from, n); return 0; }

long
kpi_strncpy_from_user(char *dst, const char *src, long count)
{
  long i;
  for (i = 0; i < count; i++) {
    dst[i] = src[i];
    if (!src[i]) return i;
  }
  return count;
}

// The register-convention helpers the inline get_user/put_user/clear_user call.
//   __get_user_N:  address in %rax; value back in %rdx, 0 in %rax.
//   __put_user_N:  value in %rax, address in %rcx; 0 back in %rcx; nothing
//                  else touched.
//   rep_stos_alternative: clear %rcx bytes at %rdi; %rcx back is what was
//                  not cleared, which is none.
__asm__(
  ".text\n"
  ".globl kpi_get_user_4\nkpi_get_user_4:\n\tmovl (%rax), %edx\n\txorl %eax, %eax\n\tret\n"
  ".globl kpi_get_user_8\nkpi_get_user_8:\n\tmovq (%rax), %rdx\n\txorl %eax, %eax\n\tret\n"
  ".globl kpi_put_user_4\nkpi_put_user_4:\n\tmovl %eax, (%rcx)\n\txorl %ecx, %ecx\n\tret\n"
  ".globl kpi_put_user_8\nkpi_put_user_8:\n\tmovq %rax, (%rcx)\n\txorl %ecx, %ecx\n\tret\n"
  ".globl kpi_rep_stos\nkpi_rep_stos:\n\tpushq %rax\n\txorl %eax, %eax\n\trep stosb\n\tpopq %rax\n\tret\n");
extern void kpi_get_user_4(void), kpi_get_user_8(void), kpi_put_user_4(void),
            kpi_put_user_8(void), kpi_rep_stos(void);

// --- memory ---------------------------------------------------------------------------

void *kpi_kmalloc_track(unsigned long n, void *b, unsigned int gfp, int node, unsigned long caller)
{ (void)b; (void)gfp; (void)node; (void)caller; return kpi_kmalloc(n, 0); }
void *kpi_kvmalloc_node(unsigned long n, void *b, unsigned int gfp, int node)
{ (void)b; (void)gfp; (void)node; return kpi_kmalloc(n, 0); }
void kpi_kvfree(void *p) { kpi_kfree(p); }
unsigned long kpi_ksize(const void *p) { return kpi_alloc_size(p); }

struct kcache { unsigned size; void (*ctor)(void *); const char *name; };

void *
kpi_kmem_cache_create(const char *name, unsigned int size, void *args, unsigned long flags)
{
  (void)flags;
  struct kcache *c = kpi_kmalloc(sizeof(*c), 0);
  if (!c) return 0;
  c->size = size;
  c->name = name;
  c->ctor = (args && L.kca_ctor != ~0u) ? (void (*)(void *))rd64(args, L.kca_ctor) : 0;
  return c;
}

void *
kpi_kmem_cache_alloc(struct kcache *c, unsigned int gfp)
{
  (void)gfp;
  void *p = kpi_kmalloc(c->size, 0);
  if (p && c->ctor) c->ctor(p);
  return p;
}

void kpi_kmem_cache_free(struct kcache *c, void *p) { (void)c; kpi_kfree(p); }
void kpi_kmem_cache_destroy(struct kcache *c) { (void)c; }

// vmap of pages this process already has contiguously -- which is what every
// struct page here is, an address in disguise. Anything else cannot be made
// contiguous without remapping, and is refused.
void *
kpi_vmap(void **pages, unsigned int count, unsigned long flags, unsigned long prot)
{
  (void)flags; (void)prot;
  if (!count) return 0;
  for (unsigned int i = 1; i < count; i++)
    if ((unsigned long)pages[i] != (unsigned long)pages[0] + 64UL * i) {
      kpi_log("kpi: vmap of pages that are not contiguous\n");
      return 0;
    }
  return (void *)KPI_PAGE_TO_VA(pages[0]);
}

void kpi_vunmap(const void *p) { (void)p; }
void *kpi_vmalloc_to_page(const void *va) { return KPI_VA_TO_PAGE(va); }

// --- locks ------------------------------------------------------------------------------
//
// Driver code runs one callback at a time under the gate, so these are rarely
// contended; a waiter gives the gate up while it waits, or the holder could
// never run to release.

static void
gate_spin(void)
{
  kpi_driver_leave();
  kpi_thread_yield();
  kpi_driver_enter();
}

// qrwlock: a 32-bit count, writer in the low byte, readers counted from 0x200.
void kpi_read_lock(int *l)
{
  for (;;) {
    int v = __atomic_load_n(l, __ATOMIC_RELAXED);
    if (!(v & 0xff) && __atomic_compare_exchange_n(l, &v, v + 0x200, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return;
    __builtin_ia32_pause();
  }
}
void kpi_read_unlock(int *l) { __atomic_sub_fetch(l, 0x200, __ATOMIC_RELEASE); }
void kpi_write_lock(int *l)
{
  for (;;) {
    int z = 0;
    if (__atomic_compare_exchange_n(l, &z, 0xff, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return;
    __builtin_ia32_pause();
  }
}
void kpi_write_unlock(int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

// rw_semaphore: the count at offset 0 -- 1 held for writing, readers would
// count up from 0x100 -- and nothing else used.
void kpi_init_rwsem(long *s, const char *name, void *key) { (void)name; (void)key; *s = 0; }
void kpi_down_write(long *s)
{
  for (;;) {
    long z = 0;
    if (__atomic_compare_exchange_n(s, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return;
    gate_spin();
  }
}
void kpi_up_write(long *s) { __atomic_store_n(s, 0, __ATOMIC_RELEASE); }
void kpi_down_read(long *s)
{
  for (;;) {
    long v = __atomic_load_n(s, __ATOMIC_RELAXED);
    if (v != 1 && __atomic_compare_exchange_n(s, &v, v + 0x100, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return;
    gate_spin();
  }
}
void kpi_up_read(long *s) { __atomic_sub_fetch(s, 0x100, __ATOMIC_RELEASE); }

void
kpi_init_swait(void *q, const char *name, void *key)
{
  (void)name; (void)key;
  *(int *)q = 0;
  wr64(q, L.swq_list, (uint64)((char *)q + L.swq_list));
  wr64(q, L.swq_list + 8, (uint64)((char *)q + L.swq_list));
}

// atomic_dec_and_mutex_lock(cnt, lock): 1 with the lock held when this made
// the count zero, 0 otherwise.
int
kpi_atomic_dec_and_mutex_lock(int *cnt, void *lock)
{
  void (*mlock)(void *) = (void (*)(void *))kpi_find("mutex_lock");
  void (*munlock)(void *) = (void (*)(void *))kpi_find("mutex_unlock");
  for (;;) {
    int v = __atomic_load_n(cnt, __ATOMIC_RELAXED);
    if (v == 1) break;
    if (__atomic_compare_exchange_n(cnt, &v, v - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 0;
  }
  mlock(lock);
  if (__atomic_sub_fetch(cnt, 1, __ATOMIC_ACQ_REL) == 0)
    return 1;
  munlock(lock);
  return 0;
}

// llist_add_batch(first, last, head): push a chain; true when the list was
// empty before.
int
kpi_llist_add_batch(void **first, void **last, void **head)
{
  void *old = __atomic_load_n(head, __ATOMIC_RELAXED);
  do {
    *last = old;
  } while (!__atomic_compare_exchange_n(head, &old, first, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  return old == 0;
}

int  kpi_srcu_read_lock(void *s) { (void)s; return 0; }
void kpi_lib_nop(void) {}
int  kpi_lib_zero(void) { return 0; }
int  kpi_lib_one(void) { return 1; }
void *kpi_err_nodev(void) { return ERR_PTR(-ENODEV); }

static int
kpi_register_chrdev(unsigned int major, unsigned int baseminor,
                    unsigned int count, const char *name, const void *fops)
{
  (void)baseminor; (void)count; (void)fops;
  // Until LDLS can publish /dev/kfd and supply compute topology, have KFD
  // unwind at registration. AMDGPU can register its graphics driver anyway.
  if (major == 0 && slen(name) == 3 && __builtin_memcmp(name, "kfd", 3) == 0) {
    kpi_log("  kpi: /dev/kfd is unavailable\n");
    return -EOPNOTSUPP;
  }
  return 0;
}

void *
kpi_class_create(const char *name)
{
  void *c = kpi_kmalloc(512, 0);
  if (c) *(const char **)c = name;
  return c;
}

// A pseudo filesystem, pinned: a vfsmount with a super block behind it, made
// once per variable. DRM keeps its anonymous inodes on one.
int
kpi_simple_pin_fs(void *type, void **mount, int *count)
{
  (void)type;
  if (!*mount) {
    void *m = kpi_kmalloc(L.mnt_size, 0), *sb = kpi_kmalloc(L.sb_size, 0);
    if (!m || !sb) return -ENOMEM;
    wr64(m, L.mnt_sb, (uint64)sb);
    *mount = m;
  }
  if (count) (*count)++;
  return 0;
}

void
kpi_simple_release_fs(void **mount, int *count)
{
  (void)mount;
  if (count && *count) (*count)--;
}

// An inode whose mapping is its own i_data, as every inode's starts out.
void *
kpi_alloc_anon_inode(void *sb)
{
  void *in = kpi_kmalloc(L.in_size, 0);
  if (!in) return ERR_PTR(-ENOMEM);
  wr64(in, L.in_mapping, (uint64)((char *)in + L.in_data));
  wr64(in, L.in_sb, (uint64)sb);
  return in;
}

unsigned long kpi_dma_max_mapping_size(void *dev) { (void)dev; return ~0UL; }

// --- shmem: memory for GEM objects ---------------------------------------------
//
// DRM's shmem helper backs each buffer object with a shmem file and hands its
// pages to the device -- by physical address, with no IOMMU between. So the
// "file" here is a run of pages from one pool in the DMA arena, and its pages
// are what shmem_read_folio_gfp returns.
//
// A struct page in LDLS is an address in disguise: page = (va >> 12) * 64. For
// pages that only travel through dma_map that never needs to point at
// anything, but folio helpers are inline and read the page's flags. So the
// pool's window of that "vmemmap" -- one 64th of its size -- is real, zeroed
// memory, mapped at exactly those addresses.
//
// The pool is first fit over pages, freed when the object is truncated.

extern void *kpi_dma_alloc_attrs(void *dev, unsigned long size, unsigned long long *handle,
                                 unsigned int gfp, unsigned long attrs);
#define GEM_SLOTS 512
static unsigned char *gem_base;
static unsigned long gem_size;
static struct { unsigned long off, len; } gem_free[GEM_SLOTS];
static int gem_nfree;
static struct { void *mapping; unsigned char *va; unsigned long len; } gem_obj[GEM_SLOTS];

static int
gem_pool(void)
{
  if (gem_base) return 0;
  unsigned long long pa;
  for (unsigned long sz = 32UL << 20; sz >= 8UL << 20 && !gem_base; sz /= 2) {
    gem_base = kpi_dma_alloc_attrs(0, sz, &pa, 0, 0);
    if (gem_base) gem_size = sz;
  }
  if (!gem_base) return -ENOMEM;
  {
    extern int kpi_dma_note(void *uaddr, unsigned long long paddr, unsigned long long size);
    kpi_dma_note(gem_base, pa, gem_size);
  }
  // The vmemmap window: page structs for [base, base+size).
  unsigned long w0 = ((unsigned long)gem_base >> 12 << 6) & ~4095UL;
  unsigned long w1 = (((unsigned long)gem_base + gem_size) >> 12 << 6) + 4095UL;
  w1 &= ~4095UL;
  void *w = mmap((void *)w0, w1 - w0, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if ((unsigned long)w != w0) {
    kpi_log("kpi: cannot map the struct page window for GEM memory\n");
    return -ENOMEM;
  }
  gem_free[0].off = 0;
  gem_free[0].len = gem_size;
  gem_nfree = 1;
  kpi_log("kpi: GEM memory, "); kpi_lognum((long long)(gem_size >> 20));
  kpi_log(" MB in the DMA arena\n");
  return 0;
}

static unsigned char *
gem_alloc(unsigned long n)
{
  n = (n + 4095) & ~4095UL;
  for (int i = 0; i < gem_nfree; i++)
    if (gem_free[i].len >= n) {
      unsigned char *p = gem_base + gem_free[i].off;
      gem_free[i].off += n;
      gem_free[i].len -= n;
      if (!gem_free[i].len) gem_free[i] = gem_free[--gem_nfree];
      __builtin_memset(p, 0, n);
      return p;
    }
  return 0;
}

static void
gem_release(unsigned char *p, unsigned long n)
{
  unsigned long o = (unsigned long)(p - gem_base);
  n = (n + 4095) & ~4095UL;
  for (int i = 0; i < gem_nfree; i++) {
    if (gem_free[i].off + gem_free[i].len == o) {
      gem_free[i].len += n;
      for (int j = 0; j < gem_nfree; j++)
        if (j != i && gem_free[j].off == gem_free[i].off + gem_free[i].len) {
          gem_free[i].len += gem_free[j].len;
          gem_free[j] = gem_free[--gem_nfree];
          break;
        }
      return;
    }
    if (o + n == gem_free[i].off) { gem_free[i].off = o; gem_free[i].len += n; return; }
  }
  if (gem_nfree < GEM_SLOTS) { gem_free[gem_nfree].off = o; gem_free[gem_nfree].len = n; gem_nfree++; }
}

void *
kpi_shmem_file_setup(const char *name, long long size, unsigned long flags)
{
  (void)name; (void)flags;
  if (size <= 0) return ERR_PTR(-EINVAL);
  if (gem_pool() < 0) return ERR_PTR(-ENOMEM);
  int slot = -1;
  for (int i = 0; i < GEM_SLOTS; i++) if (!gem_obj[i].mapping) { slot = i; break; }
  if (slot < 0) return ERR_PTR(-ENFILE);
  unsigned char *va = gem_alloc((unsigned long)size);
  if (!va) {
    kpi_log("kpi: out of GEM memory for "); kpi_lognum(size); kpi_log(" bytes\n");
    return ERR_PTR(-ENOMEM);
  }
  void *in = kpi_alloc_anon_inode(0);
  void *f = kpi_kmalloc(L.f_size, 0);
  if (!f || (unsigned long)in > -4096UL) return ERR_PTR(-ENOMEM);
  wr64(in, L.in_isize, (uint64)size);
  void *mapping = (void *)rd64(in, L.in_mapping);
  wr64(mapping, 0, (uint64)in);                       // host
  wr32(mapping, L.as_gfp, 0x100cca);                  // GFP_HIGHUSER_MOVABLE
  wr64(f, L.f_mapping, (uint64)mapping);
  wr64(f, L.f_inode, (uint64)in);
  gem_obj[slot].mapping = mapping;
  gem_obj[slot].va = va;
  gem_obj[slot].len = (unsigned long)size;
  return f;
}

static int
gem_find(void *mapping)
{
  for (int i = 0; i < GEM_SLOTS; i++) if (gem_obj[i].mapping == mapping) return i;
  return -1;
}

void *
kpi_shmem_read_folio_gfp(void *mapping, unsigned long index, unsigned int gfp)
{
  (void)gfp;
  int i = gem_find(mapping);
  if (i < 0 || (index << 12) >= gem_obj[i].len) return ERR_PTR(-EINVAL);
  return KPI_VA_TO_PAGE(gem_obj[i].va + (index << 12));
}

// The whole range going: the pages go back to the pool.
void
kpi_shmem_truncate_range(void *inode, long long start, long long end)
{
  (void)end;
  if (start != 0) return;
  int i = gem_find((void *)rd64(inode, L.in_mapping));
  if (i < 0) return;
  gem_release(gem_obj[i].va, gem_obj[i].len);
  gem_obj[i].mapping = 0;
}

// --- fbdev's core ---------------------------------------------------------------
//
// The DRM fbdev emulation makes a struct fb_info and registers it. There is no
// fbcon here to draw on it yet; what matters is that the emulation's mode set
// and framebuffer happen, which is the driver putting a picture on the screen.

static void *g_fb_info;

void *
kpi_framebuffer_alloc(unsigned long size, void *dev)
{
  unsigned long base = 4096;                 // > sizeof(struct fb_info) on every kernel
  unsigned char *info = kpi_kmalloc(base + size, 0);
  if (!info) return 0;
  if (size) wr64(info, L.fbi_par, (uint64)(info + base));
  wr64(info, L.fbi_device, (uint64)dev);
  return info;
}

int
kpi_register_framebuffer(void *info)
{
  g_fb_info = info;
  kpi_log("kpi: the driver registered a framebuffer\n");
  return 0;
}

void *kpi_fb_info(void) { return g_fb_info; }

// sys_fillrect(info, rect): fill a rectangle of a framebuffer in system
// memory. struct fb_fillrect is dx, dy, width, height, color, rop, six u32s;
// on a true-colour framebuffer a colour under 16 indexes the pseudo palette,
// as fbcon passes them, and anything else is taken as the pixel itself.
void
kpi_sys_fillrect(unsigned char *info, const uint *r)
{
  unsigned char *fb = (unsigned char *)rd64(info, L.fbi_screen_buffer);
  uint line = rd32(info, L.fbi_fix + L.fix_line);
  uint bpp = rd32(info, L.fbi_var + L.var_bpp);
  uint xres = rd32(info, L.fbi_var + L.var_xres), yres = rd32(info, L.fbi_var + L.var_yres);
  uint color = r[4];
  if (!fb || bpp != 32) return;
  if (color < 16 && rd32(info, L.fbi_fix + L.fix_visual) == 2 /* TRUECOLOR */) {
    uint *pal = (uint *)rd64(info, L.fbi_palette);
    if (pal) color = pal[color];
  }
  for (uint y = r[1]; y < r[1] + r[3] && y < yres; y++) {
    uint *row = (uint *)(fb + (unsigned long)y * line);
    for (uint x = r[0]; x < r[0] + r[2] && x < xres; x++)
      row[x] = r[5] ? row[x] ^ color : color;
  }
}

// sys_copyarea(info, area): dx, dy, width, height, sx, sy.
void
kpi_sys_copyarea(unsigned char *info, const uint *a)
{
  unsigned char *fb = (unsigned char *)rd64(info, L.fbi_screen_buffer);
  uint line = rd32(info, L.fbi_fix + L.fix_line);
  if (!fb) return;
  unsigned long w = (unsigned long)a[2] * 4;
  if (a[1] <= a[5])
    for (uint i = 0; i < a[3]; i++)
      __builtin_memmove(fb + (unsigned long)(a[1] + i) * line + a[0] * 4UL,
                        fb + (unsigned long)(a[5] + i) * line + a[4] * 4UL, w);
  else
    for (uint i = a[3]; i-- > 0; )
      __builtin_memmove(fb + (unsigned long)(a[1] + i) * line + a[0] * 4UL,
                        fb + (unsigned long)(a[5] + i) * line + a[4] * 4UL, w);
}

// Draw colour bars through the driver's own fb_fillrect, which is what an
// fbdev client does: the op draws into system memory and marks the rectangle
// damaged, and the driver's damage worker sends it to the device. A picture
// on the virtio-gpu's output is the whole path working.
int
kpi_fb_selftest(void)
{
  unsigned char *info = g_fb_info;
  if (!info) return -1;
  void *ops = (void *)rd64(info, L.fbi_fbops);
  void (*fill)(void *, const uint *) = ops ? (void (*)(void *, const uint *))rd64(ops, L.ops_fillrect) : 0;
  uint xres = rd32(info, L.fbi_var + L.var_xres), yres = rd32(info, L.fbi_var + L.var_yres);
  static const uint bars[8] = { 0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x202020 };
  if (!fill || !xres || !yres) return -1;
  // What fbcon does when it takes fb0: apply the mode. The DRM fbdev
  // emulation sets the CRTC here, and until it does the screen is off.
  int (*set_par)(void *) = (int (*)(void *))rd64(ops, L.ops_set_par);
  if (set_par) {
    int r = set_par(info);
    kpi_log("kpi: fb_set_par returned "); kpi_lognum(r); kpi_log("\n");
    if (r < 0)
      return r;
  }
  kpi_log("kpi: drawing colour bars on fb0, "); kpi_lognum(xres); kpi_log("x");
  kpi_lognum(yres); kpi_log("\n");
  for (uint i = 0; i < 8; i++) {
    uint r[6] = { i * (xres / 8), 0, xres / 8, yres, bars[i], 0 };
    fill(info, r);
  }
  return 0;
}
unsigned kpi_fb_screen_buffer_off(void) { return L.fbi_screen_buffer; }

void
kpi_folio_batch_release(unsigned char *fb)
{
  fb[L.fb_nr] = 0;
  fb[L.fb_i] = 0;
}

void
kpi_stack_chk_fail(void)
{
  kpi_log("kpi: a module's stack canary was overwritten\n");
  exit_group(70);
}

// --- timers ---------------------------------------------------------------------------
//
// timer_list: an expiry in jiffies and a function. Armed timers are kept in a
// table, and a thread fires each one that is due under the driver gate,
// where a softirq would have.

#define NTIMERS 64
static void *timers[NTIMERS];
static void *timer_stack;
static int timer_word, timer_lock;

static void
tlock(void)
{
  while (__atomic_exchange_n(&timer_lock, 1, __ATOMIC_ACQUIRE))
    __builtin_ia32_pause();
}
static void tunlock(void) { __atomic_store_n(&timer_lock, 0, __ATOMIC_RELEASE); }

static void
timer_main(void *arg)
{
  (void)arg;
  for (;;) {
    struct timespec ts = { 0, 2000000 };
    futex(&timer_word, FUTEX_WAIT_PRIVATE, 0, &ts, 0, 0);
    for (int i = 0; i < NTIMERS; i++) {
      tlock();
      void *t = timers[i];
      if (!t || (long)(rd64(t, L.tl_expires) - kpi_jiffies_ms()) > 0) { tunlock(); continue; }
      timers[i] = 0;
      tunlock();
      void (*fn)(void *) = (void (*)(void *))rd64(t, L.tl_function);
      kpi_driver_enter();
      kpi_jiffies_now();
      if (fn) fn(t);
      kpi_driver_leave();
    }
  }
}

void
kpi_init_timer_key(void *t, void *fn, unsigned int flags, const char *name, void *key)
{
  (void)flags; (void)name; (void)key;
  wr64(t, L.tl_function, (uint64)fn);
}

int
kpi_mod_timer(void *t, unsigned long expires)
{
  int was = 0, free_slot = -1;
  if (!timer_stack && kpi_start_thread(timer_main, 0, 0, &timer_stack) < 0)
    return 0;
  tlock();
  wr64(t, L.tl_expires, expires);
  for (int i = 0; i < NTIMERS; i++) {
    if (timers[i] == t) was = 1;
    if (!timers[i] && free_slot < 0) free_slot = i;
  }
  if (!was && free_slot >= 0) timers[free_slot] = t;
  tunlock();
  if (!was && free_slot < 0) kpi_log("kpi: too many timers\n");
  return was;
}

int
kpi_timer_delete(void *t)
{
  int was = 0;
  tlock();
  for (int i = 0; i < NTIMERS; i++)
    if (timers[i] == t) { timers[i] = 0; was = 1; }
  tunlock();
  return was;
}

unsigned long
kpi_msecs_to_jiffies(unsigned int ms)
{
  return ((unsigned long)ms * kpi_hz + 999) / 1000;
}

unsigned long
kpi_nsecs_to_jiffies64(unsigned long ns)
{
  return ns / (1000000000UL / kpi_hz);
}

// ns_to_timespec64(ns) returns the struct in rax:rdx.
struct ts64 { long sec, nsec; };
struct ts64
kpi_ns_to_timespec64(long ns)
{
  struct ts64 t = { ns / 1000000000L, ns % 1000000000L };
  if (t.nsec < 0) { t.nsec += 1000000000L; t.sec--; }
  return t;
}

// --- data -----------------------------------------------------------------------------

static unsigned char lib_zero[16][4096] __attribute__((aligned(64)));
int  kpi_acpi_disabled = 1;          // table reads work, AML evaluation is unavailable
int  kpi_overflowuid = 65534;
unsigned long kpi_sme_me_mask;
unsigned long kpi_default_pte_mask = ~0UL;
void *kpi_system_unbound_wq_var;

// Called by ldlsd before any module loads.
void
kpi_lib_init(void)
{
  ctype_init();
  kpi_system_unbound_wq_var = kpi_system_wq;
  for (int i = 0; i < 256; i++)
    pv_ops_table[i] = (void *)kpi_pv_ret;
}

const struct kpi_sym kpi_lib_table[] = {
  // red-black trees
  { "rb_insert_color",          (void *)kpi_rb_insert_color },
  { "__rb_insert_augmented",    (void *)kpi_rb_insert_augmented },
  { "rb_erase",                 (void *)kpi_rb_erase },
  { "__rb_erase_color",         (void *)kpi_rb_erase_color },
  { "rb_next",                  (void *)kpi_rb_next },
  { "rb_prev",                  (void *)kpi_rb_prev },
  { "rb_first",                 (void *)kpi_rb_first },

  // idr, ida, xarray
  { "idr_alloc",                (void *)kpi_idr_alloc },
  { "idr_find",                 (void *)kpi_idr_find },
  { "idr_remove",               (void *)kpi_idr_remove },
  { "idr_replace",              (void *)kpi_idr_replace },
  { "idr_for_each",             (void *)kpi_idr_for_each },
  { "idr_get_next",             (void *)kpi_idr_get_next },
  { "idr_destroy",              (void *)kpi_idr_destroy },
  { "idr_preload",              (void *)kpi_idr_preload },
  { "ida_alloc_range",          (void *)kpi_ida_alloc_range },
  { "ida_free",                 (void *)kpi_ida_free },
  { "ida_destroy",              (void *)kpi_ida_destroy },
  { "xa_load",                  (void *)kpi_xa_load },
  { "xa_store",                 (void *)kpi_xa_store },
  { "xa_erase",                 (void *)kpi_xa_erase },
  { "__xa_alloc",               (void *)kpi_xa_alloc },
  { "radix_tree_tagged",        (void *)kpi_radix_tree_tagged },

  // sorting, strings
  { "sort",                     (void *)kpi_sort },
  { "list_sort",                (void *)kpi_list_sort },
  { "strchr",                   (void *)kpi_strchr },
  { "strnchr",                  (void *)kpi_strnchr },
  { "strncmp",                  (void *)kpi_strncmp },
  { "strsep",                   (void *)kpi_strsep },
  { "simple_strtol",            (void *)kpi_simple_strtol },
  { "memchr_inv",               (void *)kpi_memchr_inv },
  { "memcpy_and_pad",           (void *)kpi_memcpy_and_pad },
  { "sysfs_streq",              (void *)kpi_sysfs_streq },
  { "scnprintf",                (void *)kpi_scnprintf },
  { "sysfs_emit",               (void *)kpi_sysfs_emit },
  { "kvasprintf",               (void *)kpi_kvasprintf_gfp },
  { "kstrdup",                  (void *)kpi_kstrdup },
  { "kmemdup_noprof",           (void *)kpi_kmemdup },
  { "memdup_user",              (void *)kpi_memdup_user },
  { "memdup_user_nul",          (void *)kpi_memdup_user_nul },
  { "vmemdup_user",             (void *)kpi_memdup_user },
  { "__sw_hweight32",           (void *)kpi_hweight32 },
  { "__sw_hweight64",           (void *)kpi_hweight64 },
  { "print_hex_dump",           (void *)kpi_lib_nop },
  { "_ctype",                   (void *)kpi_ctype },

  // user memory
  { "_copy_from_user",          (void *)kpi_copy_user },
  { "_copy_to_user",            (void *)kpi_copy_user },
  { "strncpy_from_user",        (void *)kpi_strncpy_from_user },
  { "__check_object_size",      (void *)kpi_lib_nop },
  { "__copy_overflow",          (void *)kpi_lib_nop },
  { "__get_user_4",             (void *)kpi_get_user_4 },
  { "__get_user_8",             (void *)kpi_get_user_8 },
  { "__put_user_4",             (void *)kpi_put_user_4 },
  { "__put_user_8",             (void *)kpi_put_user_8 },
  { "rep_stos_alternative",     (void *)kpi_rep_stos },
  { "USER_PTR_MAX",             (void *)&kpi_user_ptr_max },

  // memory
  { "__kmalloc_node_track_caller_noprof", (void *)kpi_kmalloc_track },
  { "__kvmalloc_node_noprof",   (void *)kpi_kvmalloc_node },
  { "kvfree",                   (void *)kpi_kvfree },
  { "ksize",                    (void *)kpi_ksize },
  { "__kmem_cache_create_args", (void *)kpi_kmem_cache_create },
  { "kmem_cache_alloc_noprof",  (void *)kpi_kmem_cache_alloc },
  { "kmem_cache_free",          (void *)kpi_kmem_cache_free },
  { "kmem_cache_destroy",       (void *)kpi_kmem_cache_destroy },
  { "vmap",                     (void *)kpi_vmap },
  { "vunmap",                   (void *)kpi_vunmap },
  { "vmalloc_to_page",          (void *)kpi_vmalloc_to_page },

  // locks and the like
  { "_raw_read_lock",           (void *)kpi_read_lock },
  { "_raw_read_unlock",         (void *)kpi_read_unlock },
  { "_raw_write_lock",          (void *)kpi_write_lock },
  { "_raw_write_unlock",        (void *)kpi_write_unlock },
  { "__init_rwsem",             (void *)kpi_init_rwsem },
  { "down_write",               (void *)kpi_down_write },
  { "up_write",                 (void *)kpi_up_write },
  { "down_read",                (void *)kpi_down_read },
  { "up_read",                  (void *)kpi_up_read },
  { "__init_swait_queue_head",  (void *)kpi_init_swait },
  { "atomic_dec_and_mutex_lock", (void *)kpi_atomic_dec_and_mutex_lock },
  { "llist_add_batch",          (void *)kpi_llist_add_batch },
  { "__rcu_read_lock",          (void *)kpi_lib_nop },
  { "__rcu_read_unlock",        (void *)kpi_lib_nop },
  { "__srcu_read_lock",         (void *)kpi_srcu_read_lock },
  { "__srcu_read_unlock",       (void *)kpi_lib_nop },
  { "synchronize_srcu",         (void *)kpi_lib_nop },
  { "static_key_enable",        (void *)kpi_lib_nop },
  { "__SCT__cond_resched",      (void *)kpi_lib_zero },
  { "__SCT__might_resched",     (void *)kpi_lib_zero },
  { "__SCT__tp_func_dma_fence_emit", (void *)kpi_lib_nop },

  // timers and time
  { "init_timer_key",           (void *)kpi_init_timer_key },
  { "mod_timer",                (void *)kpi_mod_timer },
  { "timer_delete_sync",        (void *)kpi_timer_delete },
  { "__msecs_to_jiffies",       (void *)kpi_msecs_to_jiffies },
  { "nsecs_to_jiffies64",       (void *)kpi_nsecs_to_jiffies64 },
  { "ns_to_timespec64",         (void *)kpi_ns_to_timespec64 },

  // the device model, sysfs, debugfs, chrdevs: accepted and empty for now.
  // debugfs answers as a kernel built without it does, -ENODEV, which every
  // caller already handles.
  { "class_create",             (void *)kpi_class_create },
  { "class_destroy",            (void *)kpi_lib_nop },
  { "class_unregister",         (void *)kpi_lib_nop },
  { "class_create_file_ns",     (void *)kpi_lib_zero },
  { "class_remove_file_ns",     (void *)kpi_lib_nop },
  { "register_acpi_bus_type",   (void *)kpi_lib_zero },
  { "unregister_acpi_bus_type", (void *)kpi_lib_zero },
  { "debugfs_create_dir",       (void *)kpi_err_nodev },
  { "debugfs_create_file",      (void *)kpi_err_nodev },
  { "debugfs_create_symlink",   (void *)kpi_err_nodev },
  { "debugfs_lookup",           (void *)kpi_lib_zero },
  { "debugfs_remove",           (void *)kpi_lib_nop },
  { "__register_chrdev",        (void *)kpi_register_chrdev },
  { "__unregister_chrdev",      (void *)kpi_lib_nop },
  { "sysfs_create_link",        (void *)kpi_lib_zero },
  { "sysfs_remove_link",        (void *)kpi_lib_nop },
  { "kobject_uevent_env",       (void *)kpi_lib_zero },
  { "component_add",            (void *)kpi_lib_zero },
  { "component_del",            (void *)kpi_lib_nop },
  { "register_sysrq_key",       (void *)kpi_lib_zero },
  { "unregister_sysrq_key",     (void *)kpi_lib_zero },
  { "blocking_notifier_chain_register",   (void *)kpi_lib_zero },
  { "blocking_notifier_chain_unregister", (void *)kpi_lib_zero },
  { "blocking_notifier_call_chain",       (void *)kpi_lib_zero },
  { "acpi_dev_present",         (void *)kpi_lib_zero },
  { "capable",                  (void *)kpi_lib_one },
  { "___ratelimit",             (void *)kpi_lib_one },
  { "refcount_warn_saturate",   (void *)kpi_lib_nop },
  { "BUG_func",                 (void *)kpi_lib_nop },
  { "__stack_chk_fail",         (void *)kpi_stack_chk_fail },
  { "simple_pin_fs",            (void *)kpi_simple_pin_fs },
  { "simple_release_fs",        (void *)kpi_simple_release_fs },
  { "alloc_anon_inode",         (void *)kpi_alloc_anon_inode },
  { "shmem_file_setup",         (void *)kpi_shmem_file_setup },
  { "framebuffer_alloc",        (void *)kpi_framebuffer_alloc },
  { "framebuffer_release",      (void *)kpi_lib_nop },
  { "register_framebuffer",     (void *)kpi_register_framebuffer },
  { "unregister_framebuffer",   (void *)kpi_lib_nop },
  { "fb_alloc_cmap",            (void *)kpi_lib_zero },
  { "fb_dealloc_cmap",          (void *)kpi_lib_nop },
  { "fb_deferred_io_init",      (void *)kpi_lib_zero },
  { "fb_deferred_io_cleanup",   (void *)kpi_lib_nop },
  { "fb_set_suspend",           (void *)kpi_lib_nop },
  { "sys_fillrect",             (void *)kpi_sys_fillrect },
  { "sys_copyarea",             (void *)kpi_sys_copyarea },
  { "shmem_read_folio_gfp",     (void *)kpi_shmem_read_folio_gfp },
  { "shmem_truncate_range",     (void *)kpi_shmem_truncate_range },
  { "__folio_batch_release",    (void *)kpi_folio_batch_release },
  { "check_move_unevictable_folios", (void *)kpi_lib_nop },
  { "folio_mark_accessed",      (void *)kpi_lib_nop },
  { "folio_mark_dirty",         (void *)kpi_lib_one },
  { "invalidate_mapping_pages", (void *)kpi_lib_zero },
  { "unmap_mapping_range",      (void *)kpi_lib_nop },
  { "fput",                     (void *)kpi_lib_nop },
  { "set_pages_array_wc",       (void *)kpi_lib_zero },
  { "set_pages_array_wb",       (void *)kpi_lib_zero },
  { "iput",                     (void *)kpi_lib_nop },
  { "dma_max_mapping_size",     (void *)kpi_dma_max_mapping_size },
  { "__request_module",         (void *)kpi_lib_zero },
  { "aperture_remove_conflicting_pci_devices", (void *)kpi_lib_zero },
  { "aperture_remove_conflicting_devices",     (void *)kpi_lib_zero },
  { "video_firmware_drivers_only", (void *)kpi_lib_zero },
  { "drm_get_panel_orientation_quirk", (void *)kpi_err_nodev },

  // data
  { "pv_ops",                   (void *)pv_ops_table },
  { "acpi_disabled",            (void *)&kpi_acpi_disabled },
  { "overflowuid",              (void *)&kpi_overflowuid },
  { "oops_in_progress",         (void *)lib_zero[0] },
  { "xen_domain_type",          (void *)lib_zero[0] },
  { "sme_me_mask",              (void *)&kpi_sme_me_mask },
  { "__default_kernel_pte_mask", (void *)&kpi_default_pte_mask },
  { "boot_cpu_data",            (void *)lib_zero[1] },
  { "hugetlb_optimize_vmemmap_key", (void *)lib_zero[0] },
  { "__SCK__tp_func_dma_fence_emit", (void *)lib_zero[0] },
  { "__tracepoint_dma_fence_emit", (void *)lib_zero[2] },
  { "param_ops_bool",           (void *)lib_zero[3] },
  { "param_ops_int",            (void *)lib_zero[3] },
  { "param_ops_string",         (void *)lib_zero[3] },
  { "param_ops_ulong",          (void *)lib_zero[3] },
  { "pci_bus_type",             (void *)lib_zero[4] },
  { "platform_bus_type",        (void *)lib_zero[5] },
  { "iomem_resource",           (void *)lib_zero[6] },
  { "reservation_ww_class",     (void *)lib_zero[7] },
  { "system_long_wq",           (void *)&kpi_system_unbound_wq_var },
  { "system_unbound_wq",        (void *)&kpi_system_unbound_wq_var },
};
const int kpi_lib_count = (int)(sizeof(kpi_lib_table) / sizeof(kpi_lib_table[0]));
