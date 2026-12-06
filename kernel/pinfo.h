#ifndef KERNEL_PINFO_H
#define KERNEL_PINFO_H

struct pinfo {
  int pid;
  int ppid;
  int state;
  uint64 sz;
  char name[16];
};

#endif