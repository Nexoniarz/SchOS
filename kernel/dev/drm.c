// SPDX-License-Identifier: GPL-2.0-or-later
//
// /dev/dri/card0: a KMS device over the screen the kernel already draws on.
//
// What Linux's simpledrm is: the boot display -- the firmware framebuffer, the
// Bochs VGA, the kernel's own virtio-gpu -- offered through the DRM/KMS
// interface, so that programs written for KMS run here. That is every Wayland
// compositor (wlroots, Weston, KWin, Mutter), Xorg's modesetting driver, Mesa's
// software rasterisers, and plymouth-style tools. They draw with the CPU into
// dumb buffers; this copies a buffer to the screen when they flip to it. Linux's
// GPU drivers, in LKL, will serve real /dev/dri nodes later, and anything
// that runs on this runs on those unchanged.
//
// The shape a client sees, and that wlroots' legacy path and modetest expect:
//
//   one CRTC (32), its primary plane (31) and cursor plane (30), one encoder (33), one connector
//   (34, "Virtual-1", connected), one mode: the screen's, at 60 Hz.
//   properties: the plane's "type" (Primary), the connector's "DPMS" and
//   "non-desktop".
//   dumb buffers at 32 bpp, XRGB8888 and ARGB8888 framebuffers.
//   PAGE_FLIP with an event, paced to 60 Hz; SETCRTC; SETPLANE; DIRTYFB;
//   WAIT_VBLANK; PRIME, through memfds.
//
// The cursor plane is emulated: CURSOR/CURSOR2 keep an ARGB buffer and a
// position, and it is blended over the frame where it is presented, so moving
// the pointer redraws two small rectangles rather than the screen.
//
// Not implemented, deliberately for now: the atomic API (SET_CLIENT_CAP ATOMIC
// says no, so clients use the legacy calls), gamma tables (size 0).
//
// **Dumb buffers are memfd segments** (kernel/sys/sys_mem.c). mmap of one
// takes a reference on the segment and munmap or exit drops it, so a buffer
// destroyed while still mapped keeps its pages until the last mapping goes --
// the lifetime rule Linux has, from machinery that already exists. PRIME
// export hands out the segment as a memfd, which is what a dma-buf of system
// memory is to its importer.
//
// **One context per device, for now.** Handles, framebuffers and the event
// queue belong to the device, not to each open file, and are released when
// the last opener closes it. One display server at a time works; a second
// client (a screenshot tool, a second compositor) shares the namespace, which
// is the thing to fix before that matters. docs/architecture/drm.md.
//
// Layouts and numbers: include/uapi/drm.h, Linux's ABI.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "core/proc.h"
#include "fs/fs.h"
#include "fs/file.h"
#include "core/uaccess.h"
#include "uapi/errno.h"
#include "uapi/drm.h"
#include "gfx/gfx.h"
#include "gfx/display.h"
#include "dev/vt.h"

extern int  memfd_kernel(uint64 size);
extern uint poll_generation(void);
extern void poll_kick(void);

#define ID_CURSOR     30
#define ID_PLANE      31
#define ID_CRTC       32
#define ID_ENCODER    33
#define ID_CONNECTOR  34
#define PROP_TYPE     1
#define PROP_DPMS     2
#define PROP_NONDESK  3

#define DRM_NBUF   64
#define NFB    64
#define NEVENT 16
#define FB_ID0 64

// hrefs: how many times the handle has been handed out -- created once, and
// again each time PRIME imports the same object. Linux gives each file its own
// handle with its own count; with one namespace the count is what keeps the
// allocator's close and the display's close from destroying each other's.
struct dbuf { int used; int seg; uint width, height, pitch; uint64 size; int destroyed; int fbrefs; int hrefs; };
struct dfb  { int used; uint handle, width, height, pitch, offset, format; };

// A sleep lock: every caller is a process -- ioctl, read, poll -- and the
// ioctls copy to and from user memory, which can fault and sleep.
static struct {
  struct sleeplock lock;
  int    ready;
  int    opens;
  int    drew;                  // the screen has been ours since the last close
  struct dbuf buf[DRM_NBUF];
  struct dfb  fb[NFB];
  uint   scanout_fb;            // the fb on the CRTC, 0 when off
  uint   dpms;
  uint64 vblank_seq;
  uint64 next_vblank_us;        // when the next paced event may be delivered
  struct vt *took_vt;           // the terminal we put in graphics mode, to give back
  struct file *cur;             // the file the ioctl in progress came through
  // The cursor plane, emulated: an ARGB8888 buffer blended over the frame
  // where it is drawn. cur_handle 0: hidden.
  uint   cur_handle, cur_w, cur_h;
  int    cur_x, cur_y, cur_hx, cur_hy;
  // What a session did, for the log when it ends.
  uint64 n_flips, n_events_read, n_dirty, n_cursor, n_present;
  struct { struct drm_event_vblank ev; uint64 due_us; } q[NEVENT];
  int    nq;
} D;

static struct dbuf *buf_of(uint handle);

static void
d_init(void)
{
  if (!D.ready) {
    initsleeplock(&D.lock, "drm");
    D.ready = 1;
  }
}

static uint64
now_us(void)
{
  uint64 s, us;
  monotonic(&s, &us);
  return s * 1000000ULL + us;
}

// --- the screen --------------------------------------------------------------

static int
screen(int *w, int *h)
{
  if (!gfx_scanout_live() || gfx_fb_bpp() != 32)
    return -1;
  gfx_dims(w, h);
  return 0;
}

static void
fill_mode(struct drm_mode_modeinfo *m)
{
  int w, h;
  memset(m, 0, sizeof(*m));
  if (screen(&w, &h) < 0)
    return;
  // The firmware says nothing about timings, so the signal is described the
  // way simpledrm does it: no blanking, 60 Hz. The clock is in kHz.
  m->hdisplay = m->hsync_start = m->hsync_end = m->htotal = (ushort)w;
  m->vdisplay = m->vsync_start = m->vsync_end = m->vtotal = (ushort)h;
  m->clock = (uint)((uint64)w * (uint64)h * 60 / 1000);
  m->vrefresh = 60;
  m->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
  // "WxH", as Linux names a mode.
  char *q = m->name;
  int vals[2] = { w, h };
  for (int k = 0; k < 2; k++) {
    char t[12];
    int n = 0, v = vals[k];
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
    while (n) *q++ = t[--n];
    if (k == 0) *q++ = 'x';
  }
  *q = 0;
}

// Copy framebuffer `id` onto the screen, rectangle by rectangle. The display
// class's back buffer when the bound display is this screen, so the driver
// behind it -- virtio-gpu's transfer and flush, the Bochs VGA's copy -- does
// its part; the framebuffer itself otherwise.
static void
present(uint id, int x0, int y0, int x1, int y1)
{
  int w, h;
  if (screen(&w, &h) < 0 || id < FB_ID0 || id >= FB_ID0 + NFB)
    return;
  struct dfb *f = &D.fb[id - FB_ID0];
  if (!f->used)
    return;
  struct dbuf *b = &D.buf[f->handle - 1];

  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > w) x1 = w;
  if (y1 > h) y1 = h;
  if (x1 > (int)f->width) x1 = (int)f->width;
  if (y1 > (int)f->height) y1 = (int)f->height;
  if (x0 >= x1 || y0 >= y1 || !gfx_scanout_pin())
    return;

  uint32 stride = 0;
  uchar *dst = 0;
  uint64 sp = display_scanout_phys();
  int via_display = 0;
  if (sp == 0 || sp == gfx_fb_phys()) {
    dst = display_acquire(&stride);
    via_display = dst != 0;
  }
  if (!dst) {
    dst = (uchar *)gfx_hw_ptr();
    stride = gfx_fb_stride();
  }
  if (!dst) {
    gfx_scanout_unpin();
    return;
  }

  // A row of the buffer can cross pages, which are not contiguous; copy each
  // row in page-sized pieces.
  for (int y = y0; y < y1; y++) {
    uint64 src = (uint64)f->offset + (uint64)y * f->pitch + (uint64)x0 * 4;
    uint64 left = (uint64)(x1 - x0) * 4;
    uchar *d = dst + (uint64)y * stride + (uint64)x0 * 4;
    while (left) {
      int pg = (int)(src / PGSIZE);
      uint64 in = src % PGSIZE, n = PGSIZE - in;
      if (n > left) n = left;
      char *p = shm_page(b->seg, pg);
      if (p) memmove(d, p + in, n);
      else memset(d, 0, n);           // never touched: zeroes, as mapped
      d += n; src += n; left -= n;
    }
  }
  // The cursor, over whatever part of it falls in the rectangle.
  struct dbuf *cb = D.cur_handle ? buf_of(D.cur_handle) : 0;
  if (cb) {
    int cx0 = D.cur_x - D.cur_hx, cy0 = D.cur_y - D.cur_hy;
    for (int y = y0; y < y1; y++) {
      int cy = y - cy0;
      if (cy < 0 || cy >= (int)D.cur_h) continue;
      for (int x = x0; x < x1; x++) {
        int cx = x - cx0;
        if (cx < 0 || cx >= (int)D.cur_w) continue;
        uint64 o = (uint64)cy * cb->pitch + (uint64)cx * 4;
        char *pg = shm_page(cb->seg, (int)(o / PGSIZE));
        if (!pg) continue;
        uint s = *(uint *)(pg + o % PGSIZE), al = s >> 24;
        if (!al) continue;
        uint *dp = (uint *)(dst + (uint64)y * stride + (uint64)x * 4), d = *dp;
        // Premultiplied, as DRM's ARGB cursors are.
        uint r = ((s >> 16) & 0xff) + (((d >> 16) & 0xff) * (255 - al)) / 255;
        uint g = ((s >> 8) & 0xff) + (((d >> 8) & 0xff) * (255 - al)) / 255;
        uint b = (s & 0xff) + ((d & 0xff) * (255 - al)) / 255;
        *dp = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
      }
    }
  }
  if (via_display)
    display_present(x0, y0, x1 - x0, y1 - y0);
  else
    asm volatile("sfence" ::: "memory");
  gfx_scanout_unpin();
  D.drew = 1;
  D.n_present++;
}

// Redraw where the cursor is, and where it was.
static void
cursor_damage(int ox, int oy, uint ow, uint oh)
{
  int w, h;
  if (!D.scanout_fb || screen(&w, &h) < 0)
    return;
  if (ow && oh)
    present(D.scanout_fb, ox, oy, ox + (int)ow, oy + (int)oh);
  if (D.cur_handle)
    present(D.scanout_fb, D.cur_x - D.cur_hx, D.cur_y - D.cur_hy,
            D.cur_x - D.cur_hx + (int)D.cur_w, D.cur_y - D.cur_hy + (int)D.cur_h);
}

static int
set_cursor(uint flags, int x, int y, uint w, uint h, uint handle, int hx, int hy, int has_hot)
{
  int ox = D.cur_x - D.cur_hx, oy = D.cur_y - D.cur_hy;
  uint ow = D.cur_handle ? D.cur_w : 0, oh = D.cur_handle ? D.cur_h : 0;
  if (flags & DRM_MODE_CURSOR_BO) {
    if (handle) {
      struct dbuf *b = buf_of(handle);
      if (!b || w > 256 || h > 256 || (uint64)b->pitch * h > b->size) return -EINVAL;
      D.cur_handle = handle;
      D.cur_w = w;
      D.cur_h = h;
      if (has_hot) { D.cur_hx = hx; D.cur_hy = hy; }
      else { D.cur_hx = D.cur_hy = 0; }
    } else {
      D.cur_handle = 0;
    }
  }
  if (flags & DRM_MODE_CURSOR_MOVE) {
    D.cur_x = x + (has_hot ? D.cur_hx : 0);
    D.cur_y = y + (has_hot ? D.cur_hy : 0);
  }
  cursor_damage(ox, oy, ow, oh);
  return 0;
}

// --- objects -----------------------------------------------------------------

static struct dbuf *
buf_of(uint handle)
{
  if (handle < 1 || handle > DRM_NBUF || !D.buf[handle - 1].used || D.buf[handle - 1].destroyed)
    return 0;
  return &D.buf[handle - 1];
}

static void
buf_put(struct dbuf *b)
{
  if (b->destroyed && b->fbrefs == 0) {
    shm_detach(b->seg);           // the pages go with the last mapping
    memset(b, 0, sizeof(*b));
  }
}

static int
new_buf(int seg, uint w, uint h, uint pitch, uint64 size)
{
  for (int i = 0; i < DRM_NBUF; i++)
    if (!D.buf[i].used) {
      D.buf[i] = (struct dbuf){ 1, seg, w, h, pitch, size, 0, 0, 1 };
      return i + 1;
    }
  return -ENOSPC;
}

static int
add_fb(uint handle, uint w, uint h, uint pitch, uint offset, uint format, uint *out)
{
  struct dbuf *b = buf_of(handle);
  if (!b)
    return -ENOENT;
  if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888)
    return -EINVAL;
  if (!w || !h || pitch < w * 4 || (uint64)offset + (uint64)pitch * h > b->size)
    return -EINVAL;
  for (int i = 0; i < NFB; i++)
    if (!D.fb[i].used) {
      D.fb[i] = (struct dfb){ 1, handle, w, h, pitch, offset, format };
      b->fbrefs++;
      *out = FB_ID0 + (uint)i;
      return 0;
    }
  return -ENOSPC;
}

static int
rm_fb(uint id)
{
  if (id < FB_ID0 || id >= FB_ID0 + NFB || !D.fb[id - FB_ID0].used)
    return -ENOENT;
  struct dfb *f = &D.fb[id - FB_ID0];
  struct dbuf *b = &D.buf[f->handle - 1];
  f->used = 0;
  if (b->used) {
    b->fbrefs--;
    buf_put(b);
  }
  if (D.scanout_fb == id)
    D.scanout_fb = 0;             // Linux turns the CRTC off; the picture stays
  return 0;
}

static int
fb_ok(uint id)
{
  return id >= FB_ID0 && id < FB_ID0 + NFB && D.fb[id - FB_ID0].used;
}

// Queue an event, delivered at the next 60 Hz boundary. A flip here takes
// effect at once, but a compositor paces itself on these events, and handing
// them out immediately would have it draw as fast as the CPU allows.
static int
queue_event(uint type, uint64 user_data)
{
  if (D.nq >= NEVENT)
    return -EBUSY;
  uint64 now = now_us();
  if (D.next_vblank_us < now)
    D.next_vblank_us = now;
  D.next_vblank_us += 16667;
  struct drm_event_vblank *e = &D.q[D.nq].ev;
  memset(e, 0, sizeof(*e));
  e->base.type = type;
  e->base.length = sizeof(*e);
  e->user_data = user_data;
  e->sequence = (uint)++D.vblank_seq;
  e->crtc_id = ID_CRTC;
  D.q[D.nq].due_us = D.next_vblank_us;
  D.nq++;
  return 0;
}

static int
event_ready(void)
{
  return D.nq > 0 && D.q[0].due_us <= now_us();
}

// --- copying arrays out, the way every count/pointer pair works ---------------

// Linux's convention: the caller says how many it has room for; if that is
// enough the array is written, and either way the count is set to how many
// there are. A first call with zeroes asks for the counts.
static int
put_u32s(uint64 ptr, uint room, const uint *v, uint n)
{
  if (ptr && room >= n && n)
    return copy_to_user(ptr, v, n * sizeof(uint)) < 0 ? -EFAULT : 0;
  return 0;
}

static int
put_u64s(uint64 ptr, uint room, const uint64 *v, uint n)
{
  if (ptr && room >= n && n)
    return copy_to_user(ptr, v, n * sizeof(uint64)) < 0 ? -EFAULT : 0;
  return 0;
}

// The properties each object has: ids and values.
static uint
props_of(uint obj, uint *ids, uint64 *vals)
{
  if (obj == ID_PLANE || obj == ID_CURSOR) {
    ids[0] = PROP_TYPE; vals[0] = obj == ID_PLANE ? DRM_PLANE_TYPE_PRIMARY : 2;  // Cursor
    return 1;
  }
  if (obj == ID_CONNECTOR) {
    ids[0] = PROP_DPMS; vals[0] = D.dpms;
    ids[1] = PROP_NONDESK; vals[1] = 0;
    return 2;
  }
  return 0;
}

static int
get_property(struct drm_mode_get_property *p)
{
  static const struct drm_mode_property_enum types[3] = {
    { 0, "Overlay" }, { 1, "Primary" }, { 2, "Cursor" } };
  static const struct drm_mode_property_enum dpms[4] = {
    { 0, "On" }, { 1, "Standby" }, { 2, "Suspend" }, { 3, "Off" } };
  const struct drm_mode_property_enum *e = 0;
  uint ne = 0;
  uint64 vals[4];
  uint nv;

  memset(p->name, 0, sizeof(p->name));
  switch (p->prop_id) {
  case PROP_TYPE:
    safestrcpy(p->name, "type", sizeof(p->name));
    p->flags = DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE;
    e = types; ne = 3;
    break;
  case PROP_DPMS:
    safestrcpy(p->name, "DPMS", sizeof(p->name));
    p->flags = DRM_MODE_PROP_ENUM;
    e = dpms; ne = 4;
    break;
  case PROP_NONDESK:
    safestrcpy(p->name, "non-desktop", sizeof(p->name));
    p->flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE;
    vals[0] = 0; vals[1] = 1;
    if (put_u64s(p->values_ptr, p->count_values, vals, 2) < 0) return -EFAULT;
    p->count_values = 2;
    p->count_enum_blobs = 0;
    return 0;
  default:
    return -ENOENT;
  }
  nv = ne;
  for (uint i = 0; i < ne; i++) vals[i] = e[i].value;
  if (put_u64s(p->values_ptr, p->count_values, vals, nv) < 0) return -EFAULT;
  if (p->enum_blob_ptr && p->count_enum_blobs >= ne &&
      copy_to_user(p->enum_blob_ptr, e, ne * sizeof(*e)) < 0)
    return -EFAULT;
  p->count_values = nv;
  p->count_enum_blobs = ne;
  return 0;
}

// --- the ioctls ----------------------------------------------------------------

static int
copy_str(uint64 *len, uint64 ptr, const char *s)
{
  uint64 n = strlen(s);
  if (ptr && *len)
    if (copy_to_user(ptr, s, n < *len ? n : *len) < 0)
      return -EFAULT;
  *len = n;
  return 0;
}

// A client has put a picture on the CRTC. The kernel console must stop
// drawing over it, as Linux's fbcon does while a DRM master holds the screen;
// a compositor has already said so through KDSETMODE, but a plain KMS program
// (modetest, a kiosk) does not, so the terminal on screen goes to graphics
// mode until the device is closed.
static void
take_screen(void)
{
  // A display server: the boot splash stops drawing (kernel/dev/bootsplash.c).
  bootsplash_end(0);
  struct vt *v = vt_current();
  if (!D.took_vt && v && v->kdmode == KD_TEXT) {
    vt_set_kdmode(v, KD_GRAPHICS);
    D.took_vt = v;
  }
}

static int
do_ioctl(uint nr, void *a)
{
  int w = 0, h = 0;
  int have_screen = screen(&w, &h) == 0;

  switch (nr) {
  case DRM_NR_VERSION: {
    struct drm_version *v = a;
    v->version_major = 1; v->version_minor = 0; v->version_patchlevel = 0;
    // simpledrm's name, so that userspace's handling of a firmware
    // framebuffer device -- prefer a real GPU when there is one, software
    // rendering here -- applies as it would on Linux.
    if (copy_str(&v->name_len, v->name, "simpledrm") < 0 ||
        copy_str(&v->date_len, v->date, "0") < 0 ||
        copy_str(&v->desc_len, v->desc, "SchOS framebuffer KMS") < 0)
      return -EFAULT;
    return 0;
  }
  case DRM_NR_GET_UNIQUE: {
    struct drm_unique *u = a;
    u->unique_len = 0;
    return 0;
  }
  case DRM_NR_GET_MAGIC:
    ((struct drm_auth *)a)->magic = 1;
    return 0;
  case DRM_NR_AUTH_MAGIC:
  case DRM_NR_SET_MASTER:
  case DRM_NR_DROP_MASTER:
    return 0;

  case DRM_NR_GET_CAP: {
    struct drm_get_cap *c = a;
    switch (c->capability) {
    case DRM_CAP_DUMB_BUFFER:          c->value = 1; return 0;
    case DRM_CAP_VBLANK_HIGH_CRTC:     c->value = 1; return 0;
    case DRM_CAP_DUMB_PREFERRED_DEPTH: c->value = 24; return 0;
    case DRM_CAP_DUMB_PREFER_SHADOW:   c->value = 0; return 0;
    case DRM_CAP_PRIME:                c->value = 3; return 0;   // import and export
    case DRM_CAP_TIMESTAMP_MONOTONIC:  c->value = 1; return 0;
    case DRM_CAP_ASYNC_PAGE_FLIP:      c->value = 0; return 0;
    case DRM_CAP_CURSOR_WIDTH:         c->value = 64; return 0;
    case DRM_CAP_CURSOR_HEIGHT:        c->value = 64; return 0;
    case DRM_CAP_ADDFB2_MODIFIERS:     c->value = 0; return 0;
    case DRM_CAP_PAGE_FLIP_TARGET:     c->value = 0; return 0;
    case DRM_CAP_CRTC_IN_VBLANK_EVENT: c->value = 1; return 0;
    case DRM_CAP_SYNCOBJ:              c->value = 0; return 0;
    case DRM_CAP_SYNCOBJ_TIMELINE:     c->value = 0; return 0;
    }
    return -EINVAL;
  }
  case DRM_NR_SET_CLIENT_CAP: {
    struct drm_set_client_cap *c = a;
    switch (c->capability) {
    case DRM_CLIENT_CAP_STEREO_3D:
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
    case DRM_CLIENT_CAP_ASPECT_RATIO:
      return 0;
    case DRM_CLIENT_CAP_ATOMIC:
      return -EOPNOTSUPP;          // the legacy calls, please
    }
    return -EINVAL;
  }

  case DRM_NR_MODE_GETRESOURCES: {
    struct drm_mode_card_res *r = a;
    uint fbs[NFB], nfb = 0;
    for (int i = 0; i < NFB; i++) if (D.fb[i].used) fbs[nfb++] = FB_ID0 + (uint)i;
    uint crtc = ID_CRTC, conn = ID_CONNECTOR, enc = ID_ENCODER;
    if (put_u32s(r->fb_id_ptr, r->count_fbs, fbs, nfb) < 0 ||
        put_u32s(r->crtc_id_ptr, r->count_crtcs, &crtc, 1) < 0 ||
        put_u32s(r->connector_id_ptr, r->count_connectors, &conn, 1) < 0 ||
        put_u32s(r->encoder_id_ptr, r->count_encoders, &enc, 1) < 0)
      return -EFAULT;
    r->count_fbs = nfb; r->count_crtcs = 1; r->count_connectors = 1; r->count_encoders = 1;
    r->min_width = r->min_height = 1;
    r->max_width = r->max_height = 8192;
    return 0;
  }
  case DRM_NR_MODE_GETCONNECTOR: {
    struct drm_mode_get_connector *c = a;
    if (c->connector_id != ID_CONNECTOR) return -ENOENT;
    struct drm_mode_modeinfo m;
    uint enc = ID_ENCODER, ids[4];
    uint64 vals[4];
    uint np = props_of(ID_CONNECTOR, ids, vals);
    fill_mode(&m);
    if (have_screen && c->modes_ptr && c->count_modes >= 1 &&
        copy_to_user(c->modes_ptr, &m, sizeof(m)) < 0)
      return -EFAULT;
    if (put_u32s(c->encoders_ptr, c->count_encoders, &enc, 1) < 0 ||
        put_u32s(c->props_ptr, c->count_props, ids, np) < 0 ||
        put_u64s(c->prop_values_ptr, c->count_props, vals, np) < 0)
      return -EFAULT;
    c->count_modes = have_screen ? 1 : 0;
    c->count_encoders = 1;
    c->count_props = np;
    c->encoder_id = ID_ENCODER;
    c->connector_type = DRM_MODE_CONNECTOR_VIRTUAL;
    c->connector_type_id = 1;
    c->connection = have_screen ? DRM_MODE_CONNECTED : 2;
    c->mm_width = c->mm_height = 0;
    c->subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
    return 0;
  }
  case DRM_NR_MODE_GETENCODER: {
    struct drm_mode_get_encoder *e = a;
    if (e->encoder_id != ID_ENCODER) return -ENOENT;
    e->encoder_type = DRM_MODE_ENCODER_VIRTUAL;
    e->crtc_id = ID_CRTC;
    e->possible_crtcs = 1;
    e->possible_clones = 0;
    return 0;
  }
  case DRM_NR_MODE_GETCRTC: {
    struct drm_mode_crtc *c = a;
    if (c->crtc_id != ID_CRTC) return -ENOENT;
    c->fb_id = D.scanout_fb;
    c->x = c->y = 0;
    c->gamma_size = 0;
    c->mode_valid = D.scanout_fb != 0;
    if (c->mode_valid) fill_mode(&c->mode); else memset(&c->mode, 0, sizeof(c->mode));
    c->count_connectors = 0;
    return 0;
  }
  case DRM_NR_MODE_SETCRTC: {
    struct drm_mode_crtc *c = a;
    if (c->crtc_id != ID_CRTC) return -ENOENT;
    if (!c->mode_valid || c->fb_id == 0) {
      D.scanout_fb = 0;
      return 0;
    }
    uint fb = c->fb_id == 0xffffffffu ? D.scanout_fb : c->fb_id;
    if (!fb_ok(fb)) return -ENOENT;
    if (!have_screen || c->mode.hdisplay != (ushort)w || c->mode.vdisplay != (ushort)h)
      return -EINVAL;             // the one mode there is
    if (c->x || c->y) return -ENOSPC;
    D.scanout_fb = fb;
    take_screen();
    present(fb, 0, 0, w, h);
    return 0;
  }
  case DRM_NR_MODE_GETPLANERESOURCES: {
    struct drm_mode_get_plane_res *r = a;
    uint p[2] = { ID_CURSOR, ID_PLANE };
    if (put_u32s(r->plane_id_ptr, r->count_planes, p, 2) < 0) return -EFAULT;
    r->count_planes = 2;
    return 0;
  }
  case DRM_NR_MODE_GETPLANE: {
    struct drm_mode_get_plane *p = a;
    if (p->plane_id == ID_CURSOR) {
      uint f = DRM_FORMAT_ARGB8888;
      if (put_u32s(p->format_type_ptr, p->count_format_types, &f, 1) < 0) return -EFAULT;
      p->crtc_id = D.cur_handle ? ID_CRTC : 0;
      p->fb_id = 0;
      p->possible_crtcs = 1;
      p->gamma_size = 0;
      p->count_format_types = 1;
      return 0;
    }
    if (p->plane_id != ID_PLANE) return -ENOENT;
    uint fmts[2] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888 };
    if (put_u32s(p->format_type_ptr, p->count_format_types, fmts, 2) < 0) return -EFAULT;
    p->crtc_id = D.scanout_fb ? ID_CRTC : 0;
    p->fb_id = D.scanout_fb;
    p->possible_crtcs = 1;
    p->gamma_size = 0;
    p->count_format_types = 2;
    return 0;
  }
  case DRM_NR_MODE_SETPLANE: {
    struct drm_mode_set_plane *p = a;
    if (p->plane_id != ID_PLANE) return -ENOENT;
    if (p->fb_id == 0) { D.scanout_fb = 0; return 0; }
    if (!fb_ok(p->fb_id)) return -ENOENT;
    D.scanout_fb = p->fb_id;
    take_screen();
    present(p->fb_id, 0, 0, w, h);
    return 0;
  }
  case DRM_NR_MODE_OBJ_GETPROPERTIES: {
    struct drm_mode_obj_get_properties *o = a;
    uint ids[4];
    uint64 vals[4];
    if (o->obj_id != ID_PLANE && o->obj_id != ID_CURSOR && o->obj_id != ID_CONNECTOR &&
        o->obj_id != ID_CRTC && o->obj_id != ID_ENCODER)
      return -ENOENT;
    uint n = props_of(o->obj_id, ids, vals);
    if (put_u32s(o->props_ptr, o->count_props, ids, n) < 0 ||
        put_u64s(o->prop_values_ptr, o->count_props, vals, n) < 0)
      return -EFAULT;
    o->count_props = n;
    return 0;
  }
  case DRM_NR_MODE_GETPROPERTY:
    return get_property(a);
  case DRM_NR_MODE_SETPROPERTY: {
    struct drm_mode_connector_set_property *s = a;
    if (s->connector_id != ID_CONNECTOR || s->prop_id != PROP_DPMS || s->value > 3)
      return -EINVAL;
    D.dpms = (uint)s->value;
    return 0;
  }
  case DRM_NR_MODE_OBJ_SETPROPERTY: {
    struct drm_mode_obj_set_property *s = a;
    if (s->obj_id != ID_CONNECTOR || s->prop_id != PROP_DPMS || s->value > 3)
      return -EINVAL;
    D.dpms = (uint)s->value;
    return 0;
  }

  case DRM_NR_MODE_CREATE_DUMB: {
    struct drm_mode_create_dumb *c = a;
    if (c->bpp != 32 || !c->width || !c->height || c->width > 8192 || c->height > 8192)
      return -EINVAL;
    uint pitch = (c->width * 4 + 63) & ~63u;
    uint64 size = PGROUNDUP((uint64)pitch * c->height);
    int seg = memfd_kernel(size);
    if (seg < 0) return seg;
    int handle = new_buf(seg, c->width, c->height, pitch, size);
    if (handle < 0) { shm_detach(seg); return handle; }
    c->handle = (uint)handle;
    c->pitch = pitch;
    c->size = size;
    return 0;
  }
  case DRM_NR_MODE_MAP_DUMB: {
    struct drm_mode_map_dumb *m = a;
    if (!buf_of(m->handle)) return -ENOENT;
    // A fake offset that names the buffer: mmap of the device at it maps
    // that buffer (sys_mmap asks drm_mmap_segment).
    m->offset = (uint64)m->handle << 32;
    return 0;
  }
  case DRM_NR_MODE_DESTROY_DUMB:
  case DRM_NR_GEM_CLOSE: {
    uint handle = *(uint *)a;
    struct dbuf *b = buf_of(handle);
    if (!b) return -ENOENT;
    if (--b->hrefs > 0) return 0;
    if (D.cur_handle == handle) D.cur_handle = 0;
    b->destroyed = 1;
    buf_put(b);
    return 0;
  }
  case DRM_NR_MODE_ADDFB: {
    struct drm_mode_fb_cmd *c = a;
    if (c->bpp != 32 || (c->depth != 24 && c->depth != 32)) return -EINVAL;
    return add_fb(c->handle, c->width, c->height, c->pitch, 0,
                  c->depth == 32 ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888, &c->fb_id);
  }
  case DRM_NR_MODE_ADDFB2: {
    struct drm_mode_fb_cmd2 *c = a;
    if (c->flags) return -EINVAL;   // no modifiers, no interlace
    return add_fb(c->handles[0], c->width, c->height, c->pitches[0], c->offsets[0],
                  c->pixel_format, &c->fb_id);
  }
  case DRM_NR_MODE_RMFB:
  case DRM_NR_MODE_CLOSEFB:          // RMFB that leaves the plane as it is; here they agree
    return rm_fb(*(uint *)a);
  // What a framebuffer is made of, with a handle to its buffer that the caller
  // owns and closes (GEM_CLOSE). wlroots' legacy path finds the cursor's
  // buffer this way, and a failure here failed its whole page flip.
  case DRM_NR_MODE_GETFB: {
    struct drm_mode_fb_cmd *c = a;
    if (!fb_ok(c->fb_id)) return -ENOENT;
    struct dfb *f = &D.fb[c->fb_id - FB_ID0];
    struct dbuf *b = buf_of(f->handle);
    if (!b) return -ENOENT;
    b->hrefs++;
    c->width = f->width; c->height = f->height; c->pitch = f->pitch;
    c->bpp = 32; c->depth = f->format == DRM_FORMAT_ARGB8888 ? 32 : 24;
    c->handle = f->handle;
    return 0;
  }
  case DRM_NR_MODE_GETFB2: {
    struct drm_mode_fb_cmd2 *c = a;
    if (!fb_ok(c->fb_id)) return -ENOENT;
    struct dfb *f = &D.fb[c->fb_id - FB_ID0];
    struct dbuf *b = buf_of(f->handle);
    if (!b) return -ENOENT;
    b->hrefs++;
    memset(c->handles, 0, sizeof c->handles + sizeof c->pitches + sizeof c->offsets + sizeof c->modifier);
    c->width = f->width; c->height = f->height;
    c->pixel_format = f->format; c->flags = 0;
    c->handles[0] = f->handle; c->pitches[0] = f->pitch; c->offsets[0] = f->offset;
    return 0;
  }

  case DRM_NR_MODE_PAGE_FLIP: {
    struct drm_mode_crtc_page_flip *p = a;
    if (p->crtc_id != ID_CRTC) return -ENOENT;
    if (!fb_ok(p->fb_id)) return -ENOENT;
    if (p->flags & ~(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC)) return -EINVAL;
    if (!D.scanout_fb) return -EINVAL;     // the CRTC is off: SETCRTC first
    if ((p->flags & DRM_MODE_PAGE_FLIP_EVENT) && D.nq >= NEVENT) return -EBUSY;
    D.scanout_fb = p->fb_id;
    D.n_flips++;
    present(p->fb_id, 0, 0, w, h);
    if (p->flags & DRM_MODE_PAGE_FLIP_EVENT)
      queue_event(DRM_EVENT_FLIP_COMPLETE, p->user_data);
    return 0;
  }
  case DRM_NR_MODE_DIRTYFB: {
    struct drm_mode_fb_dirty_cmd *c = a;
    if (!fb_ok(c->fb_id)) return -ENOENT;
    D.n_dirty++;
    if (c->fb_id != D.scanout_fb) return 0;
    if (!c->num_clips || !c->clips_ptr) {
      present(c->fb_id, 0, 0, w, h);
      return 0;
    }
    for (uint i = 0; i < c->num_clips && i < 256; i++) {
      struct drm_clip_rect r;
      if (copy_from_user(&r, c->clips_ptr + i * sizeof(r), sizeof(r)) < 0) return -EFAULT;
      present(c->fb_id, r.x1, r.y1, r.x2, r.y2);
    }
    return 0;
  }
  case DRM_NR_WAIT_VBLANK: {
    // Request and reply share the struct; the reply is what goes back.
    struct drm_wait_vblank_request rq = *(struct drm_wait_vblank_request *)a;
    struct drm_wait_vblank_reply *r = a;
    if (rq.type & DRM_VBLANK_EVENT) {
      if (queue_event(DRM_EVENT_VBLANK, rq.signal) < 0) return -EBUSY;
      r->sequence = (uint)D.vblank_seq;
    } else {
      r->sequence = (uint)++D.vblank_seq;
    }
    uint64 us = now_us();
    r->tval_sec = (long)(us / 1000000);
    r->tval_usec = (long)(us % 1000000);
    return 0;
  }

  // PRIME: a buffer as a memfd and back. A dma-buf of system memory is a
  // shared memory object to whoever imports it, and memfds already pass
  // between processes with SCM_RIGHTS.
  case DRM_NR_PRIME_HANDLE_TO_FD: {
    struct drm_prime_handle *p = a;
    struct dbuf *b = buf_of(p->handle);
    if (!b) return -ENOENT;
    struct file *f = filealloc();
    if (!f) return -ENFILE;
    shm_ref(b->seg);
    f->type = FD_MEMFD;
    f->memfd_seg = b->seg;
    f->readable = f->writable = 1;
    int fd = fdalloc(f);
    if (fd < 0) { fileclose(f); return -EMFILE; }
    if (p->flags & 0x80000)                       // DRM_CLOEXEC is O_CLOEXEC
      myproc()->files->flags[fd] = FD_CLOEXEC;
    p->fd = fd;
    return 0;
  }
  case DRM_NR_PRIME_FD_TO_HANDLE: {
    struct drm_prime_handle *p = a;
    if (p->fd < 0 || p->fd >= NOFILE) return -EBADF;
    struct file *f = myproc()->files->ofile[p->fd];
    if (!f || f->type != FD_MEMFD) return -EINVAL;
    for (int i = 0; i < DRM_NBUF; i++)                // the same object, the same handle
      if (D.buf[i].used && !D.buf[i].destroyed && D.buf[i].seg == f->memfd_seg) {
        D.buf[i].hrefs++;
        p->handle = (uint)i + 1;
        return 0;
      }
    uint64 size = memfd_size(f->memfd_seg);
    shm_ref(f->memfd_seg);
    int handle = new_buf(f->memfd_seg, 0, 0, 0, PGROUNDUP(size));
    if (handle < 0) { shm_detach(f->memfd_seg); return handle; }
    p->handle = (uint)handle;
    return 0;
  }

  // A lease: a new file on the device, holding the objects listed. wlroots
  // asks for one with no objects at all, as a second descriptor for its buffer
  // allocator that is not the display master. With one context per device a
  // new open file is exactly that.
  case DRM_NR_MODE_CREATE_LEASE: {
    struct drm_mode_create_lease *l = a;
    struct file *of = D.cur, *nf;
    if (!of || of->type != FD_INODE || !of->ip) return -EINVAL;
    if (l->object_count) return -EINVAL;   // leasing a CRTC is not here yet
    if (!(nf = filealloc())) return -ENFILE;
    nf->type = FD_INODE;
    nf->ip = idup(of->ip);
    nf->readable = nf->writable = 1;
    nf->off = 0;
    int fd = fdalloc(nf);
    if (fd < 0) { fileclose(nf); return -EMFILE; }
    if (l->flags & 0x80000)                       // O_CLOEXEC
      myproc()->files->flags[fd] = FD_CLOEXEC;
    D.opens++;                                    // drmopen, under the lock we hold
    l->fd = (uint)fd;
    l->lessee_id = 1;
    return 0;
  }

  case DRM_NR_MODE_CURSOR: {
    struct drm_mode_cursor *c = a;
    if (c->crtc_id != ID_CRTC) return -ENOENT;
    return set_cursor(c->flags, c->x, c->y, c->width, c->height, c->handle, 0, 0, 0);
  }
  case DRM_NR_MODE_CURSOR2: {
    struct drm_mode_cursor2 *c = a;
    if (c->crtc_id != ID_CRTC) return -ENOENT;
    return set_cursor(c->flags, c->x, c->y, c->width, c->height, c->handle, c->hot_x, c->hot_y, 1);
  }
  case DRM_NR_MODE_GETGAMMA:
  case DRM_NR_MODE_SETGAMMA:
    // gamma_size is 0: a table of 0 entries is accepted, any other refused.
    return ((struct drm_mode_crtc_lut *)a)->gamma_size == 0 ? 0 : -EINVAL;
  case DRM_NR_MODE_ATOMIC:
  case DRM_NR_MODE_CREATEPROPBLOB:
  case DRM_NR_MODE_DESTROYPROPBLOB:
  case DRM_NR_MODE_GETPROPBLOB:
    return -EOPNOTSUPP;
  }
  return -ENOTTY;
}

// The ioctl as sys_ioctl hands it over: the request, and the user address.
// Linux's rule for sizes is followed: the argument is copied in for as many
// bytes as the request says, the handler sees a zero-extended struct, and the
// same number of bytes is copied back.
int
drm_ioctl(struct file *f, uint request, addr_t arg)
{
  uchar k[256];
  uint size = DRM_IOC_SIZE(request), dir = DRM_IOC_DIR(request);

  if (DRM_IOC_TYPE(request) != 'd')
    return -ENOTTY;
  if (gfx_scanout_retired())
    return -ENODEV;
  if (size > sizeof(k))
    return -EINVAL;
  d_init();
  memset(k, 0, sizeof(k));
  if ((dir & DRM_IOC_WRITE) && size && copy_from_user(k, arg, size) < 0)
    return -EFAULT;
  acquiresleep(&D.lock);
  D.cur = f;
  int r = do_ioctl(DRM_IOC_NR(request), k);
  D.cur = 0;
  releasesleep(&D.lock);
  if (r == 0 && (dir & DRM_IOC_READ) && size && copy_to_user(arg, k, size) < 0)
    return -EFAULT;
  return r;
}

// mmap at a MAP_DUMB offset: which segment, and where in it.
int
drm_mmap_segment(uint64 offset, uint64 *inner)
{
  if (gfx_scanout_retired())
    return -ENODEV;
  d_init();
  acquiresleep(&D.lock);
  struct dbuf *b = buf_of((uint)(offset >> 32));
  int seg = b ? b->seg : -EINVAL;
  releasesleep(&D.lock);
  *inner = offset & 0xffffffffULL;
  if (seg >= 0)
    D.drew = 1;
  return seg;
}

// --- the file ---------------------------------------------------------------------

// read(): whole events, as many as fit, once they are due.
int
drmread(struct inode *ip, uint64 off, char *dst, int n)
{
  (void)ip; (void)off;
  int done = 0;
  d_init();
  acquiresleep(&D.lock);
  while (event_ready() && done + (int)sizeof(struct drm_event_vblank) <= n) {
    struct drm_event_vblank e = D.q[0].ev;
    uint64 us = now_us();
    e.tv_sec = (uint)(us / 1000000);
    e.tv_usec = (uint)(us % 1000000);
    memmove(dst + done, &e, sizeof(e));
    done += sizeof(e);
    D.n_events_read++;
    for (int i = 1; i < D.nq; i++) D.q[i - 1] = D.q[i];
    D.nq--;
  }
  releasesleep(&D.lock);
  return done ? done : -EAGAIN;
}

int drmwrite(struct inode *ip, uint64 off, char *src, int n) { (void)ip; (void)off; (void)src; (void)n; return -EINVAL; }

int
drmready(struct inode *ip)
{
  (void)ip;
  d_init();
  return event_ready();
}

void
drmopen(struct inode *ip)
{
  (void)ip;
  d_init();
  acquiresleep(&D.lock);
  D.opens++;
  releasesleep(&D.lock);
}

// The last descriptor on the device has gone: everything it made goes, and
// the screen goes back to the text console, as /dev/fb0's close does.
void
drmclose(struct inode *ip)
{
  (void)ip;
  d_init();
  acquiresleep(&D.lock);
  if (--D.opens > 0) {
    releasesleep(&D.lock);
    return;
  }
  D.opens = 0;
  for (int i = 0; i < NFB; i++) D.fb[i].used = 0;
  for (int i = 0; i < DRM_NBUF; i++)
    if (D.buf[i].used) {
      shm_detach(D.buf[i].seg);
      memset(&D.buf[i], 0, sizeof(D.buf[i]));
    }
  D.scanout_fb = 0;
  D.nq = 0;
  D.cur_handle = 0;
  int drew = D.drew;
  D.drew = 0;
  if (D.n_present)
    klog("drm: card0 closed: %d flips, %d events read, %d dirtyfb, %d presents\n",
         (int)D.n_flips, (int)D.n_events_read, (int)D.n_dirty, (int)D.n_present);
  D.n_flips = D.n_events_read = D.n_dirty = D.n_cursor = D.n_present = 0;
  struct vt *took = D.took_vt;
  D.took_vt = 0;
  releasesleep(&D.lock);

  // The terminal we put in graphics mode goes back to text, which repaints it.
  if (took && took->kdmode == KD_GRAPHICS) {
    vt_set_kdmode(took, KD_TEXT);
    return;
  }
  if (drew) {
    gfx_screen_reset();
    struct vt *v = vt_current();
    if (v && v->kdmode == KD_TEXT) {
      vt_repaint(v);
      gfx_flush();
    }
  }
}

// Back from sleep: the screen was blanked, so the frame on the CRTC goes back
// up (kernel/core/power.c). A compositor does not know it has to redraw.
void
drm_resume(void)
{
  int w, h;
  d_init();
  acquiresleep(&D.lock);
  if (D.scanout_fb && screen(&w, &h) == 0)
    present(D.scanout_fb, 0, 0, w, h);
  releasesleep(&D.lock);
}
