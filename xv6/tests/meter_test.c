#include "kernel/param.h"
#include "kernel/types.h"
#include "user/user.h"

static void
cpu_burn(int target_ticks)
{
  volatile uint64 sink = 0;
  int start = uptime();

  while (uptime() - start < target_ticks) {
    for (volatile int i = 0; i < 100000; i++) {
      sink += i;
    }
  }
}

int
main(void)
{
  int meter_id = 1;
  int child_meter_id = 2;
  int passed = 1;

  printf("=== Smart Power Grid Meter Test ===\n");

  // 1. Test invalid meter IDs for setmeterid()
  if (setmeterid(-1) != -1) {
    printf("FAIL: setmeterid(-1) should return -1\n");
    passed = 0;
  } else {
    printf("PASS: setmeterid(-1) returned -1\n");
  }

  if (setmeterid(NMETER) != -1) {
    printf("FAIL: setmeterid(%d) should return -1\n", NMETER);
    passed = 0;
  } else {
    printf("PASS: setmeterid(%d) returned -1\n", NMETER);
  }

  // 2. Test invalid meter IDs for getmeterusage()
  if (getmeterusage(-1) != (uint64)-1) {
    printf("FAIL: getmeterusage(-1) should return (uint64)-1\n");
    passed = 0;
  } else {
    printf("PASS: getmeterusage(-1) returned (uint64)-1\n");
  }

  if (getmeterusage(NMETER) != (uint64)-1) {
    printf("FAIL: getmeterusage(%d) should return (uint64)-1\n", NMETER);
    passed = 0;
  } else {
    printf("PASS: getmeterusage(%d) returned (uint64)-1\n", NMETER);
  }

  // 3. Assign process to valid meter ID and check usage increase
  if (setmeterid(meter_id) != 0) {
    printf("FAIL: setmeterid(%d) failed\n", meter_id);
    exit(1);
  }

  uint64 initial = getmeterusage(meter_id);
  if (initial == (uint64)-1) {
    printf("FAIL: getmeterusage(%d) returned error\n", meter_id);
    exit(1);
  }
  printf("Meter %d initial usage: %lu ticks\n", meter_id, initial);

  cpu_burn(10);

  uint64 updated = getmeterusage(meter_id);
  if (updated == (uint64)-1) {
    printf("FAIL: getmeterusage(%d) returned error\n", meter_id);
    exit(1);
  }
  printf("Meter %d updated usage: %lu ticks\n", meter_id, updated);

  if (updated > initial) {
    printf("PASS: meter %d usage increased (%lu -> %lu)\n",
           meter_id, initial, updated);
  } else {
    printf("FAIL: meter %d usage did not increase (%lu -> %lu)\n",
           meter_id, initial, updated);
    passed = 0;
  }

  // 4. Test fork() inheritance of meter ID
  if (setmeterid(child_meter_id) != 0) {
    printf("FAIL: setmeterid(%d) failed\n", child_meter_id);
    exit(1);
  }

  uint64 before_fork = getmeterusage(child_meter_id);
  if (before_fork == (uint64)-1) {
    printf("FAIL: getmeterusage(%d) returned error\n", child_meter_id);
    exit(1);
  }
  printf("Meter %d usage before fork: %lu ticks\n", child_meter_id, before_fork);

  int pid = fork();
  if (pid < 0) {
    printf("FAIL: fork failed\n");
    exit(1);
  }
  if (pid == 0) {
    // Child does not call setmeterid(); it inherits child_meter_id.
    cpu_burn(10);
    exit(0);
  }

  wait(0);
  uint64 after_fork = getmeterusage(child_meter_id);
  if (after_fork == (uint64)-1) {
    printf("FAIL: getmeterusage(%d) returned error\n", child_meter_id);
    exit(1);
  }
  printf("Meter %d usage after child exit: %lu ticks\n",
         child_meter_id, after_fork);

  if (after_fork > before_fork) {
    printf("PASS: child inherited meter %d and contributed (%lu -> %lu)\n",
           child_meter_id, before_fork, after_fork);
  } else {
    printf("FAIL: child did not contribute to meter %d (%lu -> %lu)\n",
           child_meter_id, before_fork, after_fork);
    passed = 0;
  }

  if (passed) {
    printf("ALL METER TESTS PASSED\n");
    exit(0);
  } else {
    printf("SOME METER TESTS FAILED\n");
    exit(1);
  }
}
