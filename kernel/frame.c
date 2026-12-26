// User frame table and swapping (Project 3 reference solution).
//
// Every user page in memory has an entry in frames[]: its physical address,
// and the page table and virtual address it is mapped at (so that its PTE can
// be found). There are at most MAXUSERFRAMES entries. When every entry is in
// use, a page is picked with the Clock algorithm, written to a swap slot, and
// its PTE becomes a swap PTE (V = 0, PTE_S = 1, the slot number, and the
// page's original permission bits).
//
// Locks
//   ftlock   (spinlock)  frames[], hand, slotused[] and the counters.
//   swaplock (sleeplock) serializes every swap-out and swap-in. Disk I/O
//                        (swapread/swapwrite) sleeps, so it must never be done
//                        while holding a spinlock.
//   Order: swaplock first, then ftlock.
//
// The functions you write below are empty. Nothing calls them yet: after you
// implement a function, call it from the right place in vm.c (or trap.c).
// uresident() and uswapstat() are complete (for the swapstat/isresident
// system calls).

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "stat.h"
#include "defs.h"

#define SWAPPTE(slot, flags) (((uint64)(slot) << 10) | (((flags) & ~PTE_V) | PTE_S))
#define PTE2SLOT(pte)        ((int)((pte) >> 10))

enum fstate { FREE, USED };

struct frame {
  enum fstate state;
  uint64 pa;      // physical address of the frame
  pagetable_t pt; // page table the page is mapped in
  uint64 va;      // virtual address it is mapped at
};

static struct frame frames[MAXUSERFRAMES];
static int hand;                  // Clock hand: an index into frames[]
static char slotused[NSWAPSLOTS]; // 1 if the swap slot holds a page
static int nswapin, nswapout;     // counts since boot, for swapstat()

static struct spinlock ftlock;
static struct sleeplock swaplock;

void
frameinit(void)
{
  initlock(&ftlock, "frames");
  initsleeplock(&swaplock, "swap");
  hand = 0;
}

// A free swap slot, marked in use. -1 if none. Called with ftlock held.
static int
slot_alloc(void)
{
  for (int i = 0; i < NSWAPSLOTS; i++)
    if (!slotused[i]) {
      slotused[i] = 1;
      return i;
    }
  return -1;
}

// Find a frame for the new page at (pt, va) and record it in frames[].
// Use the empty entry with the smallest index; if there is none, evict a page
// with the Clock algorithm and give its entry to the new page.
// Returns the frame's physical address (contents undefined), or 0 if no frame
// or no swap slot is available. Does not map the new page.
// Called with swaplock held.
uint64
getframe(pagetable_t pt, uint64 va)
{
  acquire(&ftlock);

  // An empty entry: the smallest index. The hand does not move.
  for (int i = 0; i < MAXUSERFRAMES; i++) {
    if (frames[i].state == FREE) {
      uint64 pa = (uint64)kalloc();
      if (pa) {
        frames[i].state = USED;
        frames[i].pa = pa;
        frames[i].pt = pt;
        frames[i].va = va;
      }
      release(&ftlock);
      return pa;
    }
  }

  // Clock: clear set accessed bits until a page with PTE_A = 0 is found.
  struct frame *f;
  pte_t *pte;
  for (;;) {
    f = &frames[hand];
    if (f->state == USED) {
      pte = walk(f->pt, f->va, 0);
      if (pte == 0 || (*pte & PTE_V) == 0)
        panic("clock: frame without a mapping");
      if ((*pte & PTE_A) == 0)
        break;
      *pte &= ~PTE_A;
      sfence_vma();
    }
    hand = (hand + 1) % MAXUSERFRAMES;
  }

  int slot = slot_alloc();
  if (slot < 0) {
    release(&ftlock);
    return 0;
  }

  // Invalidate the PTE before writing, so the owner faults and waits on swaplock.
  uint64 pa = f->pa;
  *pte = SWAPPTE(slot, PTE_FLAGS(*pte));
  sfence_vma();
  hand = (hand + 1) % MAXUSERFRAMES;
  release(&ftlock);

  swapwrite(slot, pa);

  // The frame now belongs to the new page.
  acquire(&ftlock);
  nswapout++;
  f->pt = pt;
  f->va = va;
  release(&ftlock);
  return pa;
}

// Remove the entry of the frame at physical address pa from frames[].
// Called with ftlock held.
void
forget(uint64 pa)
{
  for (int i = 0; i < MAXUSERFRAMES; i++) {
    if (frames[i].state == USED && frames[i].pa == pa) {
      frames[i].state = FREE;
      return;
    }
  }
  panic("forget: unknown frame");
}

// Get a zeroed frame for the new user page at (pt, va) and map it there with
// perm | PTE_A. Returns its physical address, or 0 if no frame is available.
uint64
uframe_alloc(pagetable_t pt, uint64 va, int perm)
{
  // Get the frame, fill it and map it before releasing swaplock. Once
  // swaplock is released, another process's Clock may look at every frame
  // in the table, so a frame in the table must already be mapped.
  acquiresleep(&swaplock);
  uint64 pa = getframe(pt, va);
  if (pa) {
    memset((void *)pa, 0, PGSIZE);
    if (mappages(pt, va, PGSIZE, pa, perm | PTE_A) != 0) {
      acquire(&ftlock);
      forget(pa);
      release(&ftlock);
      kfree((void *)pa);
      pa = 0;
    }
  }
  releasesleep(&swaplock);
  return pa;
}

// Unmap the user page whose leaf PTE is pte (exit, exec, sbrk shrink): free
// its frame if it is in memory, or its swap slot if it is swapped out, and
// clear the PTE.
// It is called while a process lock is held (wait() -> freeproc()), so it
// must not sleep: use ftlock only. Read and clear the PTE while holding
// ftlock, so that Clock cannot evict the page in the middle.
void
uunmap_page(pte_t *pte)
{
  uint64 pa = 0;

  acquire(&ftlock);
  if (*pte & PTE_V) {
    pa = PTE2PA(*pte);
    forget(pa);
  } else if (*pte & PTE_S) {
    slotused[PTE2SLOT(*pte)] = 0;
  }
  *pte = 0;
  release(&ftlock);
  if (pa)
    kfree((void *)pa);
}

// A page fault on the swap PTE of (pt, va): get a frame, read the page back
// from its swap slot, and restore the PTE (new physical address, original
// permissions, V = 1, PTE_A = 1). Free the slot.
// Returns the frame's physical address, or 0 if the page cannot be brought
// back. Do all of it before releasing swaplock.
uint64
uswapin(pagetable_t pt, uint64 va)
{
  acquiresleep(&swaplock);
  pte_t *pte = walk(pt, va, 0);
  if (pte == 0 || (*pte & PTE_S) == 0) { // brought in while we waited
    releasesleep(&swaplock);
    return (pte && (*pte & PTE_V)) ? PTE2PA(*pte) : 0;
  }
  uint64 pa = getframe(pt, va);
  if (pa == 0) {
    releasesleep(&swaplock);
    return 0;
  }
  int slot = PTE2SLOT(*pte);
  int flags = PTE_FLAGS(*pte);
  swapread(slot, pa);
  *pte = PA2PTE(pa) | ((flags & ~PTE_S) | PTE_V | PTE_A);
  sfence_vma();
  acquire(&ftlock);
  slotused[slot] = 0;
  nswapin++;
  release(&ftlock);
  releasesleep(&swaplock);
  return pa;
}

// fork: give the child (new) its own copy of the parent's (old) page at va,
// whether it is in memory or swapped out. Returns 0, or -1 if no frame is
// available.
int
ucopy(pagetable_t old, pagetable_t new, uint64 va)
{
  acquiresleep(&swaplock);
  uint64 pa = getframe(new, va);
  if (pa == 0) {
    releasesleep(&swaplock);
    return -1;
  }
  // Look at the parent's PTE only now: getframe() may have evicted this
  // very page of the parent.
  pte_t *pte = walk(old, va, 0);
  int flags = PTE_FLAGS(*pte);
  if (*pte & PTE_V)
    memmove((void *)pa, (void *)PTE2PA(*pte), PGSIZE);
  else
    swapread(PTE2SLOT(*pte), pa);
  flags = (flags & ~(PTE_S | PTE_V)) | PTE_A;
  if (mappages(new, va, PGSIZE, pa, flags) != 0) {
    acquire(&ftlock);
    forget(pa);
    release(&ftlock);
    kfree((void *)pa);
    releasesleep(&swaplock);
    return -1;
  }
  releasesleep(&swaplock);
  return 0;
}

// isresident(): 1 if the page at va is in memory, 0 if it is swapped out,
// -1 if there is no page. Does not swap in or change PTE_A.
int
uresident(pagetable_t pt, uint64 va)
{
  if (va >= MAXVA)
    return -1;
  pte_t *pte = walk(pt, PGROUNDDOWN(va), 0);
  if (pte == 0)
    return -1;
  if (*pte & PTE_V)
    return 1;
  if (*pte & PTE_S)
    return 0;
  return -1;
}

// swapstat(): frames and swap slots in use, and swap-ins/outs since boot.
void
uswapstat(struct swapstat *st)
{
  acquire(&ftlock);
  st->nframes = st->nslots = 0;
  for (int i = 0; i < MAXUSERFRAMES; i++)
    if (frames[i].state != FREE)
      st->nframes++;
  for (int i = 0; i < NSWAPSLOTS; i++)
    st->nslots += slotused[i];
  st->nswapin = nswapin;
  st->nswapout = nswapout;
  release(&ftlock);
}
