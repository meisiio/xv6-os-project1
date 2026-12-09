#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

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

static void
print_ratio_x100(uint64 num, uint64 den)
{
  if (den == 0) {
    printf("inf");
    return;
  }
  uint64 r100 = (num * 100) / den;
  printf("%lu.", r100 / 100);
  uint64 frac = r100 % 100;
  if (frac < 10)
    printf("0");
  printf("%lu", frac);
}

static uint64
spin_until(int t_end)
{
  uint64 count = 0;
  while (uptime() < t_end) {
    for (volatile int k = 0; k < 200; k++) {
    }
    count++;
  }
  return count;
}

// Measure baseline single-core work over 20 ticks to distinguish CPUS=1 vs >=2.
static uint64
measure_baseline_20(void)
{
  int t_start = uptime() + 1;
  while (uptime() < t_start) {
  }
  return spin_until(t_start + 20);
}

// Test 1: Validate setnice(pid, nice) argument bounds and behavior.
static void
test_setnice_validation(void)
{
  printf("\n--- Test 1: setnice() validation ---\n");
  int me = getpid();

  check(setnice(0, 0) == -1, "setnice rejects pid=0");
  check(setnice(-1, 0) == -1, "setnice rejects negative pid");
  check(setnice(99999, 0) == -1, "setnice rejects nonexistent pid");
  check(setnice(me, -21) == -1, "setnice rejects nice=-21 (< -20)");
  check(setnice(me, 20) == -1, "setnice rejects nice=20 (> 19)");
  check(setnice(me, -100) == -1, "setnice rejects nice=-100");
  check(setnice(me, 100) == -1, "setnice rejects nice=100");

  check(setnice(me, -20) == 0, "setnice accepts nice=-20 (min)");
  check(setnice(me, 19) == 0, "setnice accepts nice=19 (max)");
  check(setnice(me, 5) == 0, "setnice accepts nice=5");
  check(setnice(me, 0) == 0, "setnice restores nice=0");
}

struct work_res {
  int pid;
  int nice;
  uint64 count;
};

// Test 2: Exact PDF example - two children with nice=0 (w=1024) vs nice=5 (w=335).
// Returns 1 if single-core contention was detected, 0 if multi-core (CPUS>=2).
static int
test_pair_nice0_vs_nice5(uint64 baseline_20)
{
  printf("\n--- Test 2: Pairwise nice=0 (w=1024) vs nice=5 (w=335) [120 ticks] ---\n");

  int pfd[2];
  if (pipe(pfd) < 0) {
    check(0, "pipe creation for pairwise test");
    return 1;
  }

  int t_start = uptime() + 4;
  int t_end = t_start + 120;
  int nices[2] = {0, 5};

  for (int i = 0; i < 2; i++) {
    int pid = fork();
    if (pid == 0) {
      close(pfd[0]);
      int me = getpid();
      setnice(me, nices[i]);
      while (uptime() < t_start) {
      }
      struct work_res r;
      r.pid = me;
      r.nice = nices[i];
      r.count = spin_until(t_end);
      write(pfd[1], &r, sizeof(r));
      close(pfd[1]);
      exit(0);
    }
  }

  close(pfd[1]);
  wait(0);
  wait(0);

  struct work_res res[2];
  int got = 0;
  while (got < 2) {
    int n = read(pfd[0], &res[got], sizeof(struct work_res));
    if (n != sizeof(struct work_res))
      break;
    got++;
  }
  close(pfd[0]);

  check(got == 2, "received counters from both pairwise children");
  uint64 w0 = 0, w5 = 0;
  for (int i = 0; i < got; i++) {
    printf("  pid=%d nice=%d count=%lu\n", res[i].pid, res[i].nice, res[i].count);
    if (res[i].nice == 0)
      w0 = res[i].count;
    else
      w5 = res[i].count;
  }

  printf("  Ratio nice=0 / nice=5 = ");
  print_ratio_x100(w0, w5);
  printf("x (theoretical weight ratio = 3.06x)\n");

  // Over 120 ticks (= 6 * 20 ticks), 1 core produces ~6*baseline_20 total work,
  // while >=2 cores produce ~12*baseline_20 total work.
  uint64 total = w0 + w5;
  int single_core = (total < baseline_20 * 9);

#ifdef SCHEDULER_CFS
  uint64 ratio100 = (w5 > 0) ? (w0 * 100 / w5) : 0;
  if (single_core) {
    check(ratio100 >= 220 && ratio100 <= 400,
          "CFS CPUS=1: nice=0 does ~3x work of nice=5 (within 2.20x..4.00x)");
  } else {
    check(w0 > 0 && w5 > 0,
          "CFS multi-core: 2 procs run on separate free cores (contention tested in Test 3)");
  }
#elif defined(SCHEDULER_RR)
  uint64 ratio100 = (w5 > 0) ? (w0 * 100 / w5) : 0;
  check(ratio100 >= 75 && ratio100 <= 135,
        "RR baseline: nice=0 and nice=5 get equal CPU (~1.0x, ignores nice)");
#else
  check(w0 > 0 && w5 > 0, "pairwise children completed");
#endif

  return single_core;
}

// Test 3: Contended 6-child test (2x nice=-5, 2x nice=0, 2x nice=5) over 150 ticks.
// Forces contention on BOTH CPUS=1 and CPUS=3!
static void
test_contended_six_children(void)
{
  printf("\n--- Test 3: 6 contended children (2x nice=-5, 2x nice=0, 2x nice=5) [150 ticks] ---\n");

  int pfd[2];
  if (pipe(pfd) < 0) {
    check(0, "pipe creation for 6-child test");
    return;
  }

  int nices[6] = {-5, -5, 0, 0, 5, 5};
  int t_start = uptime() + 5;
  int t_end = t_start + 150;

  for (int i = 0; i < 6; i++) {
    int pid = fork();
    if (pid == 0) {
      close(pfd[0]);
      int me = getpid();
      setnice(me, nices[i]);
      while (uptime() < t_start) {
      }
      struct work_res r;
      r.pid = me;
      r.nice = nices[i];
      r.count = spin_until(t_end);
      write(pfd[1], &r, sizeof(r));
      close(pfd[1]);
      exit(0);
    }
  }

  close(pfd[1]);
  for (int i = 0; i < 6; i++)
    wait(0);

  struct work_res res[6];
  int got = 0;
  while (got < 6) {
    int n = read(pfd[0], &res[got], sizeof(struct work_res));
    if (n != sizeof(struct work_res))
      break;
    got++;
  }
  close(pfd[0]);

  check(got == 6, "received counters from all 6 contended children");

  uint64 sum_m5 = 0, sum_0 = 0, sum_p5 = 0;
  for (int i = 0; i < got; i++) {
    printf("  pid=%d nice=%d count=%lu\n", res[i].pid, res[i].nice, res[i].count);
    if (res[i].nice == -5)
      sum_m5 += res[i].count;
    else if (res[i].nice == 0)
      sum_0 += res[i].count;
    else
      sum_p5 += res[i].count;
  }

  uint64 avg_m5 = sum_m5 / 2;
  uint64 avg_0 = sum_0 / 2;
  uint64 avg_p5 = sum_p5 / 2;

  printf("  Averages: nice=-5 -> %lu, nice=0 -> %lu, nice=5 -> %lu\n",
         avg_m5, avg_0, avg_p5);
  printf("  Ratios: (-5 / 0) = ");
  print_ratio_x100(avg_m5, avg_0);
  printf("x, (0 / 5) = ");
  print_ratio_x100(avg_0, avg_p5);
  printf("x, (-5 / 5) = ");
  print_ratio_x100(avg_m5, avg_p5);
  printf("x\n");

#ifdef SCHEDULER_CFS
  uint64 r_m5_0 = (avg_0 > 0) ? (avg_m5 * 100 / avg_0) : 0;
  uint64 r_0_p5 = (avg_p5 > 0) ? (avg_0 * 100 / avg_p5) : 0;

  check(avg_m5 > avg_0 && avg_0 > avg_p5,
        "CFS strict priority ordering: work(nice=-5) > work(nice=0) > work(nice=5)");
  check(r_m5_0 >= 180 && r_m5_0 <= 450,
        "CFS nice=-5 vs nice=0 ratio matches weight advantage (1.80x..4.50x)");
  check(r_0_p5 >= 200 && r_0_p5 <= 450,
        "CFS nice=0 vs nice=5 ratio matches ~3.06x weight ratio (2.00x..4.50x)");
#elif defined(SCHEDULER_RR)
  uint64 r_m5_0 = (avg_0 > 0) ? (avg_m5 * 100 / avg_0) : 0;
  uint64 r_0_p5 = (avg_p5 > 0) ? (avg_0 * 100 / avg_p5) : 0;

  check(r_m5_0 >= 70 && r_m5_0 <= 145 && r_0_p5 >= 70 && r_0_p5 <= 145,
        "RR gives roughly equal CPU to nice=-5, nice=0, and nice=5 (~1.0x)");
#else
  check(avg_m5 > 0 && avg_0 > 0 && avg_p5 > 0, "all 6 children completed");
#endif
}

#ifdef SCHEDULER_CFS
struct wake_res {
  int is_sleeper;
  uint64 phase2_work;
};

// Test 4 (CFS only): Verify min_vruntime wakeup clamping prevents a long-sleeping
// process from monopolizing the CPU after waking up.
static void
test_sleeper_min_vruntime(int single_core)
{
  printf("\n--- Test 4: CFS min_vruntime wakeup fairness [90 ticks] ---\n");

  int pfd[2];
  if (pipe(pfd) < 0) {
    check(0, "pipe creation for wakeup fairness test");
    return;
  }

  int num_runners = single_core ? 1 : 3;
  int t_start = uptime() + 4;
  int t_mid = t_start + 45;
  int t_end = t_mid + 45;

  // Continuous runners: run during [t_start, t_end], measure work in [t_mid, t_end]
  for (int i = 0; i < num_runners; i++) {
    int pid = fork();
    if (pid == 0) {
      close(pfd[0]);
      while (uptime() < t_start) {
      }
      spin_until(t_mid);
      struct wake_res r;
      r.is_sleeper = 0;
      r.phase2_work = spin_until(t_end);
      write(pfd[1], &r, sizeof(r));
      close(pfd[1]);
      exit(0);
    }
  }

  // Sleeper: sleeps through [t_start, t_mid], wakes at t_mid, competes in [t_mid, t_end]
  int spid = fork();
  if (spid == 0) {
    close(pfd[0]);
    while (uptime() < t_start) {
    }
    int rem = t_mid - uptime();
    if (rem > 0)
      pause(rem);
    struct wake_res r;
    r.is_sleeper = 1;
    r.phase2_work = spin_until(t_end);
    write(pfd[1], &r, sizeof(r));
    close(pfd[1]);
    exit(0);
  }

  close(pfd[1]);
  for (int i = 0; i < num_runners + 1; i++)
    wait(0);

  uint64 runner_sum = 0;
  int runner_cnt = 0;
  uint64 sleeper_work = 0;
  for (int i = 0; i < num_runners + 1; i++) {
    struct wake_res r;
    if (read(pfd[0], &r, sizeof(r)) != sizeof(r))
      break;
    if (r.is_sleeper) {
      sleeper_work = r.phase2_work;
    } else {
      runner_sum += r.phase2_work;
      runner_cnt++;
    }
  }
  close(pfd[0]);

  uint64 runner_avg = runner_cnt > 0 ? (runner_sum / (uint64)runner_cnt) : 0;
  printf("  Phase 2 [45 ticks]: sleeper=%lu, runner_avg=%lu, ratio=",
         sleeper_work, runner_avg);
  print_ratio_x100(sleeper_work, runner_avg);
  printf("x (expected ~1.00x with min_vruntime clamp)\n");

  uint64 ratio100 = (runner_avg > 0) ? (sleeper_work * 100 / runner_avg) : 0;
  check(runner_cnt == num_runners && ratio100 >= 55 && ratio100 <= 170,
        "waking sleeper shares CPU fairly (~1.0x) instead of hogging CPU");
}
#endif

int
main(void)
{
#ifdef SCHEDULER_CFS
  printf("Running Phase 3 (CFS) tests [SCHEDULER=CFS]...\n");
#elif defined(SCHEDULER_RR)
  printf("Running Phase 3 (CFS comparison) tests [SCHEDULER=RR]...\n");
#else
  printf("Running Phase 3 (CFS comparison) tests [SCHEDULER=MLFQ]...\n");
#endif

  test_setnice_validation();
  uint64 baseline_20 = measure_baseline_20();
  int single_core = test_pair_nice0_vs_nice5(baseline_20);
  test_contended_six_children();
#ifdef SCHEDULER_CFS
  test_sleeper_min_vruntime(single_core);
#else
  (void)single_core;
#endif

  printf("\n========================================\n");
  if (failures == 0) {
    printf("ALL CFS TESTS PASSED!\n");
    exit(0);
  } else {
    printf("CFS TESTS FAILED: %d failure(s)\n", failures);
    exit(1);
  }
}
