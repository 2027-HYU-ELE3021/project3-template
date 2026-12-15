// Swap area I/O (provided for Project 3).
//
// The swap area is NSWAPSLOTS pages on the disk (fs.img), right after the
// FSSIZE blocks of the file system. The file system never uses it.
// One slot holds one page, which is PGSIZE / BSIZE disk blocks.
//
// swapread() and swapwrite() bypass the buffer cache and transfer the whole
// page with one disk request. Both sleep while the disk works, so call them
// from a process, and never while holding a spinlock. Calls are serialized
// internally.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

static struct sleeplock swaplock; // one request at a time
static struct buf swapbuf;        // only used to wait for the request

void
swapinit(void)
{
  initsleeplock(&swaplock, "swap");
}

static void
swaprw(int slot, uint64 pa, int write)
{
  if (slot < 0 || slot >= NSWAPSLOTS)
    panic("swap: bad slot");
  if (pa % PGSIZE != 0)
    panic("swap: pa not page aligned");

  uint64 byte = (uint64)FSSIZE * BSIZE + (uint64)slot * PGSIZE;
  acquiresleep(&swaplock);
  virtio_disk_rw_raw(&swapbuf, pa, PGSIZE, byte / 512, write);
  releasesleep(&swaplock);
}

// Write the page at physical address pa to the slot.
void
swapwrite(int slot, uint64 pa)
{
  swaprw(slot, pa, 1);
}

// Read the slot into the page at physical address pa.
void
swapread(int slot, uint64 pa)
{
  swaprw(slot, pa, 0);
}
