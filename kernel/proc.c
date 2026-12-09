#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "pinfo.h"
#include "defs.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

#ifdef SCHEDULER_MLFQ
// LCG PRNG for Queue 2 probabilistic SJF.
// Hull-Dobell full-period (m = 2^32) constants (Numerical Recipes / Knuth):
//   a = 1664525 (a - 1 divisible by 4), c = 1013904223 (odd => gcd(c, m) = 1).
static struct spinlock lcg_lock;
static uint32 lcg_state = 123456789U;

// Round Robin cursor: last proc[] index dispatched in Queue 1.
static int rr_last_idx = 0;

// Monotonic tie-breaker for FCFS processes entering Queue 3 on the same tick.
static uint64 mlfq_enter_seq = 1;

static uint
mlfq_ticks(void)
{
  return __atomic_load_n(&ticks, __ATOMIC_RELAXED);
}

static uint64
mlfq_next_seq(void)
{
  return __atomic_fetch_add(&mlfq_enter_seq, 1, __ATOMIC_RELAXED);
}

// Generate a pseudo-random integer in [0, 99] using the kernel LCG.
// Uses upper bits to avoid low-bit periodicity of power-of-2 modulus LCGs.
static int
mlfq_rand100(void)
{
  uint32 s;

  acquire(&lcg_lock);
  lcg_state = lcg_state * 1664525U + 1013904223U;
  s = lcg_state;
  release(&lcg_lock);

  return (int)((s >> 16) % 100U);
}

// Check whether any RUNNABLE process sits in a strictly higher-priority queue
// (smaller queue number) than q.
static int
mlfq_has_higher_runnable(int q)
{
  struct proc *p;
  int higher = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue < q) {
      higher = 1;
      release(&p->lock);
      break;
    }
    release(&p->lock);
  }
  return higher;
}

struct sjf_cand {
  int burst;
  short idx;
  short conf;
};
#endif

// Official Linux prio_to_weight table for nice values -20..19
// (nice 0 => 1024; each +1 step reduces weight by ~20%, factor ~1.25).
static const uint64 cfs_prio_to_weight[40] = {
  /* -20 */ 88761, 71755, 56483, 46273, 36291,
  /* -15 */ 29154, 23254, 18705, 14949, 11916,
  /* -10 */  9548,  7620,  6100,  4904,  3906,
  /*  -5 */  3121,  2501,  1991,  1586,  1277,
  /*   0 */  1024,   820,   655,   526,   423,
  /*   5 */   335,   272,   215,   172,   137,
  /*  10 */   110,    87,    70,    56,    45,
  /*  15 */    36,    29,    23,    18,    15,
};

static uint64
cfs_weight_for_nice(int nice)
{
  if (nice < CFS_MIN_NICE)
    nice = CFS_MIN_NICE;
  if (nice > CFS_MAX_NICE)
    nice = CFS_MAX_NICE;
  return cfs_prio_to_weight[nice - CFS_MIN_NICE];
}

#ifdef SCHEDULER_CFS
// Compute the minimum vruntime across all RUNNABLE or RUNNING processes.
// Caller must NOT hold any p->lock.
static uint64
cfs_min_vruntime(void)
{
  struct proc *p;
  uint64 min_vr = 0;
  int found = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING) {
      if (!found || p->vruntime < min_vr) {
        min_vr = p->vruntime;
        found = 1;
      }
    }
    release(&p->lock);
  }
  return found ? min_vr : 0;
}

// Sum weights of all RUNNABLE or RUNNING processes.
// Caller must NOT hold any p->lock.
static uint64
cfs_total_weight(void)
{
  struct proc *p;
  uint64 total = 0;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING) {
      total += (p->weight > 0) ? p->weight : CFS_NICE_0_WEIGHT;
    }
    release(&p->lock);
  }
  return total;
}
#endif

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHEDULER_MLFQ
  initlock(&lcg_lock, "lcg");
  lcg_state = 123456789U ^ (uint32)r_time();
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;
#ifdef SCHEDULER_MLFQ
  p->queue = (p->pid == 1) ? MLFQ_Q_RR : MLFQ_Q_FCFS;
  p->queue_enter_tick = mlfq_ticks();
  p->queue_enter_seq = mlfq_next_seq();
#else
  p->queue = MLFQ_Q_RR;
  p->queue_enter_tick = 0;
  p->queue_enter_seq = 0;
#endif
  p->wait_time = 0;
  p->burst_time = DEFAULT_BURST;
  p->confidence = DEFAULT_CONF;
  p->quantum_ticks = 0;
  p->nice = 0;
  p->weight = cfs_weight_for_nice(0);
  p->vruntime = 0;
  p->cfs_slice = CFS_MIN_GRANULARITY;
  p->cfs_ticks = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->queue = 0;
  p->queue_enter_tick = 0;
  p->queue_enter_seq = 0;
  p->wait_time = 0;
  p->burst_time = 0;
  p->confidence = 0;
  p->quantum_ticks = 0;
  p->nice = 0;
  p->weight = 0;
  p->vruntime = 0;
  p->cfs_slice = 0;
  p->cfs_ticks = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

#ifdef SCHEDULER_MLFQ
  p->queue = MLFQ_Q_RR;
  p->queue_enter_tick = mlfq_ticks();
  p->queue_enter_seq = mlfq_next_seq();
  p->wait_time = 0;
  p->quantum_ticks = 0;
#endif
  p->state = RUNNABLE;

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

#ifdef SCHEDULER_CFS
  uint64 min_vr = cfs_min_vruntime();
#endif
  acquire(&np->lock);
#ifdef SCHEDULER_MLFQ
  np->queue_enter_tick = mlfq_ticks();
  np->queue_enter_seq = mlfq_next_seq();
  np->wait_time = 0;
  np->quantum_ticks = 0;
#elif defined(SCHEDULER_CFS)
  if (np->vruntime < min_vr)
    np->vruntime = min_vr;
  np->cfs_ticks = 0;
#endif
  np->state = RUNNABLE;
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

#ifdef SCHEDULER_MLFQ
  struct sjf_cand cand[NPROC];

  c->proc = 0;
  for (;;) {
    // Enable interrupts briefly to avoid deadlock if all processes wait,
    // then disable before scanning/wfi.
    intr_on();
    intr_off();

    int found = 0;
    int saw_runnable = 0;

    // --- Queue 1 (Highest priority): Round Robin (RR_QUANTUM ticks) ---
    int start = (__atomic_load_n(&rr_last_idx, __ATOMIC_RELAXED) + 1) % NPROC;
    for (int i = 0; i < NPROC; i++) {
      int idx = (start + i) % NPROC;
      p = &proc[idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == MLFQ_Q_RR) {
        __atomic_store_n(&rr_last_idx, idx, __ATOMIC_RELAXED);
        p->state = RUNNING;
        p->wait_time = 0;
        p->quantum_ticks = 0;
        c->proc = p;
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
        release(&p->lock);
        break;
      }
      release(&p->lock);
    }
    if (found)
      continue;

    // --- Queue 2 (Middle priority): Approximate SJF with LCG ---
    int ncand = 0;
    for (int idx = 0; idx < NPROC; idx++) {
      p = &proc[idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == MLFQ_Q_SJF) {
        cand[ncand].burst = p->burst_time;
        cand[ncand].idx = (short)idx;
        cand[ncand].conf = (short)p->confidence;
        ncand++;
      }
      release(&p->lock);
    }
    if (ncand > 0) {
      saw_runnable = 1;
      // Sort candidates by ascending burst_time (stable insertion sort).
      for (int i = 1; i < ncand; i++) {
        struct sjf_cand key = cand[i];
        int j = i - 1;
        while (j >= 0 && cand[j].burst > key.burst) {
          cand[j + 1] = cand[j];
          j--;
        }
        cand[j + 1] = key;
      }

      for (int i = 0; i < ncand; i++) {
        if (i < ncand - 1) {
          int r = mlfq_rand100();
          if (r > cand[i].conf)
            continue;
        }
        p = &proc[cand[i].idx];
        acquire(&p->lock);
        if (p->state == RUNNABLE && p->queue == MLFQ_Q_SJF) {
          p->state = RUNNING;
          p->wait_time = 0;
          p->quantum_ticks = 0;
          c->proc = p;
          swtch(&c->context, &p->context);

          mycpu()->intena = 0;
          c->proc = 0;
          found = 1;
          release(&p->lock);
          break;
        }
        release(&p->lock);
      }

      // Multi-core fallback: if the chosen candidate was claimed by another CPU,
      // try any remaining RUNNABLE Queue 2 candidate before falling through.
      if (!found) {
        for (int i = 0; i < ncand; i++) {
          p = &proc[cand[i].idx];
          acquire(&p->lock);
          if (p->state == RUNNABLE && p->queue == MLFQ_Q_SJF) {
            p->state = RUNNING;
            p->wait_time = 0;
            p->quantum_ticks = 0;
            c->proc = p;
            swtch(&c->context, &p->context);

            mycpu()->intena = 0;
            c->proc = 0;
            found = 1;
            release(&p->lock);
            break;
          }
          release(&p->lock);
        }
      }
      if (found)
        continue;
    }

    // --- Queue 3 (Lowest priority): Non-preemptive FCFS ---
    int best_idx = -1;
    uint best_tick = 0;
    uint64 best_seq = 0;
    for (int idx = 0; idx < NPROC; idx++) {
      p = &proc[idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == MLFQ_Q_FCFS) {
        if (best_idx < 0 ||
            (int)(p->queue_enter_tick - best_tick) < 0 ||
            (p->queue_enter_tick == best_tick &&
             p->queue_enter_seq < best_seq)) {
          best_idx = idx;
          best_tick = p->queue_enter_tick;
          best_seq = p->queue_enter_seq;
        }
      }
      release(&p->lock);
    }
    if (best_idx >= 0) {
      saw_runnable = 1;
      p = &proc[best_idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->queue == MLFQ_Q_FCFS) {
        p->state = RUNNING;
        p->wait_time = 0;
        p->quantum_ticks = 0;
        c->proc = p;
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
      if (found)
        continue;
    }

    if (!found && !saw_runnable) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
#elif defined(SCHEDULER_CFS)
  c->proc = 0;
  for (;;) {
    intr_on();
    intr_off();

    int best_idx = -1;
    uint64 best_vr = 0;
    int best_pid = 0;
    uint64 total_weight = 0;
    int saw_runnable = 0;
    int found = 0;

    // Linear scan for RUNNABLE process with lowest vruntime (tie-break: lowest pid)
    // while accumulating total active weight for dynamic slice calculation.
    for (int idx = 0; idx < NPROC; idx++) {
      p = &proc[idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE || p->state == RUNNING) {
        total_weight += (p->weight > 0) ? p->weight : CFS_NICE_0_WEIGHT;
      }
      if (p->state == RUNNABLE) {
        saw_runnable = 1;
        if (best_idx < 0 ||
            p->vruntime < best_vr ||
            (p->vruntime == best_vr && p->pid < best_pid)) {
          best_idx = idx;
          best_vr = p->vruntime;
          best_pid = p->pid;
        }
      }
      release(&p->lock);
    }

    if (best_idx >= 0) {
      p = &proc[best_idx];
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        uint64 w = (p->weight > 0) ? p->weight : CFS_NICE_0_WEIGHT;
        uint64 slice = (total_weight > 0)
                           ? (((uint64)CFS_SCHED_LATENCY * w) / total_weight)
                           : (uint64)CFS_SCHED_LATENCY;
        if (slice < CFS_MIN_GRANULARITY)
          slice = CFS_MIN_GRANULARITY;
        p->cfs_slice = (int)slice;
        p->cfs_ticks = 0;
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        mycpu()->intena = 0;
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }

    if (!found && !saw_runnable) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
#else
  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        c->proc = p;
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
#endif
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
  p->wait_time = 0;
  p->quantum_ticks = 0;
#elif defined(SCHEDULER_CFS)
  p->cfs_ticks = 0;
#endif
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;
#ifdef SCHEDULER_MLFQ
  uint now = mlfq_ticks();
#elif defined(SCHEDULER_CFS)
  uint64 min_vr = cfs_min_vruntime();
#endif

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNABLE.
      if (p->state == SLEEPING) {
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        p->queue_enter_tick = now;
        p->queue_enter_seq = mlfq_next_seq();
        p->wait_time = 0;
#elif defined(SCHEDULER_CFS)
        if (p->vruntime < min_vr)
          p->vruntime = min_vr;
        p->cfs_ticks = 0;
#endif
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

#ifdef SCHEDULER_CFS
  uint64 min_vr = cfs_min_vruntime();
#endif

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        p->state = RUNNABLE;
#ifdef SCHEDULER_MLFQ
        p->queue_enter_tick = mlfq_ticks();
        p->queue_enter_seq = mlfq_next_seq();
        p->wait_time = 0;
#elif defined(SCHEDULER_CFS)
        if (p->vruntime < min_vr)
          p->vruntime = min_vr;
        p->cfs_ticks = 0;
#endif
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
#ifdef SCHEDULER_CFS
    printk("%d %s %s nice=%d vruntime=%lu", p->pid, state, p->name,
           p->nice, p->vruntime);
#else
    printk("%d %s %s", p->pid, state, p->name);
#endif
    printk("\n");
  }
}
// Copy up to max non-UNUSED processes into user buffer ubuf.
// Returns the number of processes written, or -1 on error.
int
kgetprocs(uint64 ubuf, int max)
{
  struct proc *p;
  struct proc *cur = myproc();
  struct pinfo *kbuf;
  int count = 0;
  int limit;
  int max_per_page = (int)(PGSIZE / sizeof(struct pinfo));

  if (ubuf == 0 || max < 0)
    return -1;

  if (max == 0)
    return 0;

  limit = max;
  if (limit > NPROC)
    limit = NPROC;
  if (limit > max_per_page)
    limit = max_per_page;

  kbuf = (struct pinfo *)kalloc();
  if (kbuf == 0)
    return -1;
  memset(kbuf, 0, PGSIZE);

  acquire(&wait_lock);
  for (p = proc; p < &proc[NPROC] && count < limit; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED) {
      kbuf[count].pid = p->pid;
      kbuf[count].ppid = (p->parent != 0) ? p->parent->pid : 0;
      kbuf[count].state = p->state;
      kbuf[count].sz = p->sz;
      safestrcpy(kbuf[count].name, p->name, sizeof(kbuf[count].name));
      kbuf[count].queue = p->queue;
      kbuf[count].wait_time = p->wait_time;
      kbuf[count].burst_time = p->burst_time;
      kbuf[count].confidence = p->confidence;
      count++;
    }
    release(&p->lock);
  }
  release(&wait_lock);

  if (count > 0 &&
      copyout(cur->pagetable, cur->sz, ubuf, (char *)kbuf,
              (uint64)count * sizeof(struct pinfo)) < 0) {
    kfree(kbuf);
    return -1;
  }

  kfree(kbuf);
  return count;
}

// Helper syscall: update burst_time and confidence (0..100) for a process.
// If pid == 0, updates the calling process. Returns 0 on success, -1 on error.
int
ksetburst(int pid, int burst_time, int confidence)
{
  struct proc *p;

  if (pid < 0 || burst_time <= 0 || confidence < 0 || confidence > 100)
    return -1;

  if (pid == 0) {
    p = myproc();
    acquire(&p->lock);
    p->burst_time = burst_time;
    p->confidence = confidence;
    release(&p->lock);
    return 0;
  }

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED && p->pid == pid) {
      p->burst_time = burst_time;
      p->confidence = confidence;
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

// Change nice value (-20..19) and corresponding CFS weight for process pid.
// Returns 0 on success, -1 if pid or nice is invalid.
int
ksetnice(int pid, int nice)
{
  struct proc *p;

  if (pid <= 0 || nice < CFS_MIN_NICE || nice > CFS_MAX_NICE)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED && p->pid == pid) {
      p->nice = nice;
      p->weight = cfs_weight_for_nice(nice);
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

#ifdef SCHEDULER_CFS
// Called on each CPU's timer interrupt under SCHEDULER=CFS.
// Advances the running process's vruntime and yields once its slice expires.
void
cfs_on_timer(void)
{
  struct proc *p = myproc();
  if (p == 0)
    return;

  uint64 total_weight = cfs_total_weight();
  int should_yield = 0;

  acquire(&p->lock);
  uint64 w = (p->weight > 0) ? p->weight : CFS_NICE_0_WEIGHT;
  uint64 delta = ((uint64)CFS_NICE_0_WEIGHT * (uint64)CFS_VRUNTIME_SCALE) / w;
  if (delta == 0)
    delta = 1;
  p->vruntime += delta;
  p->cfs_ticks++;

  uint64 slice = (total_weight > 0)
                     ? (((uint64)CFS_SCHED_LATENCY * w) / total_weight)
                     : (uint64)CFS_SCHED_LATENCY;
  if (slice < CFS_MIN_GRANULARITY)
    slice = CFS_MIN_GRANULARITY;
  p->cfs_slice = (int)slice;

  if (p->cfs_ticks >= p->cfs_slice) {
    p->cfs_ticks = 0;
    should_yield = 1;
  }
  release(&p->lock);

  if (should_yield)
    yield();
}
#endif

#ifdef SCHEDULER_MLFQ
// Called once per global clock tick (from clockintr on CPU 0).
// Increments wait_time for RUNNABLE processes and promotes them on aging.
void
mlfq_tick(void)
{
  struct proc *p;
  uint now = mlfq_ticks();

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE) {
      p->wait_time++;
      if (p->queue > MLFQ_Q_RR && p->wait_time >= AGING_TICKS) {
        p->queue--;
        p->wait_time = 0;
        p->queue_enter_tick = now;
        p->queue_enter_seq = mlfq_next_seq();
      }
    }
    release(&p->lock);
  }
}

// Called on each CPU's timer interrupt (from usertrap/kerneltrap).
// Enforces Q1 RR_QUANTUM preemption, Q2 per-round SJF re-evaluation,
// and Q3 non-preemptive FCFS (yielding only if a higher queue is RUNNABLE).
void
mlfq_on_timer(void)
{
  struct proc *p = myproc();
  if (p == 0)
    return;

  int should_yield = 0;
  int q;

  acquire(&p->lock);
  q = p->queue;
  if (q == MLFQ_Q_RR) {
    p->quantum_ticks++;
    if (p->quantum_ticks >= RR_QUANTUM) {
      p->quantum_ticks = 0;
      should_yield = 1;
    }
  } else if (q == MLFQ_Q_SJF) {
    should_yield = 1;
  }
  release(&p->lock);

  if (q == MLFQ_Q_FCFS) {
    if (mlfq_has_higher_runnable(MLFQ_Q_FCFS))
      should_yield = 1;
  }

  if (should_yield)
    yield();
}

// Place init and sh into Queue 1 (RR) upon exec.
void
mlfq_on_exec(struct proc *p)
{
  if (strncmp(p->name, "init", sizeof(p->name)) == 0 ||
      strncmp(p->name, "sh", sizeof(p->name)) == 0) {
    uint now = mlfq_ticks();
    acquire(&p->lock);
    if (p->queue != MLFQ_Q_RR) {
      p->queue = MLFQ_Q_RR;
      p->queue_enter_tick = now;
      p->queue_enter_seq = mlfq_next_seq();
      p->wait_time = 0;
      p->quantum_ticks = 0;
    }
    release(&p->lock);
  }
}
#endif