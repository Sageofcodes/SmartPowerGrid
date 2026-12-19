// powertest.c - user test for setpowerprio() and the power-priority scheduler
// Owner: Hamza (242812), Smart Power Grid Controller - Generators module
//
// Run inside xv6:   $ powertest
// Best demonstrated with one CPU:   make qemu CPUS=1
//
// Part 1 checks the system call itself (default value, range checks,
//        old value returned, inheritance across fork).
// Part 2 runs the same CPU-bound "generator start" job in 4 children:
//        (a) all at the default priority -> round-robin, they finish together
//        (b) priorities 9, 7, 3, 1 (forked in that order) -> the scheduler
//            runs the highest priority first, so they finish in order 1,3,7,9
#include "kernel/types.h"
#include "user/user.h"

#define NCHILD 4
#define WORK   500000000UL   // tune if your machine is much slower/faster

static int failures;

static void
check(int cond, const char *what)
{
  printf("  %s  %s\n", cond ? "PASS" : "FAIL", what);
  if (!cond)
    failures++;
}

static void
part1(void)
{
  printf("Part 1: system call\n");
  int old = setpowerprio(3);
  check(old == 5, "new process starts at default priority 5");
  check(setpowerprio(3) == 3, "setpowerprio returns the stored value");
  check(setpowerprio(0) == -1, "priority 0 rejected");
  check(setpowerprio(11) == -1, "priority 11 rejected");

  int fd[2];
  pipe(fd);
  int pid = fork();
  if (pid == 0) {
    char inherited = (char)setpowerprio(5);   // returns the inherited value
    write(fd[1], &inherited, 1);
    exit(0);
  }
  char got = 0;
  read(fd[0], &got, 1);
  wait(0);
  close(fd[0]);
  close(fd[1]);
  check(got == 3, "child inherits parent's priority across fork");
  setpowerprio(5);
}

struct result {
  int prio;
  int done_at; // uptime() tick when this child finished
};

// run NCHILD children with the given priorities; print finish order
static void
race(const char *title, int *prios, int expect_sorted)
{
  int start[2], done[2];
  pipe(start);
  pipe(done);

  printf("\n%s\n", title);
  setpowerprio(1);                 // parent outranks children while forking
  for (int i = 0; i < NCHILD; i++) {
    if (fork() == 0) {
      close(start[1]);
      close(done[0]);
      setpowerprio(prios[i]);
      char c;
      read(start[0], &c, 1);       // barrier: wait until every child exists
      volatile unsigned long x = 0;
      for (unsigned long k = 0; k < WORK; k++)   // the "ramp-up" job
        x += k;
      struct result r = { prios[i], uptime() };
      write(done[1], &r, sizeof r);
      exit(0);
    }
  }
  close(start[0]);
  close(done[1]);
  int released = uptime();
  close(start[1]);                 // EOF releases all children at once

  struct result r[NCHILD];
  for (int i = 0; i < NCHILD; i++)
    read(done[0], &r[i], sizeof r[i]);
  for (int i = 0; i < NCHILD; i++)
    wait(0);
  close(done[0]);
  setpowerprio(5);

  printf("  finish order   priority  finished after (ticks)\n");
  int sorted = 1;
  for (int i = 0; i < NCHILD; i++) {
    printf("  %d              %d         %d\n", i + 1, r[i].prio,
           r[i].done_at - released);
    if (i > 0 && r[i].prio < r[i - 1].prio)
      sorted = 0;
  }
  if (expect_sorted)
    check(sorted, "finished highest priority first (1, 3, 7, 9)");
}

int
main(void)
{
  part1();

  int equal[NCHILD] = { 5, 5, 5, 5 };
  race("Part 2a: equal priorities (round robin, all finish together)",
       equal, 0);

  int mixed[NCHILD] = { 9, 7, 3, 1 };          // forked lowest first
  race("Part 2b: priorities 9,7,3,1 forked in that order", mixed, 1);

  printf("\npowertest: %s\n", failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
  exit(failures ? 1 : 0);
}
