#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

static void
run_ps(void)
{
  int pid = fork();
  if (pid == 0) {
    char *argv[] = {"ps", 0};
    exec("ps", argv);
    fprintf(2, "mlfqtest: exec ps failed\n");
    exit(1);
  }
  if (pid > 0)
    wait(0);
}

#ifdef SCHEDULER_MLFQ

#define ST_UNUSED   0
#define ST_USED     1
#define ST_SLEEPING 2
#define ST_RUNNABLE 3
#define ST_RUNNING  4
#define ST_ZOMBIE   5

// Kept in .bss (not on the 4 KB user stack).
static struct pinfo procs[NPROC];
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

static struct pinfo *
find_proc_by_name(struct pinfo *arr, int n, const char *name)
{
  for (int i = 0; i < n; i++) {
    if (strcmp(arr[i].name, name) == 0)
      return &arr[i];
  }
  return 0;
}

static void
burn_ticks(int duration)
{
  int start = uptime();
  while (uptime() - start < duration) {
    for (volatile int k = 0; k < 500; k++) {
    }
  }
}

static void
sleep_until(int target_tick)
{
  int rem = target_tick - uptime();
  if (rem > 0)
    pause(rem);
}

// Test 1: Initial queues (init/sh in Q1, new procs in Q3), defaults & setburst.
static void
test_initial_queues_and_setburst(void)
{
  printf("\n--- Test 1: Initial queues, defaults, setburst() & ps ---\n");

  int mypid = getpid();
  int n = getprocs(procs, NPROC);
  check(n >= 3, "getprocs returns at least init, sh, and mlfqtest");

  struct pinfo *p_init = find_proc(procs, n, 1);
  struct pinfo *p_sh = find_proc_by_name(procs, n, "sh");
  struct pinfo *p_self = find_proc(procs, n, mypid);

  check(p_init != 0 && p_init->queue == MLFQ_Q_RR,
        "init (PID 1) is in Queue 1 (RR)");
  check(p_sh != 0 && p_sh->queue == MLFQ_Q_RR,
        "sh is in Queue 1 (RR)");
  check(p_self != 0 && p_self->queue == MLFQ_Q_FCFS,
        "new process (mlfqtest) starts in Queue 3 (FCFS)");
  check(p_self != 0 && p_self->burst_time == DEFAULT_BURST &&
            p_self->confidence == DEFAULT_CONF,
        "new process has default burst_time=2 and confidence=50");

  // Validate setburst() argument checking
  check(setburst(-1, 5, 50) == -1, "setburst rejects negative pid");
  check(setburst(0, 0, 50) == -1, "setburst rejects burst_time=0");
  check(setburst(0, -3, 50) == -1, "setburst rejects negative burst_time");
  check(setburst(0, 5, -1) == -1, "setburst rejects confidence=-1");
  check(setburst(0, 5, 101) == -1, "setburst rejects confidence=101");
  check(setburst(99999, 5, 50) == -1, "setburst rejects nonexistent pid");

  check(setburst(0, 7, 85) == 0, "setburst(0, 7, 85) succeeds");
  n = getprocs(procs, NPROC);
  p_self = find_proc(procs, n, mypid);
  check(p_self != 0 && p_self->burst_time == 7 && p_self->confidence == 85,
        "getprocs reflects updated burst_time=7 and confidence=85");
  check(setburst(0, DEFAULT_BURST, DEFAULT_CONF) == 0,
        "setburst restores defaults (2, 50)");

  printf("\nSnapshot via ps (init/sh in Q1, mlfqtest/ps in Q3):\n");
  run_ps();
}

// Test 2: Queue 3 FCFS non-preemption and ordering by last queue entry time.
// Returns 1 if single-core serialization was detected, 0 if multi-core parallel.
static int
test_q3_fcfs(void)
{
  printf("\n--- Test 2: Queue 3 non-preemptive FCFS & re-entry ordering ---\n");

  int pfd[2];
  if (pipe(pfd) < 0) {
    check(0, "pipe creation for FCFS test");
    return 0;
  }

  // Subtest 2a: Two CPU-bound Q3 processes (A entered before B).
  int t0 = uptime();
  int a = fork();
  if (a == 0) {
    close(pfd[0]);
    char c = 'A';
    write(pfd[1], &c, 1);
    burn_ticks(15);
    c = 'a';
    write(pfd[1], &c, 1);
    close(pfd[1]);
    exit(0);
  }
  int b = fork();
  if (b == 0) {
    close(pfd[0]);
    char c = 'B';
    write(pfd[1], &c, 1);
    burn_ticks(15);
    c = 'b';
    write(pfd[1], &c, 1);
    close(pfd[1]);
    exit(0);
  }

  close(pfd[1]);
  wait(0);
  wait(0);
  int elapsed = uptime() - t0;

  char trace[8];
  int r = read(pfd[0], trace, 4);
  close(pfd[0]);
  trace[r > 0 ? r : 0] = '\0';

  printf("FCFS 2a trace=\"%s\" elapsed=%d ticks\n", trace, elapsed);
  int single_core = (elapsed >= 25);
  if (single_core) {
    check(r == 4 && strcmp(trace, "AaBb") == 0,
          "CPUS=1 Q3 FCFS runs A to completion before B without preemption");
  } else {
    check(r == 4, "Multi-core Q3 FCFS: both children completed cleanly");
  }

  // Subtest 2b: Re-entry tick beats creation time.
  // Early (smaller PID) sleeps 6 ticks; Late enters Q3 at t+2 while Blocker
  // holds CPU from t+2..t+16; Early wakes at t+6 (> t+2). Late must run first.
  if (pipe(pfd) < 0) {
    check(0, "pipe creation for FCFS re-entry test");
    return single_core;
  }

  int early = fork();
  if (early == 0) {
    close(pfd[0]);
    pause(6);
    char c = 'E';
    write(pfd[1], &c, 1);
    burn_ticks(4);
    c = 'e';
    write(pfd[1], &c, 1);
    close(pfd[1]);
    exit(0);
  }

  // Give Early time to enter pause(6)
  pause(2);

  int blocker = fork();
  if (blocker == 0) {
    close(pfd[0]);
    char c = 'X';
    write(pfd[1], &c, 1);
    burn_ticks(14);
    c = 'x';
    write(pfd[1], &c, 1);
    close(pfd[1]);
    exit(0);
  }

  int late = fork();
  if (late == 0) {
    close(pfd[0]);
    char c = 'L';
    write(pfd[1], &c, 1);
    burn_ticks(4);
    c = 'l';
    write(pfd[1], &c, 1);
    close(pfd[1]);
    exit(0);
  }

  close(pfd[1]);
  wait(0);
  wait(0);
  wait(0);

  char trace2[12];
  int r2 = read(pfd[0], trace2, 6);
  close(pfd[0]);
  trace2[r2 > 0 ? r2 : 0] = '\0';

  printf("FCFS 2b re-entry trace=\"%s\" (early pid=%d, late pid=%d)\n",
         trace2, early, late);
  if (single_core) {
    check(r2 == 6 && strcmp(trace2, "XxLlEe") == 0,
          "CPUS=1 Q3 FCFS orders by last queue-entry tick (Late before re-entered Early)");
  } else {
    check(r2 == 6, "Multi-core Q3 re-entry test: all 3 children completed cleanly");
  }

  return single_core;
}

struct sjf_result {
  int pid;
  int is_short;
  int queue_at_start;
  uint64 work;
};

struct q1_result {
  int pid;
  int queue_observed;
  int turns;
  int total_streak_ticks;
  int max_streak;
  int saw_sleeper_q3;
  int saw_sleeper_wait0;
};

// Test 3 & 4 combined:
// - Q3 -> Q2 aging after AGING_TICKS (800 ticks) while RUNNABLE
// - SLEEPING child does NOT accumulate wait_time and stays in Q3
// - Q2 approx. SJF: short burst (burst=2, conf=90) runs significantly more
//   than long burst (burst=20, conf=90)
// - Q2 -> Q1 aging after another AGING_TICKS (800 ticks)
// - Q1 Round Robin enforces RR_QUANTUM (5 ticks)
static void
test_aging_sjf_and_q1_rr(int single_core)
{
  printf("\n--- Test 3 & 4: Aging (Q3->Q2->Q1), Q2 SJF, and Q1 RR quantum ---\n");
  printf("Note: AGING_TICKS=%d (~%ds per promotion stage); please wait...\n",
         AGING_TICKS, AGING_TICKS / 10);

  int sleep_pipe[2];
  int sjf_pipe[2];
  int q1_pipe[2];
  if (pipe(sleep_pipe) < 0 || pipe(sjf_pipe) < 0 || pipe(q1_pipe) < 0) {
    check(0, "pipe creation for aging/SJF/RR tests");
    return;
  }

  // Child S: stays truly SLEEPING on pipe read throughout aging.
  int sleeper = fork();
  if (sleeper == 0) {
    char ch;
    close(sleep_pipe[1]);
    close(sjf_pipe[0]);
    close(sjf_pipe[1]);
    close(q1_pipe[0]);
    close(q1_pipe[1]);
    read(sleep_pipe[0], &ch, 1);
    close(sleep_pipe[0]);
    exit(0);
  }
  // Let sleeper enter read() and go SLEEPING
  pause(2);

  int num_hogs = single_core ? 1 : 3;
  int base = uptime();

  // Stage A: num_hogs Q3 hogs occupy all CPUs so 6 workers starve in Q3 for
  // >= 800 ticks and age up to Q2.
  int t_hog_end = base + AGING_TICKS + 25;
  int t_sjf_start = base + AGING_TICKS + 35;
  int t_sjf_end = t_sjf_start + 100;

  // Stage B: num_hogs Q2 hogs (burst=1, conf=100) occupy all CPUs so 2 Q1
  // candidates (burst=100, conf=50) starve in Q2 for >= 800 ticks and age to Q1.
  int t_q2hog_start = t_sjf_end + 20;
  int t_cand_start = t_q2hog_start + 3;
  int t_q2hog_end = t_cand_start + AGING_TICKS + 40;
  int t_rr_start = t_cand_start + AGING_TICKS + 20;
  int t_rr_end = t_rr_start + 60;

  for (int i = 0; i < num_hogs; i++) {
    int h = fork();
    if (h == 0) {
      close(sleep_pipe[0]);
      close(sleep_pipe[1]);
      close(sjf_pipe[0]);
      close(sjf_pipe[1]);
      close(q1_pipe[0]);
      close(q1_pipe[1]);
      setburst(0, 100, 0);
      while (uptime() < t_hog_end) {
        for (volatile int k = 0; k < 500; k++) {
        }
      }
      exit(0);
    }
  }

  // Spawn 6 workers: 1 short (burst=2, conf=90) and 5 long (burst=20, conf=90).
  for (int i = 0; i < 6; i++) {
    int w = fork();
    if (w == 0) {
      int me = getpid();
      int is_short = (i == 0);
      close(sleep_pipe[0]);
      close(sleep_pipe[1]);
      close(sjf_pipe[0]);
      close(q1_pipe[0]);

      if (is_short)
        setburst(0, 2, 90);
      else
        setburst(0, 20, 90);

      // Spin RUNNABLE until SJF window (during Stage A, hogs keep us waiting
      // in Q3 for >= 800 ticks until we promote to Q2).
      while (uptime() < t_sjf_start) {
      }
      if (is_short)
        printf("  [progress] Stage A complete (Q3->Q2); running Q2 SJF window...\n");

      // Snapshot our queue at start of SJF window (uses .bss procs[], not stack)
      int q_start = -1;
      int cnt = getprocs(procs, NPROC);
      struct pinfo *me_info = find_proc(procs, cnt, me);
      if (me_info)
        q_start = me_info->queue;

      // Compete in Queue 2 SJF for 100 ticks
      uint64 work = 0;
      while (uptime() < t_sjf_end) {
        for (volatile int k = 0; k < 200; k++) {
        }
        work++;
      }

      struct sjf_result res;
      res.pid = me;
      res.is_short = is_short;
      res.queue_at_start = q_start;
      res.work = work;
      write(sjf_pipe[1], &res, sizeof(res));
      close(sjf_pipe[1]);

      // Cleanly synchronize transition into Stage B (Q2 -> Q1 aging):
      // num_hogs workers become Q2 hogs; workers 3 and 4 become Q1 candidates;
      // remaining workers exit so they don't interfere.
      if (i < num_hogs) {
        setburst(0, 1, 100);
        close(q1_pipe[1]);
        sleep_until(t_q2hog_start);
        while (uptime() < t_q2hog_end) {
          for (volatile int k = 0; k < 500; k++) {
          }
        }
        exit(0);
      } else if (i == 3 || i == 4) {
        setburst(0, 100, 50);
        // Sleep until just after Q2 hogs are already spinning on all CPUs.
        sleep_until(t_cand_start);
        // Now stay RUNNABLE in Q2 until promoted to Q1 (~800 ticks later).
        while (uptime() < t_rr_start) {
        }
        if (i == 3)
          printf("  [progress] Stage B complete (Q2->Q1); measuring Q1 RR quantum...\n");

        struct q1_result qr;
        qr.pid = me;
        qr.queue_observed = -1;
        qr.turns = 0;
        qr.total_streak_ticks = 0;
        qr.max_streak = 0;
        qr.saw_sleeper_q3 = 0;
        qr.saw_sleeper_wait0 = 0;

        cnt = getprocs(procs, NPROC);
        me_info = find_proc(procs, cnt, me);
        if (me_info)
          qr.queue_observed = me_info->queue;
        struct pinfo *sl_info = find_proc(procs, cnt, sleeper);
        if (sl_info) {
          qr.saw_sleeper_q3 = (sl_info->queue == MLFQ_Q_FCFS &&
                               sl_info->state == ST_SLEEPING);
          qr.saw_sleeper_wait0 = (sl_info->wait_time == 0);
        }

        // Measure Queue 1 RR quantum streaks over [t_rr_start, t_rr_end]
        int prev_t = uptime();
        int cur_streak = 1;
        while (1) {
          int now = uptime();
          if (now >= t_rr_end)
            break;
          int diff = now - prev_t;
          if (diff == 1) {
            cur_streak++;
            prev_t = now;
          } else if (diff >= 2) {
            qr.turns++;
            qr.total_streak_ticks += cur_streak;
            if (cur_streak > qr.max_streak)
              qr.max_streak = cur_streak;
            cur_streak = 1;
            prev_t = now;
          }
        }

        write(q1_pipe[1], &qr, sizeof(qr));
        close(q1_pipe[1]);
        exit(0);
      } else {
        close(q1_pipe[1]);
        exit(0);
      }
    }
  }

  close(sjf_pipe[1]);
  close(q1_pipe[1]);

  // Wait for num_hogs Q3 hogs + 6 workers (sleeper remains alive)
  for (int i = 0; i < num_hogs + 6; i++)
    wait(0);

  // Read all 6 SJF results
  struct sjf_result sres[6];
  int sjf_got = 0;
  while (sjf_got < 6) {
    int nread = read(sjf_pipe[0], &sres[sjf_got], sizeof(struct sjf_result));
    if (nread != sizeof(struct sjf_result))
      break;
    sjf_got++;
  }
  close(sjf_pipe[0]);

  // Read 2 Q1 results
  struct q1_result qres[2];
  int q1_got = 0;
  while (q1_got < 2) {
    int nread = read(q1_pipe[0], &qres[q1_got], sizeof(struct q1_result));
    if (nread != sizeof(struct q1_result))
      break;
    q1_got++;
  }
  close(q1_pipe[0]);

  // Verify sleeper STILL in Queue 3 with wait_time == 0 before waking it
  int n = getprocs(procs, NPROC);
  struct pinfo *p_sleep = find_proc(procs, n, sleeper);
  printf("\nSnapshot after aging (sleeper pid=%d still in Q3):\n", sleeper);
  run_ps();

  // Wake and reap sleeper
  close(sleep_pipe[0]);
  close(sleep_pipe[1]);
  wait(0);

  // --- Evaluate Test 3 assertions (Q3->Q2 aging, sleeper, Q2 SJF) ---
  check(sjf_got == 6, "received results from all 6 SJF workers");

  int all_in_q2 = (sjf_got == 6);
  uint64 short_work = 0;
  uint64 long_work_sum = 0;
  int long_count = 0;

  printf("\nQueue 2 SJF work summary (burst=2 conf=90 vs burst=20 conf=90):\n");
  for (int i = 0; i < sjf_got; i++) {
    printf("  pid=%d role=%s queue=%d work=%lu\n",
           sres[i].pid, sres[i].is_short ? "SHORT(b=2)" : "LONG(b=20)",
           sres[i].queue_at_start, sres[i].work);
    if (sres[i].queue_at_start != MLFQ_Q_SJF)
      all_in_q2 = 0;
    if (sres[i].is_short) {
      short_work = sres[i].work;
    } else {
      long_work_sum += sres[i].work;
      long_count++;
    }
  }
  uint64 long_avg = long_count > 0 ? (long_work_sum / (uint64)long_count) : 0;
  printf("  SHORT work=%lu, LONG avg=%lu\n", short_work, long_avg);

  check(all_in_q2,
        "all 6 starved Q3 workers promoted to Queue 2 after 800 ticks");
  check(p_sleep != 0 && p_sleep->state == ST_SLEEPING &&
            p_sleep->queue == MLFQ_Q_FCFS && p_sleep->wait_time == 0,
        "SLEEPING child did NOT accumulate wait_time and stayed in Queue 3");
  check(long_count == 5 && short_work > long_avg &&
            short_work * 10 >= long_avg * 15,
        "Q2 approx. SJF gives short-burst process significantly more CPU (>= 1.5x avg long)");

  // --- Evaluate Test 4 assertions (Q2->Q1 aging & Q1 RR_QUANTUM) ---
  check(q1_got == 2, "received results from both Q1 candidates");
  int both_in_q1 = (q1_got == 2);
  int sleeper_ok_during_q1 = (q1_got == 2);
  int total_turns = 0;
  int total_streak = 0;

  printf("\nQueue 1 Aging & RR Quantum summary (RR_QUANTUM=%d):\n", RR_QUANTUM);
  for (int i = 0; i < q1_got; i++) {
    int avg_q = qres[i].turns > 0
                    ? (qres[i].total_streak_ticks / qres[i].turns)
                    : 0;
    printf("  pid=%d queue=%d turns=%d total_streak=%d avg_quantum=%d max_streak=%d\n",
           qres[i].pid, qres[i].queue_observed, qres[i].turns,
           qres[i].total_streak_ticks, avg_q, qres[i].max_streak);
    if (qres[i].queue_observed != MLFQ_Q_RR)
      both_in_q1 = 0;
    if (!qres[i].saw_sleeper_q3 || !qres[i].saw_sleeper_wait0)
      sleeper_ok_during_q1 = 0;
    total_turns += qres[i].turns;
    total_streak += qres[i].total_streak_ticks;
  }

  check(both_in_q1,
        "starved Q2 candidates promoted to Queue 1 (RR) after 800 more ticks");
  check(sleeper_ok_during_q1,
        "SLEEPING child remained in Q3 with wait_time=0 even after 1600+ ticks");

  if (single_core) {
    int avg10 = total_turns > 0 ? (total_streak * 10 / total_turns) : 0;
    printf("  CPUS=1 measured Q1 quantum = %d.%d ticks (expected ~%d.0)\n",
           avg10 / 10, avg10 % 10, RR_QUANTUM);
    check(total_turns >= 6 && avg10 >= (RR_QUANTUM - 1) * 10 &&
              avg10 <= (RR_QUANTUM + 1) * 10,
          "CPUS=1 Queue 1 RR enforces ~5-tick quantum (RR_QUANTUM=5)");
  } else {
    check(both_in_q1,
          "Multi-core Queue 1 RR: both promoted candidates ran cleanly in Q1");
  }
}

#endif // SCHEDULER_MLFQ

int
main(void)
{
  printf("Running Phase 2 (MLFQ Scheduler) tests...\n");
#ifndef SCHEDULER_MLFQ
  printf("NOTE: Kernel was NOT compiled with SCHEDULER=MLFQ.\n");
  printf("Rebuild with: make clean && make qemu SCHEDULER=MLFQ CPUS=1\n");
  run_ps();
  exit(0);
#else
  test_initial_queues_and_setburst();
  int single_core = test_q3_fcfs();
  test_aging_sjf_and_q1_rr(single_core);

  printf("\n========================================\n");
  if (failures == 0) {
    printf("ALL MLFQ TESTS PASSED!\n");
    exit(0);
  } else {
    printf("MLFQ TESTS FAILED: %d failure(s)\n", failures);
    exit(1);
  }
#endif
}
