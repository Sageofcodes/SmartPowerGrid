# Combining the three modules: steps for the team

The code in this repository is already combined and tested:

- **Build:** `make && make gui` works from a clean copy.
- **Tests:** `make test` passes 83 checks (all module tests plus the group tests).
- **xv6:** the combined patch passes all three member tests and xv6's own `usertests`.

What is left is getting it into Git **under each member's own name**. The
course checks commit history, so nobody should commit another member's
folder.

## 1. One shared remote

One person creates an empty GitHub repository (for example `SmartPowerGrid`)
and pushes the existing history, which holds Fahad's 4 commits:

```bash
git remote add origin git@github.com:<owner>/SmartPowerGrid.git
git push -u origin master
```

The other two clone it. Each member sets their own identity once:

```bash
git config user.name  "Your Name"
git config user.email "2428xx@students.au.edu.pk"
```

## 2. Each member commits their own folder, in a few logical commits

Before every push: `git pull --rebase`.

**Fahad** (`smart_meters/`) goes first, because his last commit does not
build on its own. It uses `METER_EXIT_SIGINT_BEFORE_FIFO_OPEN` and the new
`write_all()`, which exist only in his uncommitted header.

```bash
git rm -r --cached smart_meters/build             # stop tracking binaries
git add .gitignore
git commit -m "Stop tracking build output"
git add smart_meters/include/meter_common.h
git commit -m "Commit header changes needed by signal handling (fixes build)"
git add smart_meters/src/billing_worker.cpp
git commit -m "Detached billing reporter thread, per-customer billing summary"
git add smart_meters/src/meter_controller.cpp
git commit -m "Continuous multi-meter mode, demand/curtailment, inter-module FIFOs"
git add smart_meters/gui smart_meters/tests smart_meters/README.md
git commit -m "Meters & Billing tab widget, Qt project file, tests"
git push
```

**Hamza** (`generators/`) and **Umair** (`distribution/`) do the same for
their folders, for example: core module; worker and CLI; scheduling and
experiment; GUI tab; tests and README.

**xv6:** each member commits `xv6/patches/<own>.patch` and
`xv6/tests/<own test>.c` and the matching file in `xv6/outputs/`. One member
commits the combined patch, `xv6/README.md` and
`outputs/combined_kernel_tests.txt`.

**Group integration**, split along the parts the specification assigns:

| Member | Files | Spec part |
|---|---|---|
| Umair | `integration/src/coordinator.c`, `integration/include/coordinator.h`, `integration/src/response_control.c` | coordinate the full-duplex control channel |
| Fahad | `integration/gui/PeakResponseTab.*`, `integration/tools/plot_peak_response.py`, `integration/results/` | display the experiment graph and status |
| Hamza | `integration/gui/main.cpp`, `integration/gui/grid_app.pro`, `integration/src/grid_headless.c`, `integration/tests/`, `integration/tools/run_experiment.sh`, `integration/Makefile`, `integration/README.md`, top-level `Makefile`, `README.md`, `graphs/`, `docs/` | shared window, build, tests |

## 3. Check before submitting

```bash
git clone <repo> check && cd check
make && make gui && make test        # all module and group tests must pass
./integration/gui/grid_app --demo    # four tabs, peak response running
```

## 4. Demo script for the viva (about 3 minutes)

1. Run `./integration/gui/grid_app`. On the Peak Response tab, press
   **Start base generation + meters**, then tick **Enable automatic response**.
2. Show the three FIFO flows:
   - Generators shows *Demand (Smart Meters)*.
   - Distribution shows *Generators feed live*.
   - Meters shows *Links: Distribution connected, Generators connected*.
3. Peak: set **Meter demand level** to 1.45. Watch Industrial being shed, a
   peaker starting, and then demand falling.
4. Set the demand level to 0.8. Watch the feeders being restored in stages
   and the standby units released.
5. Per-member tests: kill a generator worker (Generators tab), inject a feeder
   fault and close its channel (Distribution tab), stop and start the meter
   pipeline (Meters tab).
6. Press Ctrl+C in the terminal. Then show `ls /tmp/grid_*` (no FIFOs left)
   and `ps` (no workers left).
