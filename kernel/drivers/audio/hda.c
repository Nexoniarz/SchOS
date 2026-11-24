// SPDX-License-Identifier: GPL-2.0-or-later
//
// Intel High Definition Audio -- what every PC of the last twenty years has,
// on Intel, AMD and NVIDIA chipsets alike, and what QEMU's -device intel-hda is
// (docs/architecture/audio.md). The second struct audio_ops after AC'97; the
// engine above it is unchanged.
//
// Two halves, and they are different kinds of work:
//
//  * The controller. Memory-mapped registers, a command ring to the codecs
//    (CORB) and a response ring back (RIRB), and stream descriptors that play a
//    buffer descriptor list. Standard across vendors; this is the easy half.
//
//  * The codec. A graph of widgets -- converters, mixers, selectors and pin
//    complexes -- that differs on every board. To make a sound, find a path
//    from a converter (DAC) to an output pin that something is plugged into
//    or that is a built-in speaker, select each connection along it, unmute
//    every amplifier on it, and power it up. That is what probe_codec() does,
//    for every such pin it finds, all on one stream.
//
// The stream plays a ring of RING_PAGES pages, cyclically and for ever: unlike
// AC'97's, an HDA stream does not stop at the last valid entry. So the driver
// keeps two positions -- where the writer is, and where the hardware has read
// to (LPIB) -- and zeroes everything the hardware has passed. A ring that runs
// dry then loops silence, never the last buffer.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/x86.h"
#include "core/spinlock.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "arch/vmap.h"
#include "dev/pci.h"
#include "dev/device.h"
#include "dev/audio.h"
#include "core/dma.h"
#include "core/irq.h"

void *ioremap(uint64 pa, uint64 size);
void  microdelay(int us);

// --- controller registers ------------------------------------------------------

#define GCAP        0x00    // 16: streams: OSS 15:12, ISS 11:8, BSS 7:3
#define GCTL        0x08    // 32: bit 0 CRST (out of reset)
#define STATESTS    0x0E    // 16: which codec addresses answered
#define INTCTL      0x20    // 32: GIE 31, CIE 30, a bit per stream
#define INTSTS      0x24
#define CORBLBASE   0x40
#define CORBUBASE   0x44
#define CORBWP      0x48    // 16
#define CORBRP      0x4A    // 16, bit 15 resets it
#define CORBCTL     0x4C    // 8,  bit 1 runs the DMA
#define CORBSIZE    0x4E    // 8,  1:0 size, 7:4 sizes supported
#define RIRBLBASE   0x50
#define RIRBUBASE   0x54
#define RIRBWP      0x58    // 16, bit 15 resets it
#define RINTCNT     0x5A    // 16
#define RIRBCTL     0x5C    // 8,  bit 1 runs the DMA
#define RIRBSTS     0x5D
#define RIRBSIZE    0x5E
#define IC          0x60    // the immediate command interface, the fallback
#define IR          0x64
#define ICS         0x68    // 16: bit 0 busy, bit 1 response valid

// A stream descriptor, at 0x80 + 0x20 * index.
#define SD_CTL      0x00    // 24: SRST 0, RUN 1, IOCE 2; stream tag 23:20
#define SD_STS      0x03    // 8:  BCIS 2, FIFOE 3, DESE 4 -- write 1 to clear
#define SD_LPIB     0x04    // 32: bytes played into the cyclic buffer
#define SD_CBL      0x08    // 32: the cyclic buffer's length
#define SD_LVI      0x0C    // 16: last valid BDL entry
#define SD_FMT      0x12    // 16: the format, as the converter has it
#define SD_BDPL     0x18
#define SD_BDPU     0x1C

#define SD_RUN      0x02
#define SD_IOCE     0x04
#define STREAM_TAG  1

// --- codec verbs -----------------------------------------------------------------

#define V_GET_PARAM     0xF00
#define V_GET_CONN      0xF02
#define V_SET_SELECT    0x701
#define V_SET_POWER     0x705
#define V_SET_STREAM    0x706
#define V_SET_PINCTL    0x707
#define V_SET_EAPD      0x70C
#define V_GET_CONFIG    0xF1C
#define V4_SET_FORMAT   0x2     // 4-bit verbs carry 16 bits of payload
#define V4_SET_AMP      0x3

#define P_NODES         0x04    // start << 16 | count
#define P_FG_TYPE       0x05
#define P_WIDGET_CAPS   0x09
#define P_PCM           0x0A
#define P_PIN_CAPS      0x0C
#define P_IN_AMP        0x0D
#define P_CONN_LEN      0x0E
#define P_OUT_AMP       0x12

#define W_OUTPUT        0x0     // a DAC
#define W_MIXER         0x2
#define W_SELECTOR      0x3
#define W_PIN           0x4

#define RING_PAGES        32
#define BUF_BYTES   4096
#define RING        (RING_PAGES * BUF_BYTES)

struct bdl_entry {
  uint64 addr;
  uint32 len;
  uint32 ioc;
};

struct hda {
  volatile uint8 *mmio;
  struct pci_dev *pdev;
  int    sd;                    // the output stream descriptor's offset
  uint32 *corb;
  uint64 *rirb;
  int    corb_n, rirb_n, rirb_rp;
  int    immediate;             // CORB/RIRB would not run: commands one at a time
  int    codec;                 // the codec address in use
  int    nouts;                 // pins being driven
  int    dacs[8];               // converters set to the stream
  int    ndacs;
  uint16 fmt;                   // the stream format register's value

  struct bdl_entry *bdl;
  uint8  *buf;                  // RING bytes, RING_PAGES pages, DMA memory
  uint64 bdl_phys, buf_phys;

  uint32 wpos;                  // where the next byte goes, in the ring
  uint32 cpos;                  // zeroed up to here: everything played is silence
  uint32 hpos;                  // the hardware's position when last looked at
  uint64 written, played;       // totals, so "drained" means something
  int    running;
  struct spinlock lock;
};

static struct hda hdadev;

static struct hda *
of(struct device *d)
{
  (void)d;
  return hdadev.mmio ? &hdadev : 0;
}

static inline uint8  r8(struct hda *h, int o)  { return *(volatile uint8 *)(h->mmio + o); }
static inline uint16 r16(struct hda *h, int o) { return *(volatile uint16 *)(h->mmio + o); }
static inline uint32 r32(struct hda *h, int o) { return *(volatile uint32 *)(h->mmio + o); }
static inline void w8(struct hda *h, int o, uint8 v)   { *(volatile uint8 *)(h->mmio + o) = v; }
static inline void w16(struct hda *h, int o, uint16 v) { *(volatile uint16 *)(h->mmio + o) = v; }
static inline void w32(struct hda *h, int o, uint32 v) { *(volatile uint32 *)(h->mmio + o) = v; }

// Spin until (reg & mask) == want, up to `us` microseconds. 0 on success.
static int
wait16(struct hda *h, int reg, uint16 mask, uint16 want, int us)
{
  for (int t = 0; t < us; t += 10) {
    if ((r16(h, reg) & mask) == want)
      return 0;
    microdelay(10);
  }
  return -1;
}

static int
wait32(struct hda *h, int reg, uint32 mask, uint32 want, int us)
{
  for (int t = 0; t < us; t += 10) {
    if ((r32(h, reg) & mask) == want)
      return 0;
    microdelay(10);
  }
  return -1;
}

// --- talking to the codec ------------------------------------------------------------

static int
ring_entries(uint8 sizereg, int *code)
{
  // The largest ring the controller offers: bits 7:4 say which it can do.
  if (sizereg & 0x40) { *code = 2; return 256; }
  if (sizereg & 0x20) { *code = 1; return 16; }
  *code = 0;
  return 2;
}

static int
rings_start(struct hda *h)
{
  int code;

  w8(h, CORBCTL, 0);
  w8(h, RIRBCTL, 0);
  wait16(h, CORBCTL, 0x02, 0, 1000);

  uint64 corb = dma_phys(h->corb), rirb = dma_phys(h->rirb);
  w32(h, CORBLBASE, (uint32)corb);
  w32(h, CORBUBASE, (uint32)(corb >> 32));
  w32(h, RIRBLBASE, (uint32)rirb);
  w32(h, RIRBUBASE, (uint32)(rirb >> 32));

  h->corb_n = ring_entries(r8(h, CORBSIZE), &code);
  w8(h, CORBSIZE, (r8(h, CORBSIZE) & ~3) | code);
  h->rirb_n = ring_entries(r8(h, RIRBSIZE), &code);
  w8(h, RIRBSIZE, (r8(h, RIRBSIZE) & ~3) | code);

  // The read pointer resets by writing bit 15, waiting for it to read back
  // set, and clearing it. Some controllers never show it set; carrying on
  // after the wait is what Linux does too.
  w16(h, CORBRP, 0x8000);
  wait16(h, CORBRP, 0x8000, 0x8000, 1000);
  w16(h, CORBRP, 0);
  wait16(h, CORBRP, 0x8000, 0, 1000);
  w16(h, CORBWP, 0);

  w16(h, RIRBWP, 0x8000);
  w16(h, RINTCNT, 0xFF);
  h->rirb_rp = 0;

  w8(h, CORBCTL, 0x02);
  w8(h, RIRBCTL, 0x02);
  return wait16(h, CORBCTL, 0x02, 0x02, 1000);
}

// One verb, one answer. Through the rings; through the immediate interface
// when those do not run, which some controllers need and every one offers.
static int
cmd(struct hda *h, int nid, uint32 verb, uint32 payload, uint32 *resp)
{
  uint32 c = (uint32)h->codec << 28 | (uint32)nid << 20;
  c |= verb < 0x10 ? (verb << 16 | (payload & 0xFFFF)) : (verb << 8 | (payload & 0xFF));

  if (h->immediate) {
    if (wait16(h, ICS, 0x1, 0, 1000) < 0)
      return -1;
    w32(h, IC, c);
    w16(h, ICS, 0x2);                   // clear "response valid" (write 1)
    w16(h, ICS, 0x1);                   // and send
    if (wait16(h, ICS, 0x3, 0x2, 10000) < 0)
      return -1;
    if (resp)
      *resp = r32(h, IR);
    return 0;
  }

  // Acknowledge earlier responses first. A controller stops writing the
  // response ring once RINTCNT answers are unacknowledged (QEMU's does, after
  // one): the second command of a probe then never got its answer.
  w8(h, RIRBSTS, 0x05);
  int wp = (r16(h, CORBWP) + 1) % h->corb_n;
  h->corb[wp] = c;
  w16(h, CORBWP, wp);
  for (int t = 0; t < 20000; t += 10) {
    int rp = r16(h, RIRBWP) & 0xFF;
    while (h->rirb_rp != rp) {
      h->rirb_rp = (h->rirb_rp + 1) % h->rirb_n;
      uint64 e = h->rirb[h->rirb_rp];
      if ((e >> 32) & 0x10)
        continue;                       // unsolicited: a jack, not our answer
      if (resp)
        *resp = (uint32)e;
      return 0;
    }
    microdelay(10);
  }
  return -1;
}

static uint32
param(struct hda *h, int nid, int p)
{
  uint32 r = 0;
  cmd(h, nid, V_GET_PARAM, p, &r);
  return r;
}

// A widget's inputs, in order. Short form only -- the long form (16-bit
// entries) is for codecs with more than 127 widgets, which none has.
static int
connections(struct hda *h, int nid, int *out, int max)
{
  uint32 len = param(h, nid, P_CONN_LEN);
  int n = len & 0x7F, got = 0, prev = 0;

  if (len & 0x80)
    return 0;
  for (int i = 0; i < n && got < max; i += 4) {
    uint32 r = 0;
    cmd(h, nid, V_GET_CONN, i, &r);
    for (int k = 0; k < 4 && i + k < n && got < max; k++) {
      int e = (r >> (8 * k)) & 0xFF;
      if ((e & 0x80) && prev) {         // a range: everything from prev to this
        for (int x = prev + 1; x <= (e & 0x7F) && got < max; x++)
          out[got++] = x;
      } else
        out[got++] = e & 0x7F;
      prev = e & 0x7F;
    }
  }
  return got;
}

// An amplifier unmuted, at 0 dB where the codec says where that is.
static void
unmute(struct hda *h, int afg, int nid, int out, int index)
{
  uint32 caps = param(h, nid, P_WIDGET_CAPS);
  int present = out ? (caps & 0x4) : (caps & 0x2);
  if (!present)
    return;
  uint32 amp = param(h, (caps & 0x8) ? nid : afg, out ? P_OUT_AMP : P_IN_AMP);
  uint32 gain = amp & 0x7F;             // the offset: the step that is 0 dB
  uint32 v = (out ? 0x8000 : 0x4000) | 0x3000 | (uint32)(index & 0xF) << 8 | gain;
  cmd(h, nid, V4_SET_AMP, v, 0);
}

static int
widget_type(struct hda *h, int nid)
{
  return (param(h, nid, P_WIDGET_CAPS) >> 20) & 0xF;
}

// A path from `nid` back to a converter: depth-first through its connections,
// selecting and unmuting what it uses on the way back up. The converter found
// is set to the stream.
static int
route(struct hda *h, int afg, int nid, int depth)
{
  int type = widget_type(h, nid);

  cmd(h, nid, V_SET_POWER, 0, 0);
  if (type == W_OUTPUT) {
    cmd(h, nid, V_SET_STREAM, STREAM_TAG << 4, 0);
    cmd(h, nid, V4_SET_FORMAT, h->fmt, 0);
    unmute(h, afg, nid, 1, 0);
    for (int i = 0; i < h->ndacs; i++)
      if (h->dacs[i] == nid)
        return 1;
    if (h->ndacs < 8)
      h->dacs[h->ndacs++] = nid;
    return 1;
  }
  if (depth > 6 || (type != W_PIN && type != W_MIXER && type != W_SELECTOR))
    return 0;

  int conn[32], n = connections(h, nid, conn, 32);
  for (int i = 0; i < n; i++) {
    if (!route(h, afg, conn[i], depth + 1))
      continue;
    if (type == W_MIXER)
      unmute(h, afg, nid, 0, i);       // a mixer adds inputs: this one, audible
    else if (n > 1)
      cmd(h, nid, V_SET_SELECT, i, 0); // a selector or pin takes one
    unmute(h, afg, nid, 1, 0);
    if (type != W_MIXER)
      return 1;
    // A mixer keeps going: every input that reaches a converter is unmuted,
    // and it does no harm to hear the same stream twice.
    for (int j = i + 1; j < n; j++)
      if (route(h, afg, conn[j], depth + 1))
        unmute(h, afg, nid, 0, j);
    return 1;
  }
  return 0;
}

// The default configuration's "device": what the pin is for, as the board
// maker wired it. 0 line out, 1 speaker, 2 headphone.
static int
pin_is_output(struct hda *h, int nid)
{
  if (!(param(h, nid, P_PIN_CAPS) & 0x10))
    return 0;                           // cannot drive anything
  uint32 cfg = 0;
  cmd(h, nid, V_GET_CONFIG, 0, &cfg);
  if (((cfg >> 30) & 3) == 1)
    return 0;                           // "no physical connection"
  int dev = (cfg >> 20) & 0xF;
  return dev == 0 || dev == 1 || dev == 2;
}

static int
probe_codec(struct hda *h)
{
  uint32 r = param(h, 0, P_NODES);
  int fg = (r >> 16) & 0xFF, nfg = r & 0xFF;

  for (int f = fg; f < fg + nfg; f++) {
    if ((param(h, f, P_FG_TYPE) & 0xFF) != 0x01)
      continue;                         // not the audio function group
    cmd(h, f, V_SET_POWER, 0, 0);
    microdelay(1000);
    uint32 w = param(h, f, P_NODES);
    int first = (w >> 16) & 0xFF, count = w & 0xFF;
    for (int nid = first; nid < first + count; nid++) {
      if (widget_type(h, nid) != W_PIN || !pin_is_output(h, nid))
        continue;
      if (!route(h, f, nid, 0))
        continue;
      uint32 cfg = 0;
      cmd(h, nid, V_GET_CONFIG, 0, &cfg);
      int hp = ((cfg >> 20) & 0xF) == 2;
      cmd(h, nid, V_SET_PINCTL, 0x40 | (hp ? 0x80 : 0), 0);    // out, and HP amp
      if (param(h, nid, P_PIN_CAPS) & 0x10000)
        cmd(h, nid, V_SET_EAPD, 0x02, 0);                      // the external amp on
      h->nouts++;
    }
    return h->nouts;
  }
  return 0;
}

// --- the stream ------------------------------------------------------------------

static void
stream_reset(struct hda *h)
{
  w8(h, h->sd + SD_CTL, 0);
  w8(h, h->sd + SD_CTL, 0x01);
  for (int t = 0; t < 1000 && !(r8(h, h->sd + SD_CTL) & 1); t++)
    microdelay(10);
  w8(h, h->sd + SD_CTL, 0);
  for (int t = 0; t < 1000 && (r8(h, h->sd + SD_CTL) & 1); t++)
    microdelay(10);

  w32(h, h->sd + SD_BDPL, (uint32)h->bdl_phys);
  w32(h, h->sd + SD_BDPU, (uint32)(h->bdl_phys >> 32));
  w32(h, h->sd + SD_CBL, RING);
  w16(h, h->sd + SD_LVI, RING_PAGES - 1);
  w16(h, h->sd + SD_FMT, h->fmt);
  w8(h, h->sd + SD_CTL + 2, STREAM_TAG << 4);
  w8(h, h->sd + SD_STS, 0x1C);

  memset(h->buf, 0, RING);
  h->wpos = h->cpos = h->hpos = 0;
  h->written = h->played = 0;
}

// Where the hardware is, and everything it has passed made silent. Called from
// every op and the interrupt: whichever looks first does the work, and none of
// them is needed for the audio to keep playing.
static void
catch_up(struct hda *h)
{
  if (!h->running)
    return;
  uint32 lpib = r32(h, h->sd + SD_LPIB) % RING;
  uint32 moved = (lpib + RING - h->hpos) % RING;
  h->hpos = lpib;
  h->played += moved;
  if (h->played > h->written) {
    // It ran dry and has been playing silence: the writer starts again just
    // ahead of it rather than behind, where nothing would be heard.
    h->played = h->written;
    h->wpos = ((lpib + 512) % RING) & ~3u;
  }
  // Zero what has been played, so a lap the writer has not refilled is silent.
  // Nothing behind the reader is waiting to be heard: the writer stays a page
  // short of a whole ring, so the queued bytes and the played ones never meet.
  while (h->cpos != lpib) {
    uint32 end = h->cpos < lpib ? lpib : RING;
    memset(h->buf + h->cpos, 0, end - h->cpos);
    h->cpos = end % RING;
  }
}

static int
hda_configure(struct device *d, struct audio_format *f)
{
  struct hda *h = of(d);
  if (!h)
    return -1;
  f->channels = 2;
  f->bits = AUDIO_FMT_S16LE;
  // 48 kHz, or 44.1 when the converters can: the base rate bit is all it
  // takes. Anything else is 48 and the caller resamples.
  uint32 pcm = h->ndacs ? param(h, h->dacs[0], P_PCM) : 0;
  if (f->rate == 44100 && (pcm & (1 << 5)))
    h->fmt = 0x4011;                    // base 44.1, 16-bit, two channels
  else {
    f->rate = 48000;
    h->fmt = 0x0011;
  }
  acquire(&h->lock);
  for (int i = 0; i < h->ndacs; i++)
    cmd(h, h->dacs[i], V4_SET_FORMAT, h->fmt, 0);
  if (!h->running)
    w16(h, h->sd + SD_FMT, h->fmt);
  release(&h->lock);
  return 0;
}

static int
hda_space(struct device *d)
{
  struct hda *h = of(d);
  if (!h)
    return 0;
  acquire(&h->lock);
  catch_up(h);
  // One page short of full, so the writer never laps the reader.
  int queued = (int)(h->written - h->played);
  int n = RING - BUF_BYTES - queued;
  release(&h->lock);
  return n > 0 ? n : 0;
}

static int
hda_queue(struct device *d, const void *pcm, int bytes)
{
  struct hda *h = of(d);
  if (!h)
    return -1;
  acquire(&h->lock);
  catch_up(h);
  int room = RING - BUF_BYTES - (int)(h->written - h->played);
  int take = bytes < room ? bytes : room;
  take &= ~3;                           // whole frames
  const uint8 *src = pcm;
  for (int done = 0; done < take; ) {
    int run = RING - (int)h->wpos;
    if (run > take - done)
      run = take - done;
    memmove(h->buf + h->wpos, src + done, run);
    h->wpos = (h->wpos + run) % RING;
    done += run;
  }
  h->written += take > 0 ? take : 0;
  release(&h->lock);
  return take > 0 ? take : 0;
}

static void
hda_start(struct device *d)
{
  struct hda *h = of(d);
  if (!h)
    return;
  acquire(&h->lock);
  if (!h->running) {
    w32(h, INTCTL, r32(h, INTCTL) | 0x80000000u | (1u << (h->sd - 0x80) / 0x20));
    w8(h, h->sd + SD_CTL, SD_RUN | SD_IOCE);
    h->running = 1;
  }
  release(&h->lock);
}

static void
hda_stop(struct device *d)
{
  struct hda *h = of(d);
  if (!h)
    return;
  acquire(&h->lock);
  h->running = 0;
  stream_reset(h);
  release(&h->lock);
}

static int
hda_pending(struct device *d)
{
  struct hda *h = of(d);
  if (!h)
    return 0;
  acquire(&h->lock);
  catch_up(h);
  int n = h->running ? (int)(h->written - h->played) : 0;
  release(&h->lock);
  return n;
}

static const struct audio_ops hda_ops = {
  .configure = hda_configure,
  .space     = hda_space,
  .queue     = hda_queue,
  .start     = hda_start,
  .stop      = hda_stop,
  .pending   = hda_pending,
};

static void
hda_intr(void *arg)
{
  struct hda *h = arg;
  if (!h || !h->mmio)
    return;
  uint8 st = r8(h, h->sd + SD_STS);
  if (st & 0x1C)
    w8(h, h->sd + SD_STS, st & 0x1C);   // acknowledged, or it fires for ever
  w8(h, RIRBSTS, r8(h, RIRBSTS));
  acquire(&h->lock);
  catch_up(h);
  release(&h->lock);
}

// --- bring-up: at probe, and again after a resume ---------------------------------

// Out of reset, and give the codecs the time the specification asks for to
// announce themselves (521 us; a millisecond).
static int
controller_reset(struct hda *h)
{
  w32(h, GCTL, r32(h, GCTL) & ~1u);
  wait32(h, GCTL, 1, 0, 100000);
  microdelay(100);
  w32(h, GCTL, r32(h, GCTL) | 1);
  if (wait32(h, GCTL, 1, 1, 100000) < 0)
    return -1;
  microdelay(1000);
  return 0;
}

// The rings, and the first codec that has an output we can reach -- or, when
// `only` is not -1, that codec. A machine with HDMI audio has a second codec
// on the same link that drives nothing by itself.
static int
codec_bringup(struct hda *h, uint16 codecs, int only)
{
  h->immediate = rings_start(h) < 0;
  h->nouts = h->ndacs = 0;
  for (int a = 0; a < 15; a++) {
    if (!(codecs & (1 << a)) || (only >= 0 && a != only))
      continue;
    h->codec = a;
    uint32 probe = 0;
    if (cmd(h, 0, V_GET_PARAM, P_NODES, &probe) < 0 && !h->immediate) {
      h->immediate = 1;                 // the rings answered nothing: try the other way
      if (cmd(h, 0, V_GET_PARAM, P_NODES, &probe) < 0)
        continue;
    }
    if (probe_codec(h) > 0)
      return 0;
  }
  return -1;
}

// After hibernation the controller and the codec start from their power-on
// state, as after a reset: everything probe set is set again -- the rings,
// the codec's paths, pins, amplifiers and format -- and the stream comes back
// running if it was. What was queued is gone; the ring restarts silent, as a
// program writing to it carries on.
static int
hda_resume(struct pci_dev *d)
{
  struct hda *h = &hdadev;
  if (!h->mmio || h->pdev != d)
    return 0;
  pci_enable(d, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
  if (controller_reset(h) < 0)
    return -1;
  uint16 codecs = r16(h, STATESTS);
  if (!(codecs & (1 << h->codec)) || codec_bringup(h, codecs, h->codec) < 0)
    return -1;
  int was = h->running;
  h->running = 0;
  stream_reset(h);
  if (was) {
    w32(h, INTCTL, r32(h, INTCTL) | 0x80000000u | (1u << (h->sd - 0x80) / 0x20));
    w8(h, h->sd + SD_CTL, SD_RUN | SD_IOCE);
    h->running = 1;
  }
  kinfo("hda: resumed, codec %d, %d output%s\n", h->codec, h->nouts, h->nouts == 1 ? "" : "s");
  return 0;
}

// --- probe -------------------------------------------------------------------------

static int
hda_probe(struct pci_dev *d)
{
  struct hda *h = &hdadev;

  if (h->mmio)
    return -1;                          // one is enough, as with AC'97
  if (d->bar[0].is_io || !d->bar[0].base) {
    cprintf("hda: expected a memory BAR; not driving this device\n");
    return -1;
  }
  initlock(&h->lock, "hda");
  pci_enable(d, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
  h->mmio = ioremap(d->bar[0].base, d->bar[0].size ? d->bar[0].size : 0x4000);
  h->pdev = d;

  if (controller_reset(h) < 0) {
    cprintf("hda: the controller did not come out of reset\n");
    h->mmio = 0;
    return -1;
  }

  uint16 codecs = r16(h, STATESTS);
  uint16 gcap = r16(h, GCAP);
  int iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF;
  if (!codecs || !oss) {
    cprintf("hda: %s; nothing to play through\n", !codecs ? "no codec answered" : "no output stream");
    h->mmio = 0;
    return -1;
  }
  h->sd = 0x80 + 0x20 * iss;            // the first output stream

  h->corb = dma_alloc(4096, 4096);
  h->rirb = dma_alloc(4096, 4096);
  h->bdl  = dma_alloc(RING_PAGES * sizeof(struct bdl_entry), 4096);
  h->buf  = dma_alloc(RING, 4096);
  if (!h->corb || !h->rirb || !h->bdl || !h->buf) {
    cprintf("hda: no DMA memory for a %d KB ring\n", RING / 1024);
    h->mmio = 0;
    return -1;
  }
  memset(h->corb, 0, 4096);
  memset(h->rirb, 0, 4096);
  h->bdl_phys = dma_phys(h->bdl);
  h->buf_phys = dma_phys(h->buf);
  for (int i = 0; i < RING_PAGES; i++) {
    h->bdl[i].addr = h->buf_phys + (uint64)i * BUF_BYTES;
    h->bdl[i].len  = BUF_BYTES;
    h->bdl[i].ioc  = 1;                 // an interrupt each page: catch_up runs
  }
  h->fmt = 0x0011;                      // 48 kHz, 16-bit, stereo

  codec_bringup(h, codecs, -1);
  if (!h->nouts) {
    cprintf("hda: no output path on codecs %x\n", codecs);
    h->mmio = 0;
    return -1;
  }

  stream_reset(h);
  if (d->irq != 0xFF && d->irq < 24)
    irq_register(d->irq, hda_intr, h, "hda", d->irq_mode);

  uint32 vendor = param(h, 0, 0x00);
  kinfo("hda: codec %d (%x:%x), %d output%s through %d converter%s, %s, %d KB ring, irq %d\n",
        h->codec, vendor >> 16, vendor & 0xFFFF, h->nouts, h->nouts == 1 ? "" : "s",
        h->ndacs, h->ndacs == 1 ? "" : "s", h->immediate ? "immediate commands" : "CORB/RIRB",
        RING / 1024, d->irq);
  return 0;
}

static const struct pci_match hda_match[] = {
  { PCI_ANY, PCI_ANY, 0x04, 0x03 },     // multimedia, "HD audio": every vendor's
  { 0, 0, 0, 0 },
};

const struct pci_driver hda_driver = {
  .name    = "hda",
  .devname = "audio",
  .match   = hda_match,
  .ops     = &hda_ops,
  .probe   = hda_probe,
  .resume  = hda_resume,
};
