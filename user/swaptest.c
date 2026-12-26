// swaptest: tests for swapping (grading version).
//
//   $ swaptest        run all tests
//   $ swaptest 5      run only test 5 (the grader boots once per test)
//
//   syscalls, roundtrip, usercopy, fork, exec, execargs, release
//       swapped-out pages come back intact through every path that uses them
//   secondchance, global, concurrent, churn, forkswap
//       Clock keeps pages in use, replaces pages of every process, and
//       several processes can swap at the same time
//   text/write cold, text/write warm, heap/exec cold, heap/exec warm
//       swap-in restores the original permission bits: the kernel must kill a
//       child that does something the page does not allow
//
// Run with `make qemu CPUS=1`.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/param.h"
#include "kernel/riscv.h"
#include "kernel/fcntl.h"
#include "user/user.h"

// More pages than can be in memory at once, but few enough to fit in swap.
#define NPAGES (MAXUSERFRAMES + MAXUSERFRAMES / 2)

// A function that sits alone on its own page of the program text. Nothing
// calls it until the end of the exec test, so its page can be swapped out.
extern int far_page_fn(void);
asm(".pushsection .text.far, \"ax\", @progbits\n"
    ".balign 4096\n"
    ".globl far_page_fn\n"
    "far_page_fn:\n"
    "  li a0, 42\n"
    "  ret\n"
    ".balign 4096\n"
    ".popsection\n");

static void
fail(const char *name, const char *why)
{
  printf("%s : FAIL (%s)\n", name, why);
  exit(1);
}

static void
stat_or_fail(const char *name, struct swapstat *st)
{
  if (swapstat(st) != 0)
    fail(name, "swapstat() did not return 0");
}

// A test that uses many pages in several processes means nothing if no page
// was swapped out. Fails unless at least MAXUSERFRAMES swap-outs happened
// since "before" (system-wide count).
static void
require_swapouts(const char *name, struct swapstat *before)
{
  struct swapstat after;

  stat_or_fail(name, &after);
  if (after.nswapout - before->nswapout < MAXUSERFRAMES)
    fail(name, "too few swap-outs; is MAXUSERFRAMES enforced and swapping implemented?");
}

// Several children must hold their pages at the same time, or there is no
// memory pressure: a child that finishes within its time slice would be gone
// before the next one starts. A child calls barrier_child() once its pages are
// in place; the parent calls barrier_parent() after starting the children and
// releases them all together.
struct barrier {
  int ready[2];
  int go[2];
};

static void
barrier_init(struct barrier *b, const char *name)
{
  if (pipe(b->ready) != 0 || pipe(b->go) != 0)
    fail(name, "pipe() failed");
}

static void
barrier_child(struct barrier *b)
{
  char c = 'r';

  write(b->ready[1], &c, 1);
  close(b->ready[1]);
  read(b->go[0], &c, 1);
}

static void
barrier_parent(struct barrier *b, int n)
{
  char c;

  close(b->ready[1]); // so that read() ends when no child can still write
  for (int i = 0; i < n; i++)
    if (read(b->ready[0], &c, 1) != 1)
      break; // a child died before it was ready; wait() reports it
  for (int i = 0; i < n; i++)
    write(b->go[1], "g", 1);
}

// Grow the heap by NPAGES pages and write a pattern into every page.
static char *
fill(const char *name, int seed)
{
  char *base = sbrk(NPAGES * PGSIZE);
  if (base == SBRK_ERROR)
    fail(name, "sbrk() failed");
  for (int i = 0; i < NPAGES; i++)
    *(int *)(base + i * PGSIZE) = seed + i;
  return base;
}

// Read every page back. Returns the first page with a wrong value, or -1.
static int
check(char *base, int seed)
{
  for (int i = 0; i < NPAGES; i++)
    if (*(int *)(base + i * PGSIZE) != seed + i)
      return i;
  return -1;
}

// A check on swapped-out pages means nothing if nothing was swapped out.
// Fails unless at least NPAGES - MAXUSERFRAMES of the pages are out of memory.
static void
require_swapped(const char *name, char *base)
{
  int out = 0;
  for (int i = 0; i < NPAGES; i++)
    if (isresident(base + i * PGSIZE) == 0)
      out++;
  if (out < NPAGES - MAXUSERFRAMES)
    fail(name, "too few pages are swapped out (isresident); is MAXUSERFRAMES enforced?");
}

// Index of a page that is swapped out right now, or -1. isresident() does
// not swap the page in.
static int
swapped_page(char *base)
{
  for (int i = 0; i < NPAGES; i++)
    if (isresident(base + i * PGSIZE) == 0)
      return i;
  return -1;
}

// System calls on simple inputs.
static void
syscalls(void)
{
  const char *name = "syscalls";
  struct swapstat st;
  int local = 0;

  stat_or_fail(name, &st);
  if (swapstat((struct swapstat *)(MAXVA - 8)) != -1)
    fail(name, "swapstat() with an invalid address should return -1");
  if (isresident(&local) != 1)
    fail(name, "isresident() on a stack variable should return 1");
  if (isresident(sbrk(0) + 16 * PGSIZE) != -1)
    fail(name, "isresident() above the heap should return -1");
}

// Pages that do not fit in memory are swapped out and come back intact.
static void
roundtrip(void)
{
  const char *name = "roundtrip";
  struct swapstat before, after;

  stat_or_fail(name, &before);
  char *base = fill(name, 1000);
  require_swapped(name, base);

  if (check(base, 1000) >= 0)
    fail(name, "a page has wrong contents after swapping");
  stat_or_fail(name, &after);
  if (after.nswapout <= before.nswapout || after.nswapin <= before.nswapin)
    fail(name, "nswapout and nswapin should increase");
  if (after.nframes > MAXUSERFRAMES)
    fail(name, "nframes is larger than MAXUSERFRAMES");
}

// The kernel reads and writes user memory on behalf of system calls
// (copyin/copyout). The pages involved may be swapped out.
static void
usercopy(void)
{
  const char *name = "usercopy";
  int fd[2], p, v, msg = 0x5a5a1234;
  int child = fork();

  if (child < 0)
    fail(name, "fork() failed");
  if (child == 0)
    exit(7); // collected by wait() at the end
  char *base = fill(name, 6000);
  require_swapped(name, base);
  if (pipe(fd) != 0)
    fail(name, "pipe() failed");

  // read() into a swapped-out page
  if ((p = swapped_page(base)) < 0)
    fail(name, "no swapped-out page left");
  write(fd[1], &msg, sizeof(msg));
  if (read(fd[0], base + p * PGSIZE + 64, sizeof(msg)) != sizeof(msg))
    fail(name, "read() into a swapped-out page failed");
  if (*(int *)(base + p * PGSIZE + 64) != msg)
    fail(name, "read() stored wrong bytes in a swapped-out page");
  if (*(int *)(base + p * PGSIZE) != 6000 + p)
    fail(name, "the rest of the page was lost when it was swapped in");

  // write() from a swapped-out page
  if ((p = swapped_page(base)) < 0)
    fail(name, "no swapped-out page left");
  if (write(fd[1], base + p * PGSIZE, sizeof(int)) != sizeof(int))
    fail(name, "write() from a swapped-out page failed");
  if (read(fd[0], &v, sizeof(v)) != sizeof(v) || v != 6000 + p)
    fail(name, "write() from a swapped-out page sent wrong bytes");

  // the same with a file
  if ((p = swapped_page(base)) < 0)
    fail(name, "no swapped-out page left");
  int f = open("swaptest.tmp", O_CREATE | O_RDWR);
  if (f < 0 || write(f, base + p * PGSIZE, sizeof(int)) != sizeof(int))
    fail(name, "write(file) from a swapped-out page failed");
  close(f);
  if ((v = swapped_page(base)) < 0)
    fail(name, "no swapped-out page left");
  f = open("swaptest.tmp", O_RDONLY);
  if (f < 0 || read(f, base + v * PGSIZE + 64, sizeof(int)) != sizeof(int))
    fail(name, "read(file) into a swapped-out page failed");
  close(f);
  unlink("swaptest.tmp");
  if (*(int *)(base + v * PGSIZE + 64) != 6000 + p)
    fail(name, "file read/write through swapped-out pages gave wrong bytes");

  // wait() stores the exit status in a swapped-out page
  if ((p = swapped_page(base)) < 0)
    fail(name, "no swapped-out page left");
  if (wait((int *)(base + p * PGSIZE + 64)) != child)
    fail(name, "wait() into a swapped-out page failed");
  if (*(int *)(base + p * PGSIZE + 64) != 7)
    fail(name, "wait() stored a wrong exit status");
}

// Frames and swap slots in use, in memory or in swap.
static int
total_pages(const char *name)
{
  struct swapstat st;

  stat_or_fail(name, &st);
  return st.nframes + st.nslots;
}

// The program after exec(): "swaptest __exec <pages in use before the fork>".
static void
exec_child(int before)
{
  const char *name = "exec";

  // The old image (with all its swapped-out pages) must be gone.
  if (total_pages(name) > before + 32)
    fail(name, "exec() did not free the frames and swap slots of the old image");

  // The new image works while memory is full.
  char *base = fill(name, 7000);
  require_swapped(name, base);
  // Touch every page again to keep evicting; the hand goes around many times.
  for (int pass = 0; pass < 3; pass++)
    if (check(base, 7000) >= 0)
      fail(name, "a page has wrong contents after swapping");

  // The page with far_page_fn was never used, so it should have been
  // swapped out. Executing it is an instruction page fault.
  if (isresident((void *)far_page_fn) != 0)
    fail(name, "an unused page of the program text is still in memory");
  if (far_page_fn() != 42)
    fail(name, "executing a swapped-out text page gave a wrong result");
  exit(0);
}

// exec() while pages are swapped out and memory is full.
static void
execswap(void)
{
  const char *name = "exec";
  int st;

  char *base = fill(name, 3000);
  require_swapped(name, base);
  int before = total_pages(name);

  int pid = fork();
  if (pid < 0)
    fail(name, "fork() failed");
  if (pid == 0) {
    char arg[16], tmp[16];
    char *argv[] = {"swaptest", "__exec", arg, 0};
    int n = 0, v = before;
    do { // the number of pages in use, as a decimal string
      tmp[n++] = '0' + v % 10;
      v /= 10;
    } while (v > 0);
    for (int i = 0; i < n; i++)
      arg[i] = tmp[n - 1 - i];
    arg[n] = 0;
    exec("swaptest", argv);
    printf("%s : FAIL (exec() failed)\n", name);
    exit(1);
  }
  wait(&st);
  if (st == 1)
    exit(1); // the program after exec() printed the reason
  if (st != 0)
    fail(name, "the program after exec() was killed; see the kernel message above");

  if (check(base, 3000) >= 0)
    fail(name, "the parent's pages changed while the child was exec()ing");
  if (total_pages(name) > before + 4)
    fail(name, "frames or swap slots are not freed when the exec()ed program exits");
}

// ---- Permission bits ----
// Swapping a page out and back in must not give it permissions it did not
// have. Each case runs in a child that tries something the page does not
// allow. The kernel must kill the child; if the child survives, the
// permission bits were not restored correctly.

#define LI_A0_42 0x02a00513 // li a0, 42
#define RET      0x00008067 // ret

// Touch many other pages, so the clock hand goes around several times and
// the pages nobody touches (the ones under test) are swapped out.
static void
pressure(const char *name)
{
  char *base = fill(name, 8000);
  for (int pass = 0; pass < 3; pass++)
    if (check(base, 8000) >= 0)
      fail(name, "a page has wrong contents after swapping");
}

static void
require_out(const char *name, void *p)
{
  if (isresident(p) != 0)
    fail(name, "the page is still in memory, so the case cannot be tested");
}

// A page on the heap that holds "li a0, 42; ret".
static uint *
make_code_page(const char *name)
{
  uint *code = (uint *)sbrk(PGSIZE);
  if ((char *)code == SBRK_ERROR)
    fail(name, "sbrk() failed");
  code[0] = LI_A0_42;
  code[1] = RET;
  asm volatile("fence.i");
  return code;
}

static void
text_write_cold(void)
{
  const char *name = "text/write cold";

  pressure(name);
  require_out(name, (void *)far_page_fn);
  *(volatile char *)far_page_fn = 0; // must kill us
  fail(name, "a store to a swapped-out text page was allowed");
}

static void
text_write_warm(void)
{
  const char *name = "text/write warm";

  pressure(name);
  require_out(name, (void *)far_page_fn);
  if (far_page_fn() != 42) // executing it swaps the page in
    fail(name, "executing the swapped-out text page gave a wrong result");
  if (isresident((void *)far_page_fn) != 1)
    fail(name, "the text page should be in memory after it was executed");
  *(volatile char *)far_page_fn = 0; // must kill us
  fail(name, "a store to a text page was allowed after it was swapped in");
}

static void
heap_exec_cold(void)
{
  const char *name = "heap/exec cold";
  uint *code = make_code_page(name);

  pressure(name);
  require_out(name, code);
  ((int (*)(void))code)(); // must kill us
  fail(name, "executing a swapped-out heap page was allowed");
}

static void
heap_exec_warm(void)
{
  const char *name = "heap/exec warm";
  uint *code = make_code_page(name);

  pressure(name);
  require_out(name, code);
  if (*(volatile uint *)code != LI_A0_42) // a load swaps the page in
    fail(name, "the heap page lost its contents");
  if (isresident(code) != 1)
    fail(name, "the heap page should be in memory after it was read");
  ((int (*)(void))code)(); // must kill us
  fail(name, "executing a heap page was allowed after it was swapped in");
}

// A child gets its own copy of every page, including swapped-out ones.
static void
forkcopy(void)
{
  const char *name = "fork";
  int st;
  char *base = fill(name, 2000);
  require_swapped(name, base);

  int pid = fork();
  if (pid < 0)
    fail(name, "fork() failed");
  if (pid == 0) {
    if (check(base, 2000) >= 0)
      exit(2);
    for (int i = 0; i < NPAGES; i++) // change the child's copy only
      *(int *)(base + i * PGSIZE) = 3000 + i;
    exit(check(base, 3000) >= 0 ? 3 : 0);
  }
  wait(&st);
  if (st == 2)
    fail(name, "the child sees wrong contents");
  if (st != 0)
    fail(name, "the child could not keep its own copy");
  if (check(base, 2000) >= 0)
    fail(name, "the parent's pages changed after the child wrote to its copy");
}

// ---- Replacement policy and concurrency ----

// Clock gives a page that is used again a second chance. A few "hot" pages,
// used after every access to the other pages, must never be evicted, even
// while the other pages are swapped in and out many times. (FIFO or random
// replacement would evict them.)
#define NHOT 4

static void
secondchance(void)
{
  const char *name = "secondchance";
  char *cold = fill(name, 9000);
  require_swapped(name, cold);
  if (check(cold, 9000) >= 0) // one pass first, so the hand is in motion
    fail(name, "a page has wrong contents after swapping");

  char *hot = sbrk(NHOT * PGSIZE);
  if (hot == SBRK_ERROR)
    fail(name, "sbrk() failed");
  for (int h = 0; h < NHOT; h++)
    hot[h * PGSIZE] = h;

  int evicted = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < NPAGES; i++) {
      if (*(int *)(cold + i * PGSIZE) != 9000 + i)
        fail(name, "a page has wrong contents after swapping");
      for (int h = 0; h < NHOT; h++) {
        if (isresident(hot + h * PGSIZE) != 1)
          evicted++;
        hot[h * PGSIZE]++; // use it again
      }
    }
  }
  if (evicted > 0)
    fail(name, "a page used all the time was swapped out; is PTE_A checked and cleared?");
}

// Replacement is global: pages of a process that is not running are
// evicted too, and come back intact when it runs again.
static void
global(void)
{
  const char *name = "global";
  int go[2], ready[2], st;
  enum { N = 64 };

  if (pipe(go) != 0 || pipe(ready) != 0)
    fail(name, "pipe() failed");
  int pid = fork();
  if (pid < 0)
    fail(name, "fork() failed");
  if (pid == 0) {
    char c, *p = sbrk(N * PGSIZE);
    if (p == SBRK_ERROR)
      exit(2);
    for (int i = 0; i < N; i++)
      *(int *)(p + i * PGSIZE) = 11000 + i;
    write(ready[1], "r", 1);
    read(go[0], &c, 1); // sleep while the parent uses a lot of memory
    int out = 0;
    for (int i = 0; i < N; i++)
      if (isresident(p + i * PGSIZE) == 0)
        out++;
    if (out < N)
      exit(3);
    for (int i = 0; i < N; i++)
      if (*(int *)(p + i * PGSIZE) != 11000 + i)
        exit(4);
    exit(0);
  }
  char c;
  if (read(ready[0], &c, 1) != 1)
    fail(name, "the child did not start");
  pressure(name);
  write(go[1], "g", 1);
  wait(&st);
  if (st == 2)
    fail(name, "sbrk() failed in the child");
  if (st == 3)
    fail(name, "pages of a sleeping process were not swapped out; Clock must consider all processes");
  if (st != 0)
    fail(name, "pages of a sleeping process have wrong contents after swapping");
}

// Several processes swap at the same time. Their pages must not get mixed up.
#define NCONC 4
#define CPAGES (MAXUSERFRAMES * 3 / 4)

static void
concurrent(void)
{
  const char *name = "concurrent";
  struct swapstat before;
  struct barrier b;

  stat_or_fail(name, &before);
  barrier_init(&b, name);
  for (int k = 0; k < NCONC; k++) {
    int pid = fork();
    if (pid < 0)
      fail(name, "fork() failed");
    if (pid == 0) {
      int seed = 20000 + k * 1000;
      char *p = sbrk(CPAGES * PGSIZE);
      if (p == SBRK_ERROR)
        exit(2);
      for (int i = 0; i < CPAGES; i++)
        *(int *)(p + i * PGSIZE) = seed + i;
      barrier_child(&b);
      for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < CPAGES; i++)
          if (*(int *)(p + i * PGSIZE) != seed + i)
            exit(3);
      exit(0);
    }
  }
  barrier_parent(&b, NCONC);
  int bad = 0, st;
  for (int k = 0; k < NCONC; k++) {
    if (wait(&st) < 0)
      fail(name, "wait() failed");
    if (st != 0)
      bad = st;
  }
  if (bad == 2)
    fail(name, "sbrk() failed in a child");
  if (bad != 0)
    fail(name, "a page has wrong contents when processes swap at the same time");
  require_swapouts(name, &before);
}

// Several processes keep allocating, forking, freeing and shrinking while
// memory is full. Every operation that touches page tables, frames or swap
// slots overlaps with swapping done by the others. Pages are visited in a
// scattered order so that the clock hand meets them at unpredictable times.
#define NCHURN 4
#define KPAGES 100
#define ROUNDS 6

static int
visit(char *p, int seed, int write)
{
  for (int i = 0; i < KPAGES; i++) {
    int j = (i * 37) % KPAGES; // 37 and 100 have no common factor
    int *v = (int *)(p + j * PGSIZE);
    if (write)
      *v = seed + j;
    else if (*v != seed + j)
      return -1;
  }
  return 0;
}

static void
churn(void)
{
  const char *name = "churn";
  struct swapstat before;
  struct barrier b;

  stat_or_fail(name, &before);
  barrier_init(&b, name);
  for (int k = 0; k < NCHURN; k++) {
    int pid = fork();
    if (pid < 0)
      fail(name, "fork() failed");
    if (pid == 0) {
      for (int r = 0; r < ROUNDS; r++) {
        int seed = 40000 + k * 10000 + r * 1000;
        char *p = sbrk(KPAGES * PGSIZE);
        if (p == SBRK_ERROR)
          exit(2);
        visit(p, seed, 1);
        if (r == 0)
          barrier_child(&b);
        int c = fork();
        if (c < 0)
          exit(2);
        if (c == 0) { // the copy is intact, and changing it is private
          if (visit(p, seed, 0) < 0)
            exit(3);
          visit(p, seed + 500, 1);
          exit(visit(p, seed + 500, 0) < 0 ? 3 : 0);
        }
        if (visit(p, seed, 0) < 0)
          exit(4);
        int st;
        wait(&st);
        if (st != 0)
          exit(st);
        if (visit(p, seed, 0) < 0)
          exit(4);
        if (sbrk(-KPAGES * PGSIZE) == SBRK_ERROR)
          exit(5);
      }
      exit(0);
    }
  }
  barrier_parent(&b, NCHURN);
  int bad = 0, st;
  for (int k = 0; k < NCHURN; k++) {
    if (wait(&st) < 0)
      fail(name, "wait() failed");
    if (st != 0)
      bad = st;
  }
  if (bad == 2)
    fail(name, "sbrk() or fork() failed in a child");
  if (bad != 0)
    fail(name, "a page has wrong contents when processes fork, exit and swap at the same time");
  require_swapouts(name, &before);
}

// fork() while most of the parent's pages are swapped out and other
// processes are swapping at the same time. Copying a swapped-out page reads
// it from disk, so other processes run (and evict pages) in the middle of
// fork(). Every copy must still be exact, and no other process may see its
// pages change.
#define NFORKSWAP 6
#define FSPAGES 80
#define FSROUNDS 12

static int
fsvisit(char *p, int seed)
{
  for (int i = 0; i < FSPAGES; i++) {
    int j = (i * 37) % FSPAGES; // 37 and 80 have no common factor
    if (*(int *)(p + j * PGSIZE) != seed + j)
      return -1;
  }
  return 0;
}

static void
forkswap(void)
{
  const char *name = "forkswap";
  struct swapstat before;
  struct barrier b;

  stat_or_fail(name, &before);
  barrier_init(&b, name);
  for (int k = 0; k < NFORKSWAP; k++) {
    int pid = fork();
    if (pid < 0)
      fail(name, "fork() failed");
    if (pid == 0) {
      int seed = 90000 + k * 1000;
      char *p = sbrk(FSPAGES * PGSIZE);
      if (p == SBRK_ERROR)
        exit(2);
      for (int i = 0; i < FSPAGES; i++)
        *(int *)(p + i * PGSIZE) = seed + i;
      barrier_child(&b);
      for (int r = 0; r < FSROUNDS; r++) {
        int c = fork();
        if (c < 0)
          exit(2);
        if (c == 0)
          exit(fsvisit(p, seed) < 0 ? 3 : 0); // the copy is exact
        if (fsvisit(p, seed) < 0)           // and the parent is untouched
          exit(4);
        int st;
        wait(&st);
        if (st != 0)
          exit(st == 2 ? 2 : 3);
      }
      exit(fsvisit(p, seed) < 0 ? 4 : 0);
    }
  }
  barrier_parent(&b, NFORKSWAP);
  int bad = 0, st;
  for (int k = 0; k < NFORKSWAP; k++) {
    if (wait(&st) < 0)
      fail(name, "wait() failed");
    if (st != 0)
      bad = st;
  }
  if (bad == 2)
    fail(name, "sbrk() or fork() failed in a child");
  if (bad == 3)
    fail(name, "a child got a wrong copy of a swapped-out page");
  if (bad != 0)
    fail(name, "a page changed while other processes were forking");
  require_swapouts(name, &before);
}

// exec() reads its arguments from user memory (copyin, copyinstr). Here the
// argument strings and the argv array are on swapped-out pages.
#define EXECARG "argument-on-a-swapped-out-page"

static void
execargs(void)
{
  const char *name = "execargs";
  int st;

  // Everything happens in a child: fork() would give a copy whose pages are
  // all in memory, so the pages are set up and swapped out in the child.
  int pid = fork();
  if (pid < 0)
    fail(name, "fork() failed");
  if (pid == 0) {
    char *page = sbrk(2 * PGSIZE);
    if (page == SBRK_ERROR)
      fail(name, "sbrk() failed");
    char **argv = (char **)page;   // the argv array on the first page
    char *str = page + PGSIZE;     // the strings on the second page
    strcpy(str, "swaptest");
    strcpy(str + 16, "__args");
    strcpy(str + 32, EXECARG);
    argv[0] = str;
    argv[1] = str + 16;
    argv[2] = str + 32;
    argv[3] = 0;

    pressure(name);
    require_out(name, argv);
    require_out(name, str);
    exec("swaptest", argv);
    fail(name, "exec() failed");
  }
  wait(&st);
  if (st == 1)
    exit(1); // the child printed why it failed
  if (st != 0)
    fail(name, "the program after exec() got wrong arguments");
}

// Frames and swap slots come back when memory is released.
static void
release(void)
{
  const char *name = "release";
  struct swapstat before, after;
  int st;

  // Other processes' pages may move between memory and swap meanwhile,
  // so compare the total (in memory + in swap) rather than each count.
  stat_or_fail(name, &before);
  int pid = fork();
  if (pid < 0)
    fail(name, "fork() failed");
  if (pid == 0) {
    char *base = fill(name, 4000);
    require_swapped(name, base);
    exit(0);
  }
  wait(&st);
  if (st != 0)
    exit(1);
  stat_or_fail(name, &after);
  if (after.nframes + after.nslots > before.nframes + before.nslots + 4)
    fail(name, "frames or swap slots are not freed when a process exits");

  stat_or_fail(name, &before);
  char *base = fill(name, 5000);
  require_swapped(name, base);
  if (sbrk(-(NPAGES * PGSIZE)) == SBRK_ERROR || sbrk(0) != base)
    fail(name, "sbrk() shrink failed");
  stat_or_fail(name, &after);
  if (after.nframes + after.nslots > before.nframes + before.nslots + 4)
    fail(name, "frames or swap slots are not freed when sbrk() shrinks");
}

// Run fn() in a child process. If it does not finish within TIMEOUT ticks,
// kill it. Returns the child's exit status, -1 if the kernel killed it,
// or TIMED_OUT.
#define TIMEOUT   600   // ticks (about 60 seconds); a correct kernel needs < 15
#define TIMED_OUT 1000

static int
run_with_timeout(void (*fn)(void))
{
  int st = -1;
  // The watchdog starts first: forking it later would change the number of
  // frames in use while the test is counting them.
  int dog = fork();
  if (dog == 0) {
    pause(TIMEOUT);
    exit(0);
  }
  int worker = fork();
  if (worker == 0) {
    fn();
    exit(0);
  }
  int first = wait(&st);
  if (first == dog) { // the test did not finish in time
    kill(worker);
    wait(0);
    return TIMED_OUT;
  }
  kill(dog);
  wait(0);
  return st;
}

static struct {
  const char *name;
  void (*fn)(void);
  int killed; // 1: passes if the kernel kills the child
} checks[] = {
  {"syscalls", syscalls, 0},
  {"roundtrip", roundtrip, 0},
  {"usercopy", usercopy, 0},
  {"fork", forkcopy, 0},
  {"exec", execswap, 0},
  {"execargs", execargs, 0},
  {"release", release, 0},
  {"secondchance", secondchance, 0},
  {"global", global, 0},
  {"concurrent", concurrent, 0},
  {"churn", churn, 0},
  {"forkswap", forkswap, 0},
  {"text/write cold", text_write_cold, 1},
  {"text/write warm", text_write_warm, 1},
  {"heap/exec cold", heap_exec_cold, 1},
  {"heap/exec warm", heap_exec_warm, 1},
};

int
main(int argc, char *argv[])
{
  int n = sizeof(checks) / sizeof(checks[0]), passed = 0;
  int from = 0, to = n - 1;

  // The program that the exec test runs after exec().
  if (argc == 3 && strcmp(argv[1], "__exec") == 0)
    exec_child(atoi(argv[2]));
  // The program that the execargs test runs after exec().
  if (argc == 3 && strcmp(argv[1], "__args") == 0)
    exit(strcmp(argv[2], EXECARG) == 0 ? 0 : 2);

  if (argc == 2) {
    from = to = atoi(argv[1]) - 1;
    if (from < 0 || from >= n) {
      printf("usage: swaptest [1-%d]\n", n);
      exit(1);
    }
  }

  // Each check runs in its own process, so one failure does not affect the next.
  for (int i = from; i <= to; i++) {
    int st = run_with_timeout(checks[i].fn);
    if (st == TIMED_OUT) {
      printf("%s : FAIL (no result after 60 seconds: the kernel is stuck or very slow)\n", checks[i].name);
    } else if (checks[i].killed) {
      if (st == -1) { // killed by the kernel, as it should be
        printf("%s : OK\n", checks[i].name);
        passed++;
      } else if (st != 1) { // 1: the child printed why it failed
        printf("%s : FAIL (unexpected exit status %d)\n", checks[i].name, st);
      }
    } else if (st == 0) {
      printf("%s : OK\n", checks[i].name);
      passed++;
    } else if (st != 1) { // 1: the child printed why it failed
      printf("%s : FAIL (killed by the kernel or unexpected exit status %d)\n", checks[i].name, st);
    }
  }
  printf("swaptest: %d/%d OK\n", passed, to - from + 1);
  exit(passed == to - from + 1 ? 0 : 1);
}
