// SPDX-License-Identifier: GPL-2.0-or-later
//
// The virtio bus, for a Linux virtio driver hosted by LDLS.
//
// docs/architecture/ldls.md. A virtio driver -- virtio-gpu is the first --
// does not register with PCI. It registers a `virtio_driver`, and in Linux the
// virtio-PCI transport (virtio_pci_modern) finds the device, negotiates its
// features, and hands the driver a `virtio_device` whose `config` ops and
// virtqueues talk to the hardware. The transport is built into most kernels,
// so a module set never carries it, and LDLS has to be it.
//
// What is fact here, and where from:
//   - the PCI capability layout, the common configuration registers, the
//     status bits and the split virtqueue ring format are the VIRTIO 1.x
//     specification's (sections 4.1.4 and 2.7), the wire format every
//     transport speaks;
//   - every Linux struct offset -- virtio_device, virtio_driver, virtqueue,
//     virtio_config_ops, device, scatterlist -- is read from the kernel's BTF
//     at run time (rule 3½). Nothing below has a Linux layout written into it.
//
// The device reads and writes memory by physical address and there is no
// IOMMU, so everything a descriptor points at must be in the DMA arena. A
// driver builds its commands in ordinary kmalloc memory, so each buffer is
// copied through a bounce buffer from a small pool in the arena, and buffers
// the device writes are copied back when the request completes. For the
// control traffic of a GPU this costs nothing worth measuring.
//
// Interrupts are polled: a thread looks at each queue's used index every
// millisecond and, when the device has returned something and the driver has
// callbacks enabled, calls the queue's callback under the driver gate -- the
// same place a Linux vring_interrupt would.

#include "core/types.h"
#include "uapi/user.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "dev/pciuser.h"
#include "btf.h"
#include "kpi.h"

extern void *kpi_dma_heap(unsigned long n, unsigned long align);
extern unsigned long long kpi_phys_of(const void *va);
extern void *kpi_kmalloc(unsigned long n, unsigned int flags);
extern int kpi_start_thread(void (*run)(void *), void *arg, int *clear_tid, void **stack);
extern void kpi_driver_enter(void);
extern void kpi_driver_leave(void);

#define KPI_PAGE_TO_VA(p) ((unsigned long)(((unsigned long)(p) >> 6) << 12))

// --- the specification's numbers ----------------------------------------------

#define VIRTIO_PCI_CAP_COMMON_CFG  1
#define VIRTIO_PCI_CAP_NOTIFY_CFG  2
#define VIRTIO_PCI_CAP_ISR_CFG     3
#define VIRTIO_PCI_CAP_DEVICE_CFG  4

#define ST_ACKNOWLEDGE  1
#define ST_DRIVER       2
#define ST_DRIVER_OK    4
#define ST_FEATURES_OK  8
#define ST_FAILED       128

#define F_VERSION_1     32          // VIRTIO_F_VERSION_1

// Common configuration, byte offsets.
#define CC_DFSELECT     0x00
#define CC_DF           0x04
#define CC_GFSELECT     0x08
#define CC_GF           0x0C
#define CC_NUMQ         0x12
#define CC_STATUS       0x14
#define CC_GENERATION   0x15
#define CC_QSELECT      0x16
#define CC_QSIZE        0x18
#define CC_QMSIX        0x1A
#define CC_QENABLE      0x1C
#define CC_QNOTIFYOFF   0x1E
#define CC_QDESC        0x20
#define CC_QDRIVER      0x28
#define CC_QDEVICE      0x30

#define VRING_DESC_F_NEXT   1
#define VRING_DESC_F_WRITE  2
#define VRING_AVAIL_F_NO_INTERRUPT 1

struct vdesc  { uint64 addr; uint len; ushort flags, next; };
struct vavail { ushort flags, idx, ring[]; };
struct vused_elem { uint id, len; };
struct vused  { ushort flags, idx; struct vused_elem ring[]; };

// --- Linux's layouts, from BTF ---------------------------------------------------

static struct {
  unsigned vd_size, vd_index, vd_dev, vd_id, vd_config, vd_vqs, vd_features, vd_priv;
  unsigned dev_parent, dev_bus, dev_driver, dev_dma_mask, dev_coherent, dev_kobj_name;
  unsigned dev_dma_parms;
  unsigned bus_name, bus_size;
  unsigned drv_driver, drv_name, drv_idtable, drv_ftable, drv_fsize, drv_validate,
           drv_probe, drv_config_changed;
  unsigned id_size, id_device, id_vendor;
  unsigned vq_size, vq_list, vq_callback, vq_name, vq_vdev, vq_index, vq_num_free,
           vq_num_max, vq_priv;
  unsigned vqi_size, vqi_name, vqi_callback;
  unsigned ops_size, op[17];
  unsigned sg_size, sg_link, sg_offset, sg_length, sg_dma, sg_dma_len;
  unsigned sgt_sgl, sgt_nents, sgt_orig;
  unsigned pi_sg, pi_pgoff, pi_nents, pi_adv;
  int ok;
} L;

static const char *const op_names[17] = {
  "get", "set", "generation", "get_status", "set_status", "reset", "find_vqs",
  "del_vqs", "synchronize_cbs", "get_features", "finalize_features", "bus_name",
  "set_vq_affinity", "get_vq_affinity", "get_shm_region", "disable_vq_and_reset",
  "enable_vq_after_reset",
};

static int lay_bad;

static unsigned
off(struct btf *b, const char *type, const char *member)
{
  int id = btf_find(b, type, BTF_KIND_STRUCT);
  unsigned o, s;
  if (!id) { lay_bad = 1; return 0; }
  if (!member) return btf_type_size(b, id);
  if (btf_member_off(b, id, member, &o, &s) < 0) {
    kpi_log("virtio: no "); kpi_log(type); kpi_log("."); kpi_log(member); kpi_log("\n");
    lay_bad = 1;
    return 0;
  }
  return o;
}

// The same, for a member a kernel may not have; ~0 then.
static unsigned
off_opt(struct btf *b, const char *type, const char *member)
{
  int id = btf_find(b, type, BTF_KIND_STRUCT);
  unsigned o, s;
  if (!id || btf_member_off(b, id, member, &o, &s) < 0) return ~0u;
  return o;
}

int
kpi_virtio_layout(struct btf *b)
{
  lay_bad = 0;
  L.vd_size     = off(b, "virtio_device", 0);
  L.vd_index    = off(b, "virtio_device", "index");
  L.vd_dev      = off(b, "virtio_device", "dev");
  L.vd_id       = off(b, "virtio_device", "id");
  L.vd_config   = off(b, "virtio_device", "config");
  L.vd_vqs      = off(b, "virtio_device", "vqs");
  L.vd_features = off(b, "virtio_device", "features");
  L.vd_priv     = off(b, "virtio_device", "priv");
  L.dev_parent  = off(b, "device", "parent");
  L.dev_bus     = off(b, "device", "bus");
  L.dev_driver  = off(b, "device", "driver");
  L.dev_dma_mask = off(b, "device", "dma_mask");
  L.dev_coherent = off(b, "device", "coherent_dma_mask");
  L.dev_dma_parms = off(b, "device", "dma_parms");
  L.dev_kobj_name = off(b, "device", "kobj") + off(b, "kobject", "name");
  L.bus_name    = off(b, "bus_type", "name");
  L.bus_size    = off(b, "bus_type", 0);
  L.drv_driver  = off(b, "virtio_driver", "driver");
  L.drv_name    = off(b, "device_driver", "name");
  L.drv_idtable = off(b, "virtio_driver", "id_table");
  L.drv_ftable  = off(b, "virtio_driver", "feature_table");
  L.drv_fsize   = off(b, "virtio_driver", "feature_table_size");
  L.drv_validate = off(b, "virtio_driver", "validate");
  L.drv_probe   = off(b, "virtio_driver", "probe");
  L.drv_config_changed = off(b, "virtio_driver", "config_changed");
  L.id_size     = off(b, "virtio_device_id", 0);
  L.id_device   = off(b, "virtio_device_id", "device");
  L.id_vendor   = off(b, "virtio_device_id", "vendor");
  L.vq_size     = off(b, "virtqueue", 0);
  L.vq_list     = off(b, "virtqueue", "list");
  L.vq_callback = off(b, "virtqueue", "callback");
  L.vq_name     = off(b, "virtqueue", "name");
  L.vq_vdev     = off(b, "virtqueue", "vdev");
  L.vq_index    = off(b, "virtqueue", "index");
  L.vq_num_free = off(b, "virtqueue", "num_free");
  L.vq_num_max  = off(b, "virtqueue", "num_max");
  L.vq_priv     = off(b, "virtqueue", "priv");
  L.vqi_size    = off(b, "virtqueue_info", 0);
  L.vqi_name    = off(b, "virtqueue_info", "name");
  L.vqi_callback = off(b, "virtqueue_info", "callback");
  L.ops_size    = off(b, "virtio_config_ops", 0);
  for (int i = 0; i < 17; i++)
    L.op[i] = off_opt(b, "virtio_config_ops", op_names[i]);
  L.sg_size     = off(b, "scatterlist", 0);
  L.sg_link     = off(b, "scatterlist", "page_link");
  L.sg_offset   = off(b, "scatterlist", "offset");
  L.sg_length   = off(b, "scatterlist", "length");
  L.sg_dma      = off(b, "scatterlist", "dma_address");
  L.sg_dma_len  = off_opt(b, "scatterlist", "dma_length");
  L.sgt_sgl     = off(b, "sg_table", "sgl");
  L.sgt_nents   = off(b, "sg_table", "nents");
  L.sgt_orig    = off(b, "sg_table", "orig_nents");
  L.pi_sg       = off(b, "sg_page_iter", "sg");
  L.pi_pgoff    = off(b, "sg_page_iter", "sg_pgoffset");
  L.pi_nents    = off(b, "sg_page_iter", "__nents");
  L.pi_adv      = off(b, "sg_page_iter", "__pg_advance");
  L.ok = !lay_bad;
  return L.ok ? 0 : -1;
}

static uint64 rd64(const void *p, unsigned o) { uint64 v; __builtin_memcpy(&v, (const char *)p + o, 8); return v; }
static uint   rd32(const void *p, unsigned o) { uint v; __builtin_memcpy(&v, (const char *)p + o, 4); return v; }
static void   wr64(void *p, unsigned o, uint64 v) { __builtin_memcpy((char *)p + o, &v, 8); }
static void   wr32(void *p, unsigned o, uint v) { __builtin_memcpy((char *)p + o, &v, 4); }

// --- the device -----------------------------------------------------------------

static volatile unsigned char *common, *notify_base, *isr, *devcfg;
static uint notify_mult;
static void *g_vdev;                 // the one virtio_device
static void *g_drv;                  // the registered virtio_driver
static int   g_registered;

static unsigned char  c8(unsigned o)  { return common[o]; }
static ushort c16(unsigned o) { return *(volatile ushort *)(common + o); }
static uint   c32(unsigned o) { return *(volatile uint *)(common + o); }
static void w8(unsigned o, unsigned char v) { common[o] = v; }
static void w16(unsigned o, ushort v) { *(volatile ushort *)(common + o) = v; }
static void w32(unsigned o, uint v)   { *(volatile uint *)(common + o) = v; }
static void w64(unsigned o, uint64 v) { w32(o, (uint)v); w32(o + 4, (uint)(v >> 32)); }

// --- the bounce pool --------------------------------------------------------------
//
// First fit over one arena region, with the free list kept in a side array so
// the region itself holds only data. Allocations are rounded to 64 bytes.

#define BP_SIZE   (1024 * 1024)
#define BP_SLOTS  1024
static unsigned char *bp_base;
static struct { uint off, len; } bp_free[BP_SLOTS];
static int bp_nfree;

static int
bp_init(void)
{
  bp_base = kpi_dma_heap(BP_SIZE, 4096);
  if (!bp_base)
    return -1;
  bp_free[0].off = 0;
  bp_free[0].len = BP_SIZE;
  bp_nfree = 1;
  return 0;
}

static void *
bp_alloc(uint n)
{
  n = (n + 63) & ~63u;
  for (int i = 0; i < bp_nfree; i++)
    if (bp_free[i].len >= n) {
      void *p = bp_base + bp_free[i].off;
      bp_free[i].off += n;
      bp_free[i].len -= n;
      if (bp_free[i].len == 0) {
        bp_free[i] = bp_free[--bp_nfree];
      }
      return p;
    }
  return 0;
}

static void
bp_release(void *p, uint n)
{
  uint o = (uint)((unsigned char *)p - bp_base);
  n = (n + 63) & ~63u;
  // Merge with a neighbour on either side; otherwise a new entry.
  for (int i = 0; i < bp_nfree; i++) {
    if (bp_free[i].off + bp_free[i].len == o) {
      bp_free[i].len += n;
      for (int j = 0; j < bp_nfree; j++)
        if (j != i && bp_free[j].off == bp_free[i].off + bp_free[i].len) {
          bp_free[i].len += bp_free[j].len;
          bp_free[j] = bp_free[--bp_nfree];
          break;
        }
      return;
    }
    if (o + n == bp_free[i].off) {
      bp_free[i].off = o;
      bp_free[i].len += n;
      return;
    }
  }
  if (bp_nfree < BP_SLOTS) {
    bp_free[bp_nfree].off = o;
    bp_free[bp_nfree].len = n;
    bp_nfree++;
  }
}

// --- virtqueues -------------------------------------------------------------------

#define MAXQ    8
#define MAXSEG  64

struct seg { void *orig, *bounce; uint len; int in; };

struct vring_q {
  unsigned char *lq;                 // the Linux struct virtqueue
  uint num, index, free_head, num_free;
  ushort last_used;
  int cb_enabled, broken;
  struct vdesc *desc;
  struct vavail *avail;
  struct vused *used;
  ushort notify_off;
  void **data;                       // per head
  struct seg *segs;                  // per descriptor
};

static struct vring_q queues[MAXQ];
long kpi_virtio_added, kpi_virtio_done;
int  kpi_virtio_trace;       // ldlsd --trace: each request's first word, and each answer's
static int nqueues;

static struct vring_q *
vq_of(void *lq)
{
  for (int i = 0; i < nqueues; i++)
    if (queues[i].lq == lq)
      return &queues[i];
  return 0;
}

static void
set_num_free(struct vring_q *q)
{
  wr32(q->lq, L.vq_num_free, q->num_free);
}

// Set up queue `index` on the device. Returns the Linux virtqueue, or 0.
static void *
setup_queue(void *vdev, uint index, void *callback, const char *name)
{
  if (nqueues >= MAXQ)
    return 0;
  w16(CC_QSELECT, (ushort)index);
  uint num = c16(CC_QSIZE);
  if (num == 0)
    return 0;
  if (num > 256)
    num = 256;                       // a power of two the device must accept
  w16(CC_QSIZE, (ushort)num);

  unsigned long dsz = 16UL * num, asz = 6 + 2UL * num, usz = 6 + 8UL * num;
  unsigned char *mem = kpi_dma_heap(dsz + asz + usz + 4096 * 2, 4096);
  if (!mem)
    return 0;
  __builtin_memset(mem, 0, dsz + asz + usz + 4096 * 2);

  struct vring_q *q = &queues[nqueues];
  q->desc  = (struct vdesc *)mem;
  q->avail = (struct vavail *)(mem + dsz);
  q->used  = (struct vused *)(mem + ((dsz + asz + 4095) & ~4095UL));
  q->num = num;
  q->index = index;
  q->num_free = num;
  q->free_head = 0;
  q->last_used = 0;
  q->cb_enabled = 1;
  for (uint i = 0; i < num; i++)
    q->desc[i].next = (ushort)(i + 1);
  q->data = kpi_kmalloc(sizeof(void *) * num, 0);
  q->segs = kpi_kmalloc(sizeof(struct seg) * num, 0);
  q->lq = kpi_kmalloc(L.vq_size, 0);
  if (!q->data || !q->segs || !q->lq)
    return 0;

  // list_head pointing at itself; the transport never links it anywhere.
  wr64(q->lq, L.vq_list, (uint64)(q->lq + L.vq_list));
  wr64(q->lq, L.vq_list + 8, (uint64)(q->lq + L.vq_list));
  wr64(q->lq, L.vq_callback, (uint64)callback);
  wr64(q->lq, L.vq_name, (uint64)name);
  wr64(q->lq, L.vq_vdev, (uint64)vdev);
  wr32(q->lq, L.vq_index, index);
  wr32(q->lq, L.vq_num_max, num);
  set_num_free(q);

  w64(CC_QDESC, kpi_phys_of(q->desc));
  w64(CC_QDRIVER, kpi_phys_of(q->avail));
  w64(CC_QDEVICE, kpi_phys_of(q->used));
  w16(CC_QMSIX, 0xFFFF);             // VIRTIO_MSI_NO_VECTOR: INTx, which we poll
  q->notify_off = c16(CC_QNOTIFYOFF);
  w16(CC_QENABLE, 1);
  nqueues++;

  kpi_log("virtio: queue "); kpi_lognum(index); kpi_log(" '");
  kpi_log(name ? name : "?"); kpi_log("', "); kpi_lognum(num); kpi_log(" entries\n");
  return q->lq;
}

// Every segment of a scatterlist, following chains, until the end mark.
// page_link: bit 0 chains to another list, bit 1 ends this one.
static unsigned char *
sg_next_entry(unsigned char *sg)
{
  uint64 link = rd64(sg, L.sg_link);
  if (link & 2)
    return 0;
  sg += L.sg_size;
  link = rd64(sg, L.sg_link);
  if (link & 1)
    sg = (unsigned char *)(link & ~3UL);
  return sg;
}

// virtqueue_add_sgs(vq, sgs, out_sgs, in_sgs, data, gfp)
int
kpi_virtqueue_add_sgs(void *lq, void **sgs, uint out_sgs, uint in_sgs, void *data,
                      uint gfp)
{
  struct vring_q *q = vq_of(lq);
  uint total = 0;
  (void)gfp;
  if (!q || !data)
    return -EINVAL;

  // Count first: a request is all of its descriptors or none of them.
  for (uint i = 0; i < out_sgs + in_sgs; i++) {
    unsigned char *sg = sgs[i];
    if (sg && (rd64(sg, L.sg_link) & 1))
      sg = (unsigned char *)(rd64(sg, L.sg_link) & ~3UL);
    for (; sg; sg = sg_next_entry(sg))
      total++;
  }
  if (total == 0)
    return -EINVAL;
  if (total > q->num_free)
    return -ENOSPC;

  uint head = q->free_head, idx = head, prev = head;
  for (uint i = 0; i < out_sgs + in_sgs; i++) {
    int in = i >= out_sgs;
    unsigned char *sg = sgs[i];
    if (sg && (rd64(sg, L.sg_link) & 1))
      sg = (unsigned char *)(rd64(sg, L.sg_link) & ~3UL);
    for (; sg; sg = sg_next_entry(sg)) {
      void *va = (void *)(KPI_PAGE_TO_VA(rd64(sg, L.sg_link) & ~3UL) + rd32(sg, L.sg_offset));
      uint len = rd32(sg, L.sg_length);
      uint64 pa = kpi_phys_of(va);
      struct seg *s = &q->segs[idx];
      s->orig = va; s->bounce = 0; s->len = len; s->in = in;
      if (!pa) {
        s->bounce = bp_alloc(len ? len : 1);
        if (!s->bounce) {
          kpi_log("virtio: out of bounce memory\n");
          return -ENOMEM;     // the descriptors taken so far are unlinked below
        }
        if (!in)
          __builtin_memcpy(s->bounce, va, len);
        pa = kpi_phys_of(s->bounce);
      }
      q->desc[idx].addr = pa;
      q->desc[idx].len = len;
      q->desc[idx].flags = (ushort)((in ? VRING_DESC_F_WRITE : 0) | VRING_DESC_F_NEXT);
      prev = idx;
      idx = q->desc[idx].next;
    }
  }
  q->desc[prev].flags &= (ushort)~VRING_DESC_F_NEXT;
  q->free_head = idx;
  q->num_free -= total;
  set_num_free(q);
  q->data[head] = data;

  kpi_virtio_added++;
  if (kpi_virtio_trace) {
    struct seg *s0 = &q->segs[head];
    kpi_log("virtio: q"); kpi_lognum(q->index); kpi_log(" sends 0x");
    kpi_loghex(s0->len >= 4 ? *(uint *)s0->orig : 0, 4); kpi_log("\n");
  }
  ushort a = q->avail->idx;
  q->avail->ring[a % q->num] = (ushort)head;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  q->avail->idx = (ushort)(a + 1);
  return 0;
}

int
kpi_virtqueue_kick_prepare(void *lq)
{
  (void)lq;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return 1;
}

int
kpi_virtqueue_notify(void *lq)
{
  struct vring_q *q = vq_of(lq);
  if (!q || q->broken)
    return 0;
  *(volatile ushort *)(notify_base + (uint)q->notify_off * notify_mult) = (ushort)q->index;
  return 1;
}

static int
has_used(struct vring_q *q)
{
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return *(volatile ushort *)&q->used->idx != q->last_used;
}

// virtqueue_get_buf(vq, &len): the next request the device has finished.
void *
kpi_virtqueue_get_buf(void *lq, uint *len)
{
  struct vring_q *q = vq_of(lq);
  if (!q || !has_used(q))
    return 0;
  struct vused_elem e = q->used->ring[q->last_used % q->num];
  q->last_used++;
  uint head = e.id;
  if (head >= q->num)
    return 0;
  if (len)
    *len = e.len;

  // Copy back what the device wrote, give the bounces back, free the chain.
  uint idx = head, n = 0;
  for (;;) {
    struct seg *s = &q->segs[idx];
    if (s->bounce) {
      if (s->in) {
        __builtin_memcpy(s->orig, s->bounce, s->len);
        if (kpi_virtio_trace && s->len >= 4) {
          kpi_log("virtio: q"); kpi_lognum(q->index); kpi_log(" answer 0x");
          kpi_loghex(*(uint *)s->orig, 4); kpi_log("\n");
        }
      }
      bp_release(s->bounce, s->len ? s->len : 1);
      s->bounce = 0;
    }
    n++;
    if (!(q->desc[idx].flags & VRING_DESC_F_NEXT))
      break;
    idx = q->desc[idx].next;
  }
  q->desc[idx].next = (ushort)q->free_head;
  q->free_head = head;
  q->num_free += n;
  set_num_free(q);
  void *d = q->data[head];
  q->data[head] = 0;
  kpi_virtio_done++;
  return d;
}

void
kpi_virtqueue_disable_cb(void *lq)
{
  struct vring_q *q = vq_of(lq);
  if (q) {
    q->cb_enabled = 0;
    q->avail->flags |= VRING_AVAIL_F_NO_INTERRUPT;
  }
}

// true when nothing is pending, so the driver may stop polling.
int
kpi_virtqueue_enable_cb(void *lq)
{
  struct vring_q *q = vq_of(lq);
  if (!q)
    return 1;
  q->cb_enabled = 1;
  q->avail->flags &= (ushort)~VRING_AVAIL_F_NO_INTERRUPT;
  return !has_used(q);
}

// --- scatterlists --------------------------------------------------------------
//
// A scatterlist entry names a page, an offset into it and a length; page_link
// holds the page pointer with bit 0 meaning "the next entry is a pointer to
// another list" and bit 1 "this is the last entry". A page here is an address
// in disguise (KPI_PAGE_TO_VA), so a buffer's entry is its own address.

#define KPI_VA_TO_PAGE(v) ((uint64)((((unsigned long)(v)) >> 12) << 6))

void
kpi_sg_init_one(unsigned char *sg, void *buf, uint len)
{
  __builtin_memset(sg, 0, L.sg_size);
  wr64(sg, L.sg_link, KPI_VA_TO_PAGE(buf) | 2);
  wr32(sg, L.sg_offset, (uint)((unsigned long)buf & 4095));
  wr32(sg, L.sg_length, len);
}

unsigned char *kpi_sg_next(unsigned char *sg) { return sg_next_entry(sg); }

int
kpi_sg_alloc_table(unsigned char *t, uint n, uint gfp)
{
  (void)gfp;
  if (!n) return -EINVAL;
  unsigned char *sgl = kpi_kmalloc((unsigned long)n * L.sg_size, 0);
  if (!sgl) return -ENOMEM;
  wr64(sgl + (unsigned long)(n - 1) * L.sg_size, L.sg_link, 2);
  wr64(t, L.sgt_sgl, (uint64)sgl);
  wr32(t, L.sgt_nents, n);
  wr32(t, L.sgt_orig, n);
  return 0;
}

void kpi_sg_free_table(unsigned char *t) { wr64(t, L.sgt_sgl, 0); wr32(t, L.sgt_nents, 0); wr32(t, L.sgt_orig, 0); }

// One entry per run of pages that follow each other in memory, each run at
// most max_segment bytes.
int
kpi_sg_alloc_table_from_pages(unsigned char *t, void **pages, uint n_pages, uint offset,
                              unsigned long size, uint max_segment, uint gfp)
{
  (void)gfp;
  if (!n_pages) return -EINVAL;
  if (!max_segment) max_segment = ~0u;
  max_segment &= ~4095u;
  if (!max_segment) max_segment = 4096;
  uint runs = 0;
  for (uint i = 0; i < n_pages; ) {
    uint j = i + 1;
    while (j < n_pages && (uint64)pages[j] == (uint64)pages[j - 1] + 64 &&
           (uint64)(j - i + 1) * 4096 <= max_segment)
      j++;
    runs++;
    i = j;
  }
  if (kpi_sg_alloc_table(t, runs, 0) < 0) return -ENOMEM;
  unsigned char *sg = (unsigned char *)rd64(t, L.sgt_sgl);
  unsigned long left = size;
  uint k = 0;
  for (uint i = 0; i < n_pages; k++) {
    uint j = i + 1;
    while (j < n_pages && (uint64)pages[j] == (uint64)pages[j - 1] + 64 &&
           (uint64)(j - i + 1) * 4096 <= max_segment)
      j++;
    unsigned char *e = sg + (unsigned long)k * L.sg_size;
    uint off = i == 0 ? offset : 0;
    unsigned long len = (unsigned long)(j - i) * 4096 - off;
    if (len > left) len = left;
    wr64(e, L.sg_link, (uint64)pages[i] | (k + 1 == runs ? 2 : 0));
    wr32(e, L.sg_offset, off);
    wr32(e, L.sg_length, (uint)len);
    left -= len;
    i = j;
  }
  return 0;
}

// Page iteration: which page of which entry, advancing a page at a time.
static uint
pages_in(unsigned char *sg, int dma)
{
  unsigned long len = dma && L.sg_dma_len != ~0u ? rd32(sg, L.sg_dma_len)
                                                  : rd32(sg, L.sg_offset) + (unsigned long)rd32(sg, L.sg_length);
  return (uint)((len + 4095) >> 12);
}

void
kpi_sg_page_iter_start(unsigned char *pi, unsigned char *sgl, uint nents, unsigned long pgoff)
{
  wr64(pi, L.pi_sg, (uint64)sgl);
  wr32(pi, L.pi_pgoff, (uint)pgoff);
  wr32(pi, L.pi_nents, nents);
  wr32(pi, L.pi_adv, 0);
}

static int
page_iter_next(unsigned char *pi, int dma)
{
  unsigned char *sg = (unsigned char *)rd64(pi, L.pi_sg);
  uint n = rd32(pi, L.pi_nents);
  if (!n || !sg) return 0;
  uint pg = rd32(pi, L.pi_pgoff) + rd32(pi, L.pi_adv);
  wr32(pi, L.pi_adv, 1);
  while (pg >= pages_in(sg, dma)) {
    pg -= pages_in(sg, dma);
    sg = sg_next_entry(sg);
    if (--n == 0 || !sg) {
      wr32(pi, L.pi_nents, n);
      wr64(pi, L.pi_sg, (uint64)sg);
      return 0;
    }
  }
  wr32(pi, L.pi_nents, n);
  wr64(pi, L.pi_sg, (uint64)sg);
  wr32(pi, L.pi_pgoff, pg);
  return 1;
}

int kpi_sg_page_iter_next(unsigned char *pi) { return page_iter_next(pi, 0); }
int kpi_sg_page_iter_dma_next(unsigned char *pi) { return page_iter_next(pi, 1); }

// dma_map_sgtable: with no IOMMU, each entry's bus address is the physical
// address of its memory -- which has to be in the DMA arena, or the device
// cannot be pointed at it, and the mapping fails rather than lie.
int
kpi_dma_map_sgtable(void *dev, unsigned char *t, int dir, unsigned long attrs)
{
  (void)dev; (void)dir; (void)attrs;
  unsigned char *sg = (unsigned char *)rd64(t, L.sgt_sgl);
  uint n = rd32(t, L.sgt_orig);
  for (uint i = 0; i < n && sg; i++, sg = sg_next_entry(sg)) {
    void *va = (void *)(KPI_PAGE_TO_VA(rd64(sg, L.sg_link) & ~3UL) + rd32(sg, L.sg_offset));
    uint64 pa = kpi_phys_of(va);
    if (!pa) {
      kpi_log("virtio: dma_map_sgtable of memory outside the DMA arena\n");
      return -EIO;
    }
    wr64(sg, L.sg_dma, pa);
    if (L.sg_dma_len != ~0u) wr32(sg, L.sg_dma_len, rd32(sg, L.sg_length));
  }
  wr32(t, L.sgt_nents, n);
  return 0;
}

void kpi_dma_sg_nop(void) {}

// --- virtio_config_ops ---------------------------------------------------------

static void
op_get(void *vdev, uint offset, void *buf, uint len)
{
  (void)vdev;
  for (uint i = 0; i < len; i++)
    ((unsigned char *)buf)[i] = devcfg[offset + i];
}

static void
op_set(void *vdev, uint offset, const void *buf, uint len)
{
  (void)vdev;
  for (uint i = 0; i < len; i++)
    devcfg[offset + i] = ((const unsigned char *)buf)[i];
}

static uint op_generation(void *vdev) { (void)vdev; return c8(CC_GENERATION); }
static unsigned char op_get_status(void *vdev) { (void)vdev; return c8(CC_STATUS); }
static void op_set_status(void *vdev, unsigned char s) { (void)vdev; w8(CC_STATUS, s); }

static void
op_reset(void *vdev)
{
  (void)vdev;
  w8(CC_STATUS, 0);
  for (int i = 0; i < 100000 && c8(CC_STATUS); i++)
    ;
}

// find_vqs(vdev, nvqs, vqs[], vqs_info[], desc)
static int
op_find_vqs(void *vdev, uint nvqs, void **vqs, unsigned char *info, void *desc)
{
  (void)desc;
  uint max = c16(CC_NUMQ);
  for (uint i = 0; i < nvqs; i++) {
    unsigned char *vi = info + (unsigned long)i * L.vqi_size;
    const char *name = (const char *)rd64(vi, L.vqi_name);
    void *cb = (void *)rd64(vi, L.vqi_callback);
    if (!name) {                     // a slot the driver does not want
      vqs[i] = 0;
      continue;
    }
    if (i >= max)
      return -ENOENT;
    vqs[i] = setup_queue(vdev, i, cb, name);
    if (!vqs[i])
      return -ENOMEM;
  }
  return 0;
}

static void op_del_vqs(void *vdev) { (void)vdev; }
static void op_synchronize_cbs(void *vdev) { (void)vdev; }

static uint64
op_get_features(void *vdev)
{
  (void)vdev;
  w32(CC_DFSELECT, 0);
  uint64 f = c32(CC_DF);
  w32(CC_DFSELECT, 1);
  f |= (uint64)c32(CC_DF) << 32;
  return f;
}

static int
op_finalize_features(void *vdev)
{
  uint64 f = rd64(vdev, L.vd_features);
  w32(CC_GFSELECT, 0);
  w32(CC_GF, (uint)f);
  w32(CC_GFSELECT, 1);
  w32(CC_GF, (uint)(f >> 32));
  return 0;
}

static const char *op_bus_name(void *vdev) { (void)vdev; return "ldls-virtio-pci"; }
static int op_set_vq_affinity(void *vq, const void *m) { (void)vq; (void)m; return 0; }
static const void *op_get_vq_affinity(void *vdev, int i) { (void)vdev; (void)i; return 0; }
static int op_get_shm_region(void *vdev, void *r, unsigned char id) { (void)vdev; (void)r; (void)id; return 0; }
static int op_einval(void *vq) { (void)vq; return -EINVAL; }

static void *const op_fns[17] = {
  (void *)op_get, (void *)op_set, (void *)op_generation, (void *)op_get_status,
  (void *)op_set_status, (void *)op_reset, (void *)op_find_vqs, (void *)op_del_vqs,
  (void *)op_synchronize_cbs, (void *)op_get_features, (void *)op_finalize_features,
  (void *)op_bus_name, (void *)op_set_vq_affinity, (void *)op_get_vq_affinity,
  (void *)op_get_shm_region, (void *)op_einval, (void *)op_einval,
};

// --- the rest of the virtio core's exports ----------------------------------------

int
kpi_register_virtio_driver(void *drv, void *owner)
{
  (void)owner;
  if (!g_drv) {
    g_drv = drv;
    g_registered = 1;
  }
  return 0;
}

void kpi_unregister_virtio_driver(void *drv) { if (drv == g_drv) g_registered = 0; }

int
kpi_is_virtio_device(void *dev)
{
  return g_vdev && dev == (unsigned char *)g_vdev + L.vd_dev;
}

void kpi_virtio_reset_device(void *vdev) { op_reset(vdev); }

// Linux BUG()s when a driver tests a feature it never offered; a driver that
// does that here is told so and goes on.
void
kpi_virtio_check_driver_offered_feature(void *vdev, uint fbit)
{
  (void)vdev;
  if (!g_drv)
    return;
  const uint *t = (const uint *)rd64(g_drv, L.drv_ftable);
  uint n = rd32(g_drv, L.drv_fsize);
  for (uint i = 0; i < n; i++)
    if (t[i] == fbit)
      return;
  if (fbit >= 24 && fbit < 41)        // transport features are always fine
    return;
  kpi_log("virtio: the driver tested feature "); kpi_lognum(fbit);
  kpi_log(", which it never offered\n");
}

int kpi_virtio_driver_registered(void) { return g_registered; }

// --- the interrupt, polled ------------------------------------------------------

static void *poll_stack;
static int poll_word;

static void
poller(void *arg)
{
  (void)arg;
  for (;;) {
    struct timespec ts = { 0, 1000000 };
    futex(&poll_word, FUTEX_WAIT_PRIVATE, 0, &ts, 0, 0);
    for (int i = 0; i < nqueues; i++) {
      struct vring_q *q = &queues[i];
      if (!q->cb_enabled || !has_used(q))
        continue;
      void (*cb)(void *) = (void (*)(void *))rd64(q->lq, L.vq_callback);
      if (!cb)
        continue;
      kpi_driver_enter();
      if (q->cb_enabled && has_used(q))
        cb(q->lq);
      kpi_driver_leave();
    }
  }
}

// --- probe ----------------------------------------------------------------------

// The virtio-PCI capabilities, out of config space.
static int
find_caps(void)
{
  extern int kpi_pci_read_config_word(void *pdev, int where, unsigned short *v);
  unsigned short st, w;
  int bars_mapped[6] = { 0 };
  void *bar_va[6] = { 0 };
  extern void *kpi_pci_iomap(void *pdev, int bar, unsigned long max);

  kpi_pci_read_config_word(0, 0x06, &st);
  if (!(st & 0x10))
    return -1;
  kpi_pci_read_config_word(0, 0x34, &w);
  unsigned pos = w & 0xFC;
  for (int guard = 0; pos && guard < 48; guard++) {
    unsigned short h, t, o0, o1, l0, l1, m0, m1;
    kpi_pci_read_config_word(0, (int)pos, &h);           // vndr, next
    kpi_pci_read_config_word(0, (int)pos + 2, &t);       // len, cfg_type
    unsigned vndr = h & 0xFF, next = (h >> 8) & 0xFC, type = (t >> 8) & 0xFF;
    if (vndr == 0x09) {
      unsigned short bw;
      kpi_pci_read_config_word(0, (int)pos + 4, &bw);    // bar, id
      unsigned bar = bw & 0xFF;
      kpi_pci_read_config_word(0, (int)pos + 8, &o0);
      kpi_pci_read_config_word(0, (int)pos + 10, &o1);
      kpi_pci_read_config_word(0, (int)pos + 12, &l0);
      kpi_pci_read_config_word(0, (int)pos + 14, &l1);
      uint offset = o0 | (uint)o1 << 16;
      (void)l0; (void)l1;
      if (bar < 6 && type >= 1 && type <= 4) {
        if (!bars_mapped[bar]) {
          bar_va[bar] = kpi_pci_iomap(0, (int)bar, 0);
          bars_mapped[bar] = 1;
        }
        volatile unsigned char *base = bar_va[bar];
        if (base) {
          if (type == VIRTIO_PCI_CAP_COMMON_CFG && !common) common = base + offset;
          if (type == VIRTIO_PCI_CAP_ISR_CFG && !isr) isr = base + offset;
          if (type == VIRTIO_PCI_CAP_DEVICE_CFG && !devcfg) devcfg = base + offset;
          if (type == VIRTIO_PCI_CAP_NOTIFY_CFG && !notify_base) {
            notify_base = base + offset;
            kpi_pci_read_config_word(0, (int)pos + 16, &m0);
            kpi_pci_read_config_word(0, (int)pos + 18, &m1);
            notify_mult = m0 | (uint)m1 << 16;
          }
        }
      }
    }
    pos = next;
  }
  return (common && notify_base && devcfg) ? 0 : -1;
}

// The device ids the registered driver claims, for ldlsd to find on the bus:
// virtio device N is PCI 1af4:(0x1040 + N).
int
kpi_virtio_pci_ids(uint *pci_device, int max)
{
  int n = 0;
  if (!g_drv || !L.ok)
    return 0;
  unsigned char *t = (unsigned char *)rd64(g_drv, L.drv_idtable);
  for (int i = 0; t && i < 64 && n < max; i++) {
    uint dev = rd32(t + (unsigned long)i * L.id_size, L.id_device);
    if (dev == 0)
      break;
    pci_device[n++] = 0x1040 + dev;
  }
  return n;
}

// Do what virtio_dev_probe does, against the device ldlsd has claimed, whose
// pci_dev it made: reset, acknowledge, negotiate, then the driver's probe.
int
kpi_virtio_probe(void *pdev, unsigned pd_dev, uint pci_device)
{
  if (!L.ok || !g_drv) {
    kpi_log("virtio: no layout or no driver\n");
    return -1;
  }
  if (find_caps() < 0) {
    kpi_log("virtio: this device has no modern virtio capabilities\n");
    return -1;
  }
  if (bp_init() < 0) {
    kpi_log("virtio: no DMA memory for bounce buffers\n");
    return -1;
  }

  unsigned char *vdev = kpi_kmalloc(L.vd_size, 0);
  unsigned char *ops = kpi_kmalloc(L.ops_size, 0);
  unsigned char *bus = kpi_kmalloc(L.bus_size, 0);
  if (!vdev || !ops || !bus)
    return -1;
  g_vdev = vdev;
  for (int i = 0; i < 17; i++)
    if (L.op[i] != ~0u)
      wr64(ops, L.op[i], (uint64)op_fns[i]);
  wr64(bus, L.bus_name, (uint64)"virtio");

  static char name[16] = "virtio0";
  unsigned char *dev = vdev + L.vd_dev;
  wr32(vdev, L.vd_index, 0);
  wr32(vdev, L.vd_id + L.id_device, pci_device - 0x1040);
  wr32(vdev, L.vd_id + L.id_vendor, 0x1af4);
  wr64(vdev, L.vd_config, (uint64)ops);
  wr64(vdev, L.vd_vqs, (uint64)(vdev + L.vd_vqs));
  wr64(vdev, L.vd_vqs + 8, (uint64)(vdev + L.vd_vqs));
  wr64(dev, L.dev_parent, (uint64)((unsigned char *)pdev + pd_dev));
  wr64(dev, L.dev_bus, (uint64)bus);
  wr64(dev, L.dev_driver, (uint64)((unsigned char *)g_drv + L.drv_driver));
  wr64(dev, L.dev_kobj_name, (uint64)name);
  {
    // A 64-bit DMA mask, as Linux's transport leaves it.
    uint64 *mask = kpi_kmalloc(8, 0);
    *mask = ~0ULL;
    wr64(dev, L.dev_dma_mask, (uint64)mask);
    wr64(dev, L.dev_coherent, ~0ULL);
    // device_dma_parameters, which dma_set_max_seg_size() writes into and
    // WARNs without. Three words; a page is plenty.
    wr64(dev, L.dev_dma_parms, (uint64)kpi_kmalloc(64, 0));
  }

  // Reset, acknowledge, and say a driver is here.
  op_reset(vdev);
  w8(CC_STATUS, ST_ACKNOWLEDGE);
  w8(CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER);

  // Features: what both sides offer. VERSION_1 is the transport's own.
  uint64 devf = op_get_features(vdev), drvf = 1ULL << F_VERSION_1;
  const uint *t = (const uint *)rd64(g_drv, L.drv_ftable);
  uint n = rd32(g_drv, L.drv_fsize);
  for (uint i = 0; i < n; i++)
    if (t[i] < 64)
      drvf |= 1ULL << t[i];
  wr64(vdev, L.vd_features, devf & drvf);
  kpi_log("virtio: device features 0x"); kpi_loghex(devf, 16);
  kpi_log(", agreed 0x"); kpi_loghex(devf & drvf, 16); kpi_log("\n");

  int (*validate)(void *) = (int (*)(void *))rd64(g_drv, L.drv_validate);
  if (validate && validate(vdev) != 0) {
    kpi_log("virtio: the driver's validate refused the device\n");
    return -1;
  }
  op_finalize_features(vdev);
  w8(CC_STATUS, ST_ACKNOWLEDGE | ST_DRIVER | ST_FEATURES_OK);
  if (!(c8(CC_STATUS) & ST_FEATURES_OK)) {
    kpi_log("virtio: the device did not accept the features\n");
    return -1;
  }

  // VIRTIO_F_ACCESS_PLATFORM (33), for the driver only. Without it a virtio
  // driver skips the DMA API and works out physical addresses itself, from
  // struct page -- which in LDLS is the process's *virtual* address, so the
  // device was pointed at the wrong memory and read nothing. With it, every
  // address goes through dma_map_*, where the real physical address is known.
  // The device is not told: there is no IOMMU, so bus address and physical
  // address are the same and it sees exactly what it would have.
  wr64(vdev, L.vd_features, rd64(vdev, L.vd_features) | (1ULL << 33));

  if (kpi_start_thread(poller, 0, 0, &poll_stack) < 0) {
    kpi_log("virtio: cannot start the interrupt poller\n");
    return -1;
  }

  int (*probe)(void *) = (int (*)(void *))rd64(g_drv, L.drv_probe);
  kpi_log("virtio: calling the driver's probe\n");
  int r = probe ? probe(vdev) : -1;
  if (r == 0 && !(c8(CC_STATUS) & ST_DRIVER_OK))
    w8(CC_STATUS, (unsigned char)(c8(CC_STATUS) | ST_DRIVER_OK));
  if (r != 0)
    w8(CC_STATUS, (unsigned char)(c8(CC_STATUS) | ST_FAILED));
  return r;
}

const struct kpi_sym kpi_virtio_table[] = {
  { "__register_virtio_driver",            (void *)kpi_register_virtio_driver },
  { "unregister_virtio_driver",            (void *)kpi_unregister_virtio_driver },
  { "is_virtio_device",                    (void *)kpi_is_virtio_device },
  { "virtio_reset_device",                 (void *)kpi_virtio_reset_device },
  { "virtio_check_driver_offered_feature", (void *)kpi_virtio_check_driver_offered_feature },
  { "virtqueue_add_sgs",                   (void *)kpi_virtqueue_add_sgs },
  { "virtqueue_kick_prepare",              (void *)kpi_virtqueue_kick_prepare },
  { "virtqueue_notify",                    (void *)kpi_virtqueue_notify },
  { "virtqueue_get_buf",                   (void *)kpi_virtqueue_get_buf },
  { "virtqueue_disable_cb",                (void *)kpi_virtqueue_disable_cb },
  { "virtqueue_enable_cb",                 (void *)kpi_virtqueue_enable_cb },
  { "sg_init_one",                         (void *)kpi_sg_init_one },
  { "sg_next",                             (void *)kpi_sg_next },
  { "sg_alloc_table",                      (void *)kpi_sg_alloc_table },
  { "sg_free_table",                       (void *)kpi_sg_free_table },
  { "sg_alloc_table_from_pages_segment",   (void *)kpi_sg_alloc_table_from_pages },
  { "__sg_page_iter_start",                (void *)kpi_sg_page_iter_start },
  { "__sg_page_iter_next",                 (void *)kpi_sg_page_iter_next },
  { "__sg_page_iter_dma_next",             (void *)kpi_sg_page_iter_dma_next },
  { "dma_map_sgtable",                     (void *)kpi_dma_map_sgtable },
  { "dma_unmap_sg_attrs",                  (void *)kpi_dma_sg_nop },
  { "__dma_sync_sg_for_device",            (void *)kpi_dma_sg_nop },
};
const int kpi_virtio_count = (int)(sizeof(kpi_virtio_table) / sizeof(kpi_virtio_table[0]));
