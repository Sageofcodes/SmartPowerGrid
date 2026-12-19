# xv6 part: three system calls, three kernel changes

All patches are `git diff`s against upstream **mit-pdos/xv6-riscv, commit `fa2ddcb`**.

| Member | Patch | System call (number) | Kernel behaviour change | Test program |
|---|---|---|---|---|
| Hamza 242812 | `patches/hamza_setpowerprio.patch` | `setpowerprio(int)` (23) | The scheduler always runs the RUNNABLE process with the highest power priority, round-robin among equal priorities | `tests/powertest.c` |
| Umair 242791 | `patches/umair_setgridquota.patch` | `setgridquota(int)` (24) | Each timer tick is charged to the running process, and the scheduler skips a process that has used up its budget for the current 10-tick period | `tests/gridtest.c` |
| Fahad 242836 | `patches/fahad_setmeterid.patch` | `setmeterid(int)` (25), `getmeterusage(int)` (26) | The meter ID is stored in `struct proc` and inherited on fork. `clockintr()` charges every tick to the running process's meter, `getmeterusage()` reads the total, and `procdump` shows the meter | `tests/meter_test.c` |
| Group | `patches/combined_hamza_umair_fahad.patch` | All four | All three changes together. The combined scheduler only picks a process that is RUNNABLE, within its grid quota, and of the highest power priority | All three |

Fahad's syscalls were originally numbered 23/24, which clashed with Hamza and
Umair. They are renumbered to 25/26 here, and his patch no longer reformats
the existing upstream lines.

## Build and test

```bash
git clone https://github.com/mit-pdos/xv6-riscv.git && cd xv6-riscv
git checkout fa2ddcb
git apply ../xv6/patches/combined_hamza_umair_fahad.patch   # or one member's patch
make qemu CPUS=1
$ powertest
$ gridtest
$ meter_test
$ usertests -q          # xv6's own regression tests (use the default CPUS=3)
```

`outputs/` holds the recorded outputs: each member's test on their own patch,
and `combined_kernel_tests.txt` with all three tests run on the combined kernel.
On the combined kernel, all three test programs and `usertests -q` passed.

## Making your own patch from a tree

```bash
cd xv6-riscv
git diff fa2ddcb > ../my.patch       # everything you changed since upstream
```

Keep your working xv6 tree **outside** this repository (or ignored by git).
Commit only the patches and the test programs here.
