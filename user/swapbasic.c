// swapbasic: basic tests for Project 3 (swapping).
//
//   $ swapbasic        run all tests, in the order you implement them
//   $ swapbasic 2      run only test 2
//
//   1 frames  frame table: nframes goes up when memory is allocated and
//             down when it is freed (no swapping needed yet)
//   2 swap    Clock, swap-out and swap-in: more pages than fit in memory
//             are swapped out and come back intact
//   3 wait    wait() stores the exit status in a swapped-out page
//   4 fork    fork() copies swapped-out pages, exit() frees frames and slots
//
// If the kernel panics with "sched locks" or "acquire", something sleeps or
// wakes others up while holding a spinlock (for example, swapread() or
// swapwrite() called while holding ftlock): see "Sleeping Safely".
// A test that gives no result for 60 seconds is reported as FAIL.
// If nothing is printed at all, the kernel itself is stuck (for example,
// Clock loops forever).
//
// These tests are not the grading tests. Passing them does not mean that
// your implementation is complete.
//
// Run with `make qemu CPUS=1`.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/param.h"
#include "kernel/riscv.h"
#include "user/user.h"

// More pages than can be in memory at once, but few enough to fit in swap.
#define NPAGES (MAXUSERFRAMES + MAXUSERFRAMES / 2)

static void
fail(const char *why)
{
  printf("FAIL (%s)\n", why);
  exit(1);
}

static void
getstat(struct swapstat *st)
{
  if (swapstat(st) != 0)
    fail("swapstat() did not return 0");
}

// Grow the heap by NPAGES pages and write a value into every page.
static char *
fill(int seed)
{
  char *base = sbrk(NPAGES * PGSIZE);
  if (base == SBRK_ERROR)
    fail("sbrk() failed");
  for (int i = 0; i < NPAGES; i++)
    *(int *)(base + i * PGSIZE) = seed + i;
  return base;
}

// Read every page back. Returns 0 if all values are right.
static int
check(char *base, int seed)
{
  for (int i = 0; i < NPAGES; i++)
    if (*(int *)(base + i * PGSIZE) != seed + i)
      return -1;
  return 0;
}

// Number of pages in [base, base + NPAGES pages) that are swapped out.
static int
nswapped(char *base)
{
  int n = 0;
  for (int i = 0; i < NPAGES; i++)
    if (isresident(base + i * PGSIZE) == 0)
      n++;
  return n;
}

// 1. nframes counts the frames in use.
static void
frames(void)
{
  struct swapstat before, grown, shrunk;
  int n = 64;

  getstat(&before);
  char *p = sbrk(n * PGSIZE);
  if (p == SBRK_ERROR)
    fail("sbrk() failed");
  for (int i = 0; i < n; i++)
    p[i * PGSIZE] = 1;
  getstat(&grown);
  if (grown.nframes < before.nframes + n)
    fail("nframes did not go up by 64 after allocating 64 pages");
  if (grown.nframes > MAXUSERFRAMES)
    fail("nframes is larger than MAXUSERFRAMES");

  if (sbrk(-n * PGSIZE) == SBRK_ERROR)
    fail("sbrk() shrink failed");
  getstat(&shrunk);
  if (shrunk.nframes > before.nframes + 2)
    fail("nframes did not go back down after sbrk() shrink");
}

// 2. Pages that do not fit in memory are swapped out and come back intact.
static void
swap(void)
{
  struct swapstat before, after;

  getstat(&before);
  char *base = fill(1000);
  if (nswapped(base) < NPAGES - MAXUSERFRAMES)
    fail("too few pages are swapped out (isresident)");
  getstat(&after);
  if (after.nswapout <= before.nswapout)
    fail("nswapout did not go up");
  if (after.nframes > MAXUSERFRAMES)
    fail("nframes is larger than MAXUSERFRAMES");

  if (check(base, 1000) != 0)
    fail("a page has wrong contents after it was swapped in");
  getstat(&after);
  if (after.nswapin <= before.nswapin)
    fail("nswapin did not go up");
}

// 3. The kernel writes into a swapped-out page for a system call.
static void
waitstatus(void)
{
  int pid = fork();
  if (pid < 0)
    fail("fork() failed");
  if (pid == 0)
    exit(7);

  char *base = fill(3000);
  int p = -1;
  for (int i = 0; i < NPAGES && p < 0; i++)
    if (isresident(base + i * PGSIZE) == 0)
      p = i;
  if (p < 0)
    fail("no page is swapped out (isresident)");

  int *status = (int *)(base + p * PGSIZE + 64);
  if (wait(status) != pid)
    fail("wait() into a swapped-out page failed");
  if (*status != 7)
    fail("wait() stored a wrong exit status");
  if (*(int *)(base + p * PGSIZE) != 3000 + p)
    fail("the rest of the page was lost when it was swapped in");
}

// 4. A child gets a copy of swapped-out pages; exit() frees them.
static void
forkexit(void)
{
  struct swapstat before, after;
  int st;

  char *base = fill(2000);
  if (nswapped(base) < NPAGES - MAXUSERFRAMES)
    fail("too few pages are swapped out (isresident)");
  getstat(&before);

  int pid = fork();
  if (pid < 0)
    fail("fork() failed");
  if (pid == 0)
    exit(check(base, 2000) == 0 ? 0 : 2);
  wait(&st);
  if (st != 0)
    fail("the child sees wrong contents");

  // Pages of other processes may move between memory and swap meanwhile,
  // so compare frames + slots.
  getstat(&after);
  if (after.nframes + after.nslots > before.nframes + before.nslots + 4)
    fail("frames or swap slots of the child are not freed when it exits");
  if (check(base, 2000) != 0)
    fail("the parent's pages changed");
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
} tests[] = {
  {"frames", frames},
  {"swap", swap},
  {"wait", waitstatus},
  {"fork", forkexit},
};

int
main(int argc, char *argv[])
{
  int n = sizeof(tests) / sizeof(tests[0]);
  int from = 0, to = n - 1, passed = 0;

  if (argc == 2) {
    from = to = atoi(argv[1]) - 1;
    if (from < 0 || from >= n) {
      printf("usage: swapbasic [1-%d]\n", n);
      exit(1);
    }
  }

  // Each test runs in its own process, with its own memory.
  for (int i = from; i <= to; i++) {
    printf("%d %s : ", i + 1, tests[i].name);
    int st = run_with_timeout(tests[i].fn);
    if (st == 0) {
      printf("OK\n");
      passed++;
    } else if (st == TIMED_OUT) {
      printf("FAIL (no result after 60 seconds: the kernel is stuck or very slow)\n");
    } else if (st != 1) {
      printf("FAIL (killed, exit status %d)\n", st);
    }
  }
  printf("swapbasic: %d/%d OK\n", passed, to - from + 1);
  exit(passed == to - from + 1 ? 0 : 1);
}
