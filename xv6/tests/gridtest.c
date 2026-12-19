// gridtest.c - user test for setgridquota() and the tick-budget accounting
// Owner: Umair Aslam (242791), Smart Power Grid Controller - Distribution
//
// Run inside xv6:   $ gridtest        (works with any CPUS; CPUS=1 is clearest)
//
// Part 1 checks the system call (default, range checks, old value returned,
//        inheritance across fork).
// Part 2 runs the SAME CPU-bound job alone with budgets of 0 (unlimited),
//        5 and 2 ticks per 10-tick period. Even with the CPU otherwise
//        idle, a budget of 5 should take about 2x as long and a budget of
//        2 about 5x as long: the scheduler is enforcing the budget.
// Part 3 runs an unlimited job and a budget-2 job together: the unlimited
//        one gets most of the CPU and finishes first.
#include "kernel/types.h"
#include "user/user.h"

#define WORK 500000000UL   // tune if your machine is much slower/faster

static int failures;

static void
check(int cond, const char *what)
{
  printf("  %s  %s\n", cond ? "PASS" : "FAIL", what);
  if (!cond)
    failures++;
}

static void
burn(void)
{
  volatile unsigned long x = 0;
  for (unsigned long k = 0; k < WORK; k++)   // a "feeder operation"
    x += k;
}

static void
part1(void)
{
  printf("Part 1: system call\n");
  check(setgridquota(4) == 0, "new process starts unlimited (0)");
  check(setgridquota(4) == 4, "setgridquota returns the stored budget");
  check(setgridquota(-1) == -1, "negative budget rejected");
  check(setgridquota(11) == -1, "budget above the 10-tick period rejected");

  int fd[2];
  pipe(fd);
  if (fork() == 0) {
    char inherited = (char)setgridquota(0);
    write(fd[1], &inherited, 1);
    exit(0);
  }
  char got = 0;
  read(fd[0], &got, 1);
  wait(0);
  close(fd[0]);
  close(fd[1]);
  check(got == 4, "child inherits parent's budget across fork");
  setgridquota(0);
}

// run burn() in a child with the given budget; return elapsed ticks
static int
run_alone(int quota)
{
  int fd[2];
  pipe(fd);
  if (fork() == 0) {
    setgridquota(quota);
    int t0 = uptime();
    burn();
    int dt = uptime() - t0;
    write(fd[1], &dt, sizeof dt);
    exit(0);
  }
  int dt = 0;
  read(fd[0], &dt, sizeof dt);
  wait(0);
  close(fd[0]);
  close(fd[1]);
  return dt;
}

static void
part2(void)
{
  printf("\nPart 2: same job alone, different budgets (period = 10 ticks)\n");
  printf("  budget      elapsed ticks\n");
  int e0 = run_alone(0);
  printf("  unlimited   %d\n", e0);
  int e5 = run_alone(5);
  printf("  5 / 10      %d   (%d.%dx)\n", e5, e5 / (e0 ? e0 : 1),
         (e5 * 10 / (e0 ? e0 : 1)) % 10);
  int e2 = run_alone(2);
  printf("  2 / 10      %d   (%d.%dx)\n", e2, e2 / (e0 ? e0 : 1),
         (e2 * 10 / (e0 ? e0 : 1)) % 10);
  check(e5 * 10 >= e0 * 15, "budget 5/10 takes at least 1.5x longer");
  check(e2 >= e0 * 3, "budget 2/10 takes at least 3x longer");
}

static void
part3(void)
{
  printf("\nPart 3: unlimited job and budget-2 job together\n");
  int start[2], done[2];
  pipe(start);
  pipe(done);
  int quotas[2] = { 2, 0 };            // limited one forked first
  for (int i = 0; i < 2; i++) {
    if (fork() == 0) {
      close(start[1]);
      setgridquota(quotas[i]);
      char c;
      read(start[0], &c, 1);           // barrier
      burn();
      int r[2] = { quotas[i], uptime() };
      write(done[1], r, sizeof r);
      exit(0);
    }
  }
  close(start[0]);
  int t0 = uptime();
  close(start[1]);                     // release both at once
  int r[2][2];
  read(done[0], r[0], sizeof r[0]);
  read(done[0], r[1], sizeof r[1]);
  wait(0);
  wait(0);
  close(done[0]);
  close(done[1]);
  printf("  finish order   budget      finished after (ticks)\n");
  for (int i = 0; i < 2; i++)
    printf("  %d              %s   %d\n", i + 1,
           r[i][0] ? "2 / 10   " : "unlimited", r[i][1] - t0);
  check(r[0][0] == 0, "unlimited job finished first");
}

int
main(void)
{
  part1();
  part2();
  part3();
  printf("\ngridtest: %s\n", failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
  exit(failures ? 1 : 0);
}
