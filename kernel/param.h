#define NPROC       64                // maximum number of processes
#define NCPU        8                 // maximum number of CPUs
#define NOFILE      16                // open files per process
#define NFILE       100               // open files per system
#define NINODE      50                // maximum number of active i-nodes
#define NDEV        10                // maximum major device number
#define ROOTDEV     1                 // device number of file system root disk
#define MAXARG      32                // max exec arguments
#define MAXOPBLOCKS 10                // max # of blocks any FS op writes
#define LOGBLOCKS   (MAXOPBLOCKS * 3) // max data blocks in on-disk log
#define NBUF        (MAXOPBLOCKS * 3) // size of disk block cache
#define FSSIZE      2000              // size of file system in blocks
#define MAXPATH     128               // maximum file path name
#define USERSTACK   1                 // user stack pages

// MLFQ scheduler parameters
#define MLFQ_Q_RR     1   // Queue 1 (highest): Round Robin
#define MLFQ_Q_SJF    2   // Queue 2 (middle): Approximate SJF
#define MLFQ_Q_FCFS   3   // Queue 3 (lowest): Non-preemptive FCFS
#define RR_QUANTUM    5   // Queue 1 time quantum in ticks
#define AGING_TICKS   800 // RUNNABLE wait ticks before promotion
#define DEFAULT_BURST 2   // Default burst time for Queue 2 SJF
#define DEFAULT_CONF  50  // Default confidence (0..100) for Queue 2 SJF

// CFS scheduler parameters
#define CFS_MIN_NICE        (-20)
#define CFS_MAX_NICE        19
#define CFS_NICE_0_WEIGHT   1024
#define CFS_VRUNTIME_SCALE  1000 // Fixed-point scale for integer vruntime math
#define CFS_SCHED_LATENCY   12   // Scheduling period L in ticks
#define CFS_MIN_GRANULARITY 2    // Minimum time slice in ticks
