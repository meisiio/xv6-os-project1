#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

// Matches enum procstate in kernel/proc.h
static const char *states[] = {
  "UNUSED",
  "USED",
  "SLEEPING",
  "RUNNABLE",
  "RUNNING",
  "ZOMBIE",
};

// Stored in .bss instead of main()'s 4 KB user stack
static struct pinfo procs[NPROC];

static void
print_spaces(int n)
{
  while (n-- > 0)
    printf(" ");
}

static void
print_str_col(const char *s, int width)
{
  int len = (int)strlen(s);
  printf("%s", s);
  if (len < width)
    print_spaces(width - len);
  else
    printf(" ");
}

static void
print_uint_col(uint64 val, int width)
{
  uint64 tmp = val;
  int len = 1;

  while (tmp >= 10) {
    tmp /= 10;
    len++;
  }
  printf("%lu", val);
  if (len < width)
    print_spaces(width - len);
  else
    printf(" ");
}

int
main(void)
{
  int n = getprocs(procs, NPROC);
  int nstates = (int)(sizeof(states) / sizeof(states[0]));

  if (n < 0) {
    fprintf(2, "ps: getprocs failed\n");
    exit(1);
  }

  print_str_col("PID", 5);
  print_str_col("PPID", 6);
  print_str_col("STATE", 10);
  print_str_col("SIZE", 8);
  printf("NAME\n");

  for (int i = 0; i < n; i++) {
    const char *st = "UNKNOWN";
    if (procs[i].state >= 0 && procs[i].state < nstates)
      st = states[procs[i].state];

    print_uint_col((uint64)procs[i].pid, 5);
    print_uint_col((uint64)procs[i].ppid, 6);
    print_str_col(st, 10);
    print_uint_col(procs[i].sz, 8);
    printf("%s\n", procs[i].name);
  }

  exit(0);
}