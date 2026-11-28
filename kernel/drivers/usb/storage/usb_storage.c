// USB mass storage: bulk-only transport, SCSI transparent command set.
//
// Almost every USB stick, external drive and card reader is this, and the
// name is a fair description of the whole protocol: there are exactly two
// bulk endpoints and everything happens by sending three things over them.
//
//   command   a 31-byte wrapper (CBW) carrying a SCSI command block, OUT
//   data      the payload, IN or OUT, if the command has one
//   status    a 13-byte wrapper (CSW) saying whether it worked, IN
//
// That is the entire transport. The interesting content is SCSI, which is
// what the wrapper carries and what the device actually speaks -- so a USB
// stick is a SCSI disk that happens to be reached over USB, and the commands
// below (INQUIRY, READ CAPACITY, READ(10), WRITE(10)) are the same ones a
// SCSI drive answered in 1990.
//
// What real devices add to that, and what this driver copes with:
//
//   - Several logical units on one device (GET MAX LUN). A card reader has
//     one per slot; a U3 stick has its CD-ROM on LUN 0 and the disk itself on
//     LUN 1. Each LUN with a medium in it is a disk of its own.
//   - Sectors that are not 512 bytes: 2048 on a CD-ROM LUN, 4096 on some
//     drives. Anything from 512 to 4096 that divides the 4 KB block works.
//   - More than 2^32 sectors (2 TB at 512 bytes): READ CAPACITY(16) and
//     READ/WRITE(16).
//   - UFI and SFF-8070i (floppy drives, some old card readers), which speak
//     the same commands but want 12-byte command blocks.
//   - Sticks that take seconds to become ready, and say "unit attention" on
//     their first command after a reset.

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/spinlock.h"
#include "core/sleeplock.h"
#include "fs/fs.h"
#include "fs/buf.h"
#include "core/dma.h"
#include "dev/usb.h"
#include "fs/blkdev.h"
#include "uapi/errno.h"

#define CBW_SIGNATURE  0x43425355       // "USBC"
#define CSW_SIGNATURE  0x53425355       // "USBS"
#define BOT_RESET      0xff
#define BOT_GET_MAX_LUN 0xfe
#define BOT_SCSI_ERROR -2

struct cbw {
  uint32 signature;
  uint32 tag;
  uint32 data_len;
  uint8  flags;                         // 0x80 = device-to-host
  uint8  lun;
  uint8  cb_len;                        // 1..16
  uint8  cb[16];
} __attribute__((packed));

struct csw {
  uint32 signature;
  uint32 tag;
  uint32 residue;
  uint8  status;                        // 0 = passed, 1 = failed, 2 = phase error
} __attribute__((packed));

// SCSI opcodes
#define SCSI_TEST_UNIT_READY  0x00
#define SCSI_REQUEST_SENSE    0x03
#define SCSI_INQUIRY          0x12
#define SCSI_READ_CAPACITY10  0x25
#define SCSI_READ10           0x28
#define SCSI_WRITE10          0x2A
#define SCSI_READ16           0x88
#define SCSI_WRITE16          0x8A
#define SCSI_SERVICE_ACTION_IN 0x9E     // with READ CAPACITY(16) as its action
#define SCSI_SAI_READ_CAP16   0x10
// SYNCHRONIZE CACHE(10): commit the device's write cache to the medium. The
// SCSI spelling of ATA's FLUSH CACHE, and needed for the same reason -- see
// ideflush() and the barrier in schfs_vol_commit.
#define SCSI_SYNC_CACHE10     0x35

// Sense keys
#define SENSE_NOT_READY       0x2
#define SENSE_UNIT_ATTENTION  0x6
#define ASC_NO_MEDIUM         0x3a
#define ASC_MEDIUM_CHANGED    0x28

// Bytes moved per command at most. Every transfer bounces through a buffer of
// this size (the buffer cache's memory is not DMA memory), and 64 KB a command
// instead of 4 KB is the difference between a stick copying at a few hundred
// KB/s and at what it can actually do. 64 KB aligned, so that the one buffer
// never crosses the 64 KB boundary an xHCI TRB may not cross.
#define XFER_BYTES  BLKDEV_MAXXFER

// One per USB device: the transport, which every LUN on it shares.
struct ums_host {
  struct usb_dev *dev;
  int      gone;                        // unplugged; fail everything
  int      transport_failed;
  int      subclass;
  int      luns;                        // LUNs registered from it
  int      maxlun;
  uint16   lun_unit;                    // LUNs that answered INQUIRY
  uint16   lun_rmb;                     // ...with removable media
  uint32   tag;
  void    *xfer;                        // DMA bounce buffer, XFER_BYTES
  struct cbw *cbw;                      // allocated once, not per command
  struct csw *csw;
  struct sleeplock lock;                // one command at a time, for every LUN
};

// One per LUN with a medium: a disk.
struct ums {
  struct ums_host *h;
  int      lun;
  int      present;
  uint64   nsectors;
  uint32   sector_size;
  int      use16;                       // needs READ/WRITE(16)
  char     name[8];                     // usb0, usb1, ...
  int      blkdev;                      // its number in the registry, or -1
};

#define NHOST 4
#define NUMS  8
static struct ums_host hosts[NHOST];
static struct ums disks[NUMS];

static void storage_tick(int due);

// What USBDISK_DEV (3) means: the first disk still present. It is the whole
// medium, which is how a stick holding a bare SchFS volume is mounted.
static struct ums *
legacy(void)
{
  for(int i = 0; i < NUMS; i++)
    if(disks[i].present && !disks[i].h->gone)
      return &disks[i];
  return 0;
}

// SCSI is big-endian, everywhere, for everything. x86 is not.
static void
be32(uint8 *p, uint32 v)
{
  p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void
be64(uint8 *p, uint64 v)
{
  be32(p, (uint32)(v >> 32));
  be32(p + 4, (uint32)v);
}

static uint32
rd_be32(const uint8 *p)
{
  return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) |
         ((uint32)p[2] << 8) | p[3];
}

static int
clear_halt(struct usb_dev *dev, int addr)
{
  struct usb_setup req = {
    .bmRequestType = USB_TYPE_STANDARD | USB_RECIP_ENDPOINT,
    .bRequest = USB_REQ_CLEAR_FEATURE,
    .wValue = USB_FEAT_ENDPOINT_HALT,
    .wIndex = addr,
  };

  if(dev->ops->control(dev, &req, 0, 0) < 0)
    return -1;
  return dev->ops->reset_ep(dev, addr);
}

static int
bot_reset(struct usb_dev *dev)
{
  struct usb_setup req = {
    .bmRequestType = USB_TYPE_CLASS | USB_RECIP_INTERFACE,
    .bRequest = BOT_RESET,
    .wIndex = dev->iface.bInterfaceNumber,
  };
  int reset = dev->ops->control(dev, &req, 0, 0);
  int in = clear_halt(dev, dev->bulk_in.bEndpointAddress);
  int out = clear_halt(dev, dev->bulk_out.bEndpointAddress);

  if(reset < 0 || in < 0 || out < 0){
    cprintf("usb-storage: bulk reset recovery failed\n");
    return -1;
  }
  return 0;
}

// One complete command-data-status exchange, to one LUN.
//
// `buf`, when there is data, must be DMA memory -- it is handed to the
// controller as a physical address.
static int
bot_command(struct ums_host *h, int lun, const uint8 *cdb, int cdb_len,
            void *buf, int len, int in)
{
  struct usb_dev *dev = h->dev;
  struct cbw *cbw = h->cbw;
  struct csw *csw = h->csw;
  uint32 tag;
  int in_addr = dev->bulk_in.bEndpointAddress;
  int out_addr = dev->bulk_out.bEndpointAddress;
  int i, data = 0;

  if(h->gone || h->transport_failed)
    return -1;
  tag = ++h->tag;
  memset(cbw, 0, sizeof(*cbw));
  cbw->signature = CBW_SIGNATURE;
  cbw->tag       = tag;
  cbw->data_len  = len;
  cbw->flags     = in ? 0x80 : 0x00;
  cbw->lun       = lun;
  cbw->cb_len    = cdb_len;
  // UFI and SFF-8070i take a 12-byte command block, always.
  if(h->subclass != USB_MSC_SUBCLASS_SCSI && cbw->cb_len < 12)
    cbw->cb_len = 12;
  for(i = 0; i < cdb_len && i < 16; i++)
    cbw->cb[i] = cdb[i];

  if(dev->ops->bulk(dev, out_addr, cbw, sizeof(*cbw)) != (int)sizeof(*cbw)){
    cprintf("usb-storage: the device would not take the command\n");
    goto transport_error;
  }

  if(len > 0){
    int addr = in ? in_addr : out_addr;
    data = dev->ops->bulk(dev, addr, buf, len);
    // A stalled data phase may still be followed by a valid SCSI error.
    if(data == -EPIPE && clear_halt(dev, addr) == 0)
      data = 0;
    if(data < 0)
      goto transport_error;
  }

  // BOT permits one retry of the status wrapper after clearing a stall.
  memset(csw, 0, sizeof(*csw));
  int status_len = dev->ops->bulk(dev, in_addr, csw, sizeof(*csw));
  if(status_len == -EPIPE && clear_halt(dev, in_addr) == 0)
    status_len = dev->ops->bulk(dev, in_addr, csw, sizeof(*csw));
  if(status_len != (int)sizeof(*csw)){
    cprintf("usb-storage: no status returned for command 0x%x\n", cdb[0]);
    goto transport_error;
  }

  if(csw->signature != CSW_SIGNATURE || csw->tag != tag){
    cprintf("usb-storage: status wrapper does not match the command\n");
    goto transport_error;
  }
  if(csw->status == 1){
    // TEST UNIT READY failing is how "no card" and "not ready yet" are said,
    // and the card poll asks every two seconds: not worth a line each time.
    if(cdb[0] != SCSI_TEST_UNIT_READY)
      kinfo("usb-storage: SCSI command 0x%x failed\n", cdb[0]);
    return BOT_SCSI_ERROR;
  }
  if(csw->status != 0){
    cprintf("usb-storage: command 0x%x has invalid phase or status %d\n",
            cdb[0], csw->status);
    goto transport_error;
  }
  // The residue is what the device says it did not move. Some devices get it
  // wrong (0 after a short transfer, or more than was asked); what actually
  // arrived is the better witness, so the smaller of the two counts.
  {
    int n = len - (int)(csw->residue > (uint32)len ? (uint32)len : csw->residue);
    return n < data ? n : data;
  }

transport_error:
  if(!h->gone && bot_reset(dev) < 0)
    h->transport_failed = 1;
  return -1;
}

// REQUEST SENSE: the sense key and additional sense code of the last failure,
// as (key << 8) | asc, or -1.
static int
request_sense(struct ums_host *h, int lun)
{
  uint8 cdb[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
  uint8 *r = h->xfer;
  int n;

  memset(r, 0, 18);
  n = bot_command(h, lun, cdb, sizeof(cdb), r, 18, 1);
  if(n < 14 || (r[0] & 0x7e) != 0x70)
    return -1;
  return ((r[2] & 0xf) << 8) | r[12];
}

// INQUIRY. Returns the peripheral device type (0 a disk, 5 a CD-ROM), or -1
// if there is no unit at this LUN.
static int
scsi_inquiry(struct ums_host *h, int lun, char *vendor, char *product, int *rmb)
{
  uint8 cdb[6] = { SCSI_INQUIRY, 0, 0, 0, 36, 0 };
  uint8 *r = h->xfer;
  int i, n;

  memset(r, 0, 36);
  n = bot_command(h, lun, cdb, sizeof(cdb), r, 36, 1);
  // 36 is what is asked for and what most answer, but a short reply is a
  // reply: the vendor and product are whatever of them arrived.
  if(n < 5)
    return -1;
  if((r[0] >> 5) == 3)                  // qualifier 3: no unit here
    return -1;

  // Bytes 8-15 are the vendor, 16-31 the product, space padded and not
  // NUL-terminated -- the only fixed-width strings left in computing.
  for(i = 0; i < 8; i++)
    vendor[i] = (r[8 + i] >= 0x20 && r[8 + i] < 0x7f) ? r[8 + i] : ' ';
  vendor[8] = 0;
  for(i = 0; i < 16; i++)
    product[i] = (r[16 + i] >= 0x20 && r[16 + i] < 0x7f) ? r[16 + i] : ' ';
  product[16] = 0;
  *rmb = (r[1] & 0x80) != 0;
  return r[0] & 0x1f;
}

static int
scsi_read_capacity(struct ums *u)
{
  struct ums_host *h = u->h;
  uint8 cdb[16];
  uint8 *r = h->xfer;
  uint32 last;

  memset(cdb, 0, sizeof cdb);
  cdb[0] = SCSI_READ_CAPACITY10;
  if(bot_command(h, u->lun, cdb, 10, r, 8, 1) != 8)
    return -1;

  // The first word is the address of the *last* sector, not the count.
  last = rd_be32(r);
  u->sector_size = rd_be32(r + 4);
  u->nsectors = (uint64)last + 1;
  u->use16 = 0;

  // All ones: "more than this fits in 32 bits", ask the long way.
  if(last == 0xFFFFFFFFu && h->subclass == USB_MSC_SUBCLASS_SCSI){
    memset(cdb, 0, sizeof cdb);
    cdb[0] = SCSI_SERVICE_ACTION_IN;
    cdb[1] = SCSI_SAI_READ_CAP16;
    be32(&cdb[10], 32);
    memset(r, 0, 32);
    if(bot_command(h, u->lun, cdb, 16, r, 32, 1) < 12)
      return -1;
    u->nsectors = (((uint64)rd_be32(r) << 32) | rd_be32(r + 4)) + 1;
    u->sector_size = rd_be32(r + 8);
    u->use16 = 1;
  }
  return 0;
}

static int
scsi_rw(struct ums *u, uint64 lba, int count, void *buf, int write)
{
  uint8 cdb[16];

  memset(cdb, 0, sizeof(cdb));
  if(u->use16 || lba + count > 0xFFFFFFFFull){
    cdb[0] = write ? SCSI_WRITE16 : SCSI_READ16;
    be64(&cdb[2], lba);
    be32(&cdb[10], (uint32)count);
    return bot_command(u->h, u->lun, cdb, 16, buf,
                       count * (int)u->sector_size, !write);
  }
  cdb[0] = write ? SCSI_WRITE10 : SCSI_READ10;
  be32(&cdb[2], (uint32)lba);
  cdb[7] = (count >> 8) & 0xFF;
  cdb[8] = count & 0xFF;
  return bot_command(u->h, u->lun, cdb, 10, buf,
                     count * (int)u->sector_size, !write);
}

// ---------------------------------------------------------------------------
// Block device
// ---------------------------------------------------------------------------

int
usb_storage_present(void)
{
  return legacy() != 0;
}

// `count` sectors at `lba`, through the bounce buffer. 0 or -1. Retried,
// because removable media fails transiently in ways a fixed disk does not.
static int
ums_io(struct ums *u, uint64 lba, uint32 count, void *buf, int write)
{
  struct ums_host *h = u->h;
  int bytes = (int)(count * u->sector_size);
  int i, n = -1;

  if(bytes > XFER_BYTES || lba + count > u->nsectors)
    return -1;
  // One command at a time. Bulk-only transport has no tagging beyond the CBW
  // tag and no queueing: a second command sent while the first is mid-phase
  // desynchronises the endpoint and every command after it fails.
  acquiresleep(&h->lock);
  for(i = 0; i < 3 && !h->gone; i++){
    if(write)
      memmove(h->xfer, buf, bytes);
    n = scsi_rw(u, lba, count, h->xfer, write);
    if(n == bytes)
      break;
    if(n == BOT_SCSI_ERROR)
      request_sense(h, u->lun);         // and clear the condition
    cprintf("usb-storage: %s: %s of sector %d failed, retrying\n", u->name,
            write ? "write" : "read", (int)lba);
  }
  if(n == bytes && !write)
    memmove(buf, h->xfer, bytes);
  releasesleep(&h->lock);
  return n == bytes ? 0 : -1;
}

// Sync one buffer-cache block with the stick. Same contract as iderw() and
// ramdiskrw(): on a read fill b->data and set B_VALID, on a write push it out
// and clear B_DIRTY.
void
usb_storage_rw(struct buf *b)
{
  struct ums *u = legacy();
  int write = (b->flags & B_DIRTY) != 0;

  if(!holdingsleep(&b->lock))
    panic("usb_storage_rw: buf not locked");
  if(u == 0)
    panic("usb_storage_rw: no USB disk");

  uint32 per = BSIZE / u->sector_size;
  uint64 lba = (uint64)b->blockno * per;
  if(lba + per > u->nsectors)
    panic("usb_storage_rw: block out of range");

  // A read that failed must not return quietly. bread() hands the buffer
  // straight back to its caller, which has no way to ask whether it worked --
  // so leaving B_VALID clear would deliver whatever the buffer happened to
  // contain as though it were the block on disk. Corrupting a filesystem
  // silently is worse than stopping.
  if(ums_io(u, lba, per, b->data, write) < 0)
    panic("usb_storage_rw: transfer failed");

  b->flags |= B_VALID;
  b->flags &= ~B_DIRTY;
}

// Make everything written so far durable. Returns 0, or -1 if the stick would
// not confirm it.
//
// A whole-device sync with no LBA range, which is what the callers want: the
// filesystem's barrier is "everything before this point", not "these blocks".
//
// Cheap sticks routinely reject this command outright. That is reported rather
// than ignored, because the caller is about to write an uberblock on the
// strength of it -- and a barrier that silently does nothing is worse than no
// barrier at all, since it makes an unsafe volume look safe.
static int
ums_flush(struct ums *u)
{
  uint8 cdb[10];
  int r;

  memset(cdb, 0, sizeof(cdb));
  cdb[0] = SCSI_SYNC_CACHE10;   // LBA 0, count 0: the entire medium

  acquiresleep(&u->h->lock);
  r = u->h->gone ? -1 : bot_command(u->h, u->lun, cdb, sizeof(cdb), 0, 0, 0);
  releasesleep(&u->h->lock);

  if(r < 0){
    cprintf("usb-storage: SYNCHRONIZE CACHE failed; writes are not durable\n");
    return -1;
  }
  return 0;
}

int
usb_storage_flush(void)
{
  struct ums *u = legacy();
  return u ? ums_flush(u) : 0;
}

// Read block 1 through the ordinary buffer cache and report what is there.
// build/usbstick.img carries the text SCHOS-USB-TEST-BLOCK-1 at that block, so
// the test can tell a real transfer from a buffer that was already zero.
//
// This is the only test that proves the whole path rather than a piece of it:
// bread() -> bdevrw() -> usb_storage_rw() -> bulk-only transport -> SCSI
// READ(10) -> an interrupt -> a sleeping process woken with data. Everything
// before it -- INQUIRY answering, a plausible capacity -- can be true of a
// device that cannot actually read a sector.
//
// Reached with `echo s > /proc/sysrq`.
void
usb_storage_dump(void)
{
  struct buf *b;
  char text[32];
  int i;
  struct ums *u = legacy();

  for(i = 0; i < NUMS; i++)
    if(disks[i].present)
      kinfo("usb-storage: %s: LUN %d, %d sectors of %d bytes%s\n",
            disks[i].name, disks[i].lun, (int)disks[i].nsectors,
            disks[i].sector_size, disks[i].h->gone ? ", gone" : "");
  if(u == 0){
    cprintf("usb-storage: no disk\n");
    return;
  }

  b = bread(USBDISK_DEV, 1);
  for (i = 0; i < (int)sizeof(text) - 1; i++) {
    char c = b->data[i];
    text[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
  }
  text[i] = 0;
  kinfo("usb-storage: block 1 reads \"%s\"\n", text);
  brelse(b);
}

// The same disk, as the block device registry sees it: whole, as "usb0", and
// with its partitions read and registered behind it. A stick written with
// tools/posix/mkdisk.sh -- or by any installer -- keeps SchFS in a partition
// next to its ESP, and the fixed USBDISK_DEV, which is the whole medium, can
// never see it there.
static int
ums_blk_rw(void *priv, uint64 lba, uint32 count, void *buf, int write)
{
  return ums_io(priv, lba, count, buf, write);
}

static int
ums_blk_flush(void *priv)
{
  return ums_flush(priv);
}

static const struct blkdev_ops ums_blk_ops = {
  .rw      = ums_blk_rw,
  .flush   = ums_blk_flush,
  .maxxfer = XFER_BYTES,
};

// ---------------------------------------------------------------------------

static void
host_free(struct ums_host *h)
{
  if(h->xfer) dma_free(h->xfer, XFER_BYTES);
  if(h->cbw)  dma_free(h->cbw, sizeof(struct cbw));
  if(h->csw)  dma_free(h->csw, sizeof(struct csw));
  h->xfer = 0;
  h->cbw  = 0;
  h->csw  = 0;
  h->dev  = 0;
}

// GET MAX LUN: the highest LUN, 0 for a device with one. Plenty of
// single-LUN devices stall it, which means 0 as well.
static int
get_max_lun(struct ums_host *h)
{
  struct usb_dev *dev = h->dev;
  uint8 *r = h->xfer;
  struct usb_setup req = {
    .bmRequestType = USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
    .bRequest = BOT_GET_MAX_LUN,
    .wIndex = dev->iface.bInterfaceNumber,
    .wLength = 1,
  };

  r[0] = 0;
  if(dev->ops->control(dev, &req, r, 1) < 0)
    return 0;
  return r[0] <= 15 ? r[0] : 0;
}

// Wait for a LUN to be ready. 0 ready (or never says, and is tried anyway),
// -1 no medium in it.
//
// A stick can take several seconds after it is configured, and says "not
// ready, becoming ready" while it does; it then says "unit attention" once,
// meaning "I was reset", to whichever command comes first. Neither is a
// failure, and the old half-second of patience lost slow sticks entirely.
static int
lun_ready(struct ums_host *h, int lun)
{
  for(int i = 0; i < 40; i++){
    uint8 cdb[6] = { SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0 };
    int status = bot_command(h, lun, cdb, sizeof(cdb), 0, 0, 0);
    if(h->transport_failed || h->gone)
      return -1;
    if(status >= 0)
      return 0;
    if(status == BOT_SCSI_ERROR){
      int s = request_sense(h, lun);
      if(s >= 0 && (s >> 8) == SENSE_NOT_READY && (s & 0xff) == ASC_NO_MEDIUM)
        return -1;
      if(s >= 0 && (s >> 8) == SENSE_UNIT_ATTENTION)
        continue;                       // say it again at once
    }
    microdelay(250000);
  }
  return 0;
}

// One TEST UNIT READY, for the card poll: 0 ready, 1 no medium (or not
// ready yet), 2 the medium was changed since the last command, -1 failed.
static int
lun_test(struct ums_host *h, int lun)
{
  uint8 cdb[6] = { SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0 };
  int status = bot_command(h, lun, cdb, sizeof(cdb), 0, 0, 0);

  if(status >= 0)
    return 0;
  if(status != BOT_SCSI_ERROR)
    return -1;
  int s = request_sense(h, lun);
  if(s >= 0 && (s >> 8) == SENSE_UNIT_ATTENTION && (s & 0xff) == ASC_MEDIUM_CHANGED)
    return 2;
  return 1;
}

// Bring up one LUN. 0 a disk is ready to register, -1 there is no usable
// unit at this LUN, -2 there is one with no medium in it (an empty card
// slot). `wait` gives a slow stick its seconds; the card poll does not.
static int
lun_probe(struct ums_host *h, int lun, int wait)
{
  char vendor[9], product[17];
  struct ums *u = 0;
  int type, i, rmb = 0;

  for(i = 0; i < NUMS; i++)
    if(!disks[i].present && disks[i].h == 0){ u = &disks[i]; break; }
  if(u == 0){
    cprintf("usb-storage: %d disks already; this one is not used\n", NUMS);
    return -1;
  }

  type = scsi_inquiry(h, lun, vendor, product, &rmb);
  if(type < 0)
    return -1;
  // A disk, a CD/DVD, an optical memory device, or a simplified direct-access
  // device (RBC). Tape drives, printers and enclosures are not block devices.
  if(type != 0x00 && type != 0x05 && type != 0x07 && type != 0x0e){
    kinfo("usb-storage: LUN %d is a SCSI type %d device; not a disk\n", lun, type);
    return -1;
  }
  h->lun_unit |= 1u << lun;
  if(rmb)
    h->lun_rmb |= 1u << lun;
  if(wait ? lun_ready(h, lun) < 0 : lun_test(h, lun) != 0){
    if(wait)
      kinfo("usb-storage: LUN %d (%s %s): no medium\n", lun, vendor, product);
    return -2;
  }

  u->h = h;
  u->lun = lun;
  u->blkdev = -1;
  for(i = 0; i < 3; i++){
    if(scsi_read_capacity(u) == 0)
      break;
    if(h->transport_failed || h->gone)
      break;
    request_sense(h, lun);
    microdelay(100000);
  }
  if(i == 3 || h->transport_failed || h->gone){
    cprintf("usb-storage: %s %s: no capacity\n", vendor, product);
    u->h = 0;
    return -1;
  }

  // Some sticks report 0, which every one of them means as 512.
  if(u->sector_size == 0)
    u->sector_size = 512;
  if(u->sector_size < 512 || u->sector_size > BSIZE ||
     (u->sector_size & (u->sector_size - 1))){
    cprintf("usb-storage: %s %s: %d-byte sectors are not supported\n",
            vendor, product, u->sector_size);
    u->h = 0;
    return -1;
  }
  if(u->nsectors == 0 || u->nsectors == 1){
    cprintf("usb-storage: %s %s: reports no capacity\n", vendor, product);
    u->h = 0;
    return -1;
  }

  // The name is the slot's, not a count: pull usb0 out and put it back and
  // it comes back as usb0.
  safestrcpy(u->name, "usb0", sizeof(u->name));
  u->name[3] = '0' + (u - disks);
  u->present = 1;
  h->luns++;
  kinfo("usb-storage: %s: %s %s, LUN %d, %d MB in %d-byte sectors%s\n",
        u->name, vendor, product, lun,
        (int)((u->nsectors * u->sector_size) >> 20), u->sector_size,
        u->use16 ? " (16-byte commands)" : "");
  return 0;
}

// Registered outside the lock: the registry reads the partition table
// straight away, through ums_io, which takes it.
static void
lun_register(struct ums_host *h, int lun)
{
  for(int k = 0; k < NUMS; k++)
    if(disks[k].h == h && disks[k].lun == lun && disks[k].present &&
       disks[k].blkdev < 0)
      disks[k].blkdev = blkdev_register(disks[k].name, &ums_blk_ops,
                                        &disks[k], disks[k].nsectors,
                                        disks[k].sector_size);
}

static void
lun_forget(struct ums *u, const char *why)
{
  kinfo("usb-storage: %s: %s\n", u->name, why);
  if(u->blkdev >= 0)
    blkdev_unregister(u->blkdev);
  if(legacy() == u)
    binval(USBDISK_DEV);
  u->present = 0;
  u->blkdev = -1;
  u->h->luns--;
  u->h = 0;
}

// Every two seconds, from the hot-plug thread: each removable LUN asked
// whether it has a medium. A card put into a reader becomes a disk; one taken
// out (or swapped, which the reader reports as "medium changed") stops being
// one. Mounted from, it goes as an unplugged stick does.
static void
storage_tick(int due)
{
  static int count;

  if(!due || ++count < 8)
    return;
  count = 0;
  for(int i = 0; i < NHOST; i++){
    struct ums_host *h = &hosts[i];
    if(h->dev == 0 || h->gone || h->transport_failed)
      continue;
    for(int lun = 0; lun <= h->maxlun; lun++){
      if(!(h->lun_unit & h->lun_rmb & (1u << lun)))
        continue;
      struct ums *u = 0;
      for(int k = 0; k < NUMS; k++)
        if(disks[k].present && disks[k].h == h && disks[k].lun == lun)
          u = &disks[k];

      acquiresleep(&h->lock);
      int t = h->gone ? -1 : -3, added = 0;
      if(!h->gone){
        if(u)
          t = lun_test(h, lun);
        else
          added = lun_probe(h, lun, 0) == 0;
      }
      releasesleep(&h->lock);

      if(u && (t == 1 || t == 2))
        lun_forget(u, t == 1 ? "medium removed" : "medium changed");
      if(added){
        kinfo("usb-storage: LUN %d: medium inserted\n", lun);
        lun_register(h, lun);
      }
    }
  }
}

static int
storage_probe(struct usb_dev *dev)
{
  struct ums_host *h = 0;
  int i, maxlun;

  if(dev->iface.bInterfaceProtocol != USB_MSC_PROTO_BOT){
    cprintf("usb-storage: transport protocol 0x%x is not bulk-only\n",
            dev->iface.bInterfaceProtocol);
    return -1;
  }
  for(i = 0; i < NHOST; i++)
    if(hosts[i].dev == 0){ h = &hosts[i]; break; }
  if(h == 0){
    cprintf("usb-storage: %d devices already; this one is not used\n", NHOST);
    return -1;
  }
  if(!dev->has_bulk_in || !dev->has_bulk_out){
    cprintf("usb-storage: needs a bulk endpoint in each direction\n");
    return -1;
  }

  memset(h, 0, sizeof *h);
  initsleeplock(&h->lock, "usbms");
  h->dev = dev;
  h->subclass = dev->iface.bInterfaceSubClass;

  // One buffer, used for every transfer. bread() hands us b->data, which
  // lives in the buffer cache rather than in DMA memory, so everything
  // bounces through here. The wrappers are allocated once too: they are used
  // on every single I/O, and churning the DMA extent list twice per block
  // read would fragment an arena that has no business fragmenting.
  h->xfer = dma_alloc(XFER_BYTES, XFER_BYTES);
  h->cbw  = dma_alloc(sizeof(struct cbw), 64);
  h->csw  = dma_alloc(sizeof(struct csw), 64);
  if(h->xfer == 0 || h->cbw == 0 || h->csw == 0)
    goto fail;
  dev->drvdata = h;

  // Deliberately OUT first, which is the order that used to break.
  //
  // The slot context's Context Entries field must cover the highest DCI in
  // use, and xhci_open_ep originally wrote whichever endpoint it was adding.
  // Bulk OUT here has the higher DCI, so opening it first and then IN would
  // *lower* the field and silently invalidate the endpoint that was already
  // configured. Opening IN first hid that. Now that xhci_open_ep tracks the
  // maximum itself the order genuinely does not matter -- and doing it in the
  // formerly-broken order is what keeps that true.
  if(dev->ops->open_ep(dev, &dev->bulk_out) < 0 ||
     dev->ops->open_ep(dev, &dev->bulk_in) < 0)
    goto fail;

  maxlun = get_max_lun(h);
  h->maxlun = maxlun;
  for(i = 0; i <= maxlun && !h->transport_failed; i++){
    acquiresleep(&h->lock);
    int ok = lun_probe(h, i, 1) == 0;
    releasesleep(&h->lock);
    if(ok)
      lun_register(h, i);
  }

  // A card reader with every slot empty is still a card reader: kept, and
  // looked at every two seconds for a card (storage_tick).
  if(h->lun_unit == 0){
    cprintf("usb-storage: %s %s: no usable disk on it\n",
            dev->manufacturer[0] ? dev->manufacturer : "device",
            dev->product[0] ? dev->product : "");
    goto fail;
  }
  usb_tick_register(storage_tick);
  return 0;

fail:
  // Give the memory back and forget the device. Leaving h->dev set would let
  // a later block read reach a device we decided we could not drive.
  host_free(h);
  dev->drvdata = 0;
  return -1;
}

// Pulled out. The controller has already failed whatever transfer was in
// flight, so the lock comes free; from then on every request fails at once,
// and the registry forgets the disks and their partitions. Mounted from, it
// fails the filesystem's next read -- which panics, by the rule in
// blkdev_rw(), because a filesystem that carried on would be guessing.
static void
storage_disconnect(struct usb_dev *dev)
{
  struct ums_host *h = dev->drvdata;

  if(h == 0)
    return;
  acquiresleep(&h->lock);
  h->gone = 1;
  releasesleep(&h->lock);

  for(int i = 0; i < NUMS; i++){
    struct ums *u = &disks[i];
    if(u->h != h)
      continue;
    kinfo("usb-storage: %s unplugged\n", u->name);
    if(u->blkdev >= 0)
      blkdev_unregister(u->blkdev);
    u->present = 0;
    u->blkdev = -1;
    u->h = 0;
  }
  // USBDISK_DEV may have been this stick; nothing it cached is true now.
  binval(USBDISK_DEV);

  host_free(h);
  dev->drvdata = 0;
}

// Any subclass over bulk-only: SCSI (0x06) is nearly everything, and UFI,
// SFF-8070i and RBC speak the same commands. The protocol is checked in the
// probe, so that a UAS or CBI device is told why it was passed over.
const struct usb_driver usb_storage_driver = {
  .name     = "usb-storage",
  .class    = USB_CLASS_MASS_STORAGE,
  .subclass = 0xFF,
  .protocol = 0xFF,
  .devclass = DEVCLASS_STORAGE,
  .probe    = storage_probe,
  .disconnect = storage_disconnect,
};
