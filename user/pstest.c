#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

// Matches enum procstate in kernel/proc.h
#define ST_UNUSED   0
#define ST_USED     1
#define ST_SLEEPING 2
#define ST_RUNNABLE 3
#define ST_RUNNING  4
#define ST_ZOMBIE   5

static struct pinfo procs[NPROC];
static struct pinfo small[3];
static int failures = 0;

static void
check(int cond, const char *msg)
{
  if (cond) {
    printf("[PASS] %s\n", msg);
  } else {
    printf("[FAIL] %s\n", msg);
    failures++;
  }
}

static struct pinfo *
find_proc(struct pinfo *arr, int n, int pid)
{
  for (int i = 0; i < n; i++) {
    if (arr[i].pid == pid)
      return &arr[i];
  }
  return 0;
}

static void
test_children_and_ps(void)
{
  int mypid = getpid();
  int c1, c2 = -1, c3, ps_pid;
  int pfd[2];
  int pipe_ok = 0;
  int alive = 0;

  printf("\n--- Test 1: fork children (SLEEPING + busy) & run ps ---\n");

  // Fork busy child FIRST so it sits before c1/c2 in proc[].
  // On CPUS=1, after a tick preempts c3 and runs wakeup(&ticks),
  // c1 gets a turn to return to SLEEPING before pstest/ps runs.
  c3 = fork();
  if (c3 == 0) {
    int start = uptime();
    while (uptime() - start < 200) {
      // stay CPU-bound; uptime() also lets kernel notice kill() quickly
    }
    exit(0);
  }
  check(c3 > 0, "fork busy child 3");
  if (c3 > 0)
    alive++;

  // Child 1: timer sleep via pause() (sleeps on &ticks)
  c1 = fork();
  if (c1 == 0) {
    pause(200);
    exit(0);
  }
  check(c1 > 0, "fork timer-sleeping child 1");
  if (c1 > 0)
    alive++;

  // Child 2: I/O sleep via pipe read() (never woken by timer ticks)
  if (pipe(pfd) == 0) {
    pipe_ok = 1;
    c2 = fork();
    if (c2 == 0) {
      char ch;
      close(pfd[1]);
      read(pfd[0], &ch, 1);
      close(pfd[0]);
      exit(0);
    }
  }
  check(c2 > 0, "fork pipe-sleeping child 2");
  if (c2 > 0)
    alive++;

  // Poll briefly until both sleeping children are in SLEEPING state
  // (avoids snapping right at the wakeup(&ticks) thundering-herd instant).
  int n = 0;
  struct pinfo *p1 = 0, *p2 = 0, *p3 = 0;
  int deadline = uptime() + 20;
  while (uptime() < deadline) {
    n = getprocs(procs, NPROC);
    if (n < 0)
      break;
    p1 = find_proc(procs, n, c1);
    p2 = find_proc(procs, n, c2);
    p3 = find_proc(procs, n, c3);
    if (p1 && p1->state == ST_SLEEPING &&
        p2 && p2->state == ST_SLEEPING &&
        p3 && (p3->state == ST_RUNNING || p3->state == ST_RUNNABLE))
      break;
  }

  check(n >= 6, "getprocs sees init, sh, pstest, and 3 children (>= 6)");

  struct pinfo *p_init = find_proc(procs, n, 1);
  check(p_init != 0 && p_init->ppid == 0, "init (PID 1) has PPID 0");

  check(p1 != 0 && p1->ppid == mypid && p1->state == ST_SLEEPING,
        "child 1 (pause) has correct PPID and state SLEEPING");

  check(p2 != 0 && p2->ppid == mypid && p2->state == ST_SLEEPING,
        "child 2 (pipe read) has correct PPID and state SLEEPING");

  check(p3 != 0 && p3->ppid == mypid &&
            (p3->state == ST_RUNNING || p3->state == ST_RUNNABLE),
        "child 3 (busy) has correct PPID and state RUNNING/RUNNABLE");

  printf("\nExpected parent PID=%d, busy=%d, sleeping=%d,%d:\n",
         mypid, c3, c1, c2);

  ps_pid = fork();
  if (ps_pid == 0) {
    if (pipe_ok) {
      close(pfd[0]);
      close(pfd[1]);
    }
    char *argv[] = {"ps", 0};
    exec("ps", argv);
    fprintf(2, "pstest: exec ps failed\n");
    exit(1);
  }
  if (ps_pid > 0)
    alive++;

  // Wait until ps finishes printing
  while (alive > 0) {
    int w = wait(0);
    if (w < 0)
      break;
    alive--;
    if (w == c1)
      c1 = -1;
    else if (w == c2)
      c2 = -1;
    else if (w == c3)
      c3 = -1;
    else if (w == ps_pid)
      break;
  }

  // Close pipe write-end so c2 gets EOF and exits cleanly; kill c1 & c3
  if (pipe_ok) {
    close(pfd[0]);
    close(pfd[1]);
  }
  if (c1 > 0)
    kill(c1);
  if (c2 > 0)
    kill(c2);
  if (c3 > 0)
    kill(c3);

  while (alive > 0) {
    if (wait(0) < 0)
      break;
    alive--;
  }
}
static void
test_zombie_lifecycle(void)
{
  printf("\n--- Test 2: ZOMBIE before wait(), UNUSED after wait() ---\n");

  int z = fork();
  if (z == 0)
    exit(0);

  pause(5); // Let child exit into ZOMBIE before we reap it

  int n = getprocs(procs, NPROC);
  struct pinfo *pz = find_proc(procs, n, z);
  check(pz != 0 && pz->state == ST_ZOMBIE && pz->ppid == getpid(),
        "exited child appears as ZOMBIE before wait()");

  wait(0);

  n = getprocs(procs, NPROC);
  check(find_proc(procs, n, z) == 0,
        "reaped child is UNUSED and excluded after wait()");
}

static void
test_max_bounds(void)
{
  printf("\n--- Test 3: max < count, max == 0, and max > count ---\n");

  int full = getprocs(procs, NPROC);
  check(full >= 3 && full < NPROC, "full getprocs count is valid (>= 3)");

  // Canary at index 2 verifies kernel does not write past max=2
  small[2].pid = 99999;
  int r2 = getprocs(small, 2);
  check(r2 == 2, "max=2 (< total) returns 2");
  check(small[2].pid == 99999, "max=2 does not overwrite buf[2]");

  int r1 = getprocs(small, 1);
  check(r1 == 1, "max=1 (< total) returns 1");

  int r0 = getprocs(small, 0);
  check(r0 == 0, "max=0 with valid buf returns 0");

  int big = getprocs(procs, 1000);
  check(big == full, "max=1000 (> NPROC) caps safely and matches full count");
}

static void
test_invalid_args(void)
{
  printf("\n--- Test 4: invalid arguments return -1 ---\n");

  check(getprocs(0, 10) == -1, "NULL buf with max=10 returns -1");
  check(getprocs(0, 0) == -1, "NULL buf with max=0 returns -1");
  check(getprocs(procs, -1) == -1, "negative max=-1 returns -1");
  check(getprocs((struct pinfo *)(uint64)0xdeadbeef000UL, 10) == -1,
        "unmapped high user address returns -1");
  check(getprocs((struct pinfo *)(uint64)0x100, 10) == -1,
        "read-only .text address (0x100) returns -1");
}

int
main(void)
{
  printf("Running Phase 1 (getprocs + ps) tests...\n");

  test_children_and_ps();
  test_zombie_lifecycle();
  test_max_bounds();
  test_invalid_args();

  printf("\n========================================\n");
  if (failures == 0) {
    printf("ALL TESTS PASSED!\n");
    exit(0);
  } else {
    printf("TESTS FAILED: %d failure(s)\n", failures);
    exit(1);
  }
}