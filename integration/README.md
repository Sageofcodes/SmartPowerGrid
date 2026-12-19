# Integration: shared window + Automatic Peak-Demand Response (group)

Smart Power Grid Controller (B19): Hamza 242812, Umair 242791, Fahad 242836

## What is here

| Path | What it is |
|---|---|
| `gui/main.cpp`, `gui/grid_app.pro` | **The application**: one Qt main window, one tab per module plus the group tab |
| `gui/PeakResponseTab.*` | Group control: enable/disable, reserve (shed threshold), recovery margin, demand level, status, live chart, experiment graph |
| `src/coordinator.c`, `include/coordinator.h` | Central coordinator (thread inside the application) |
| `src/response_control.c` | The response-control **process** (fork + exec) |
| `src/grid_headless.c` | The whole system without a GUI (experiment, tests, demo over SSH) |
| `tests/run_group_tests.sh` | The two group test cases from the specification, plus pipe and zombie checks (20 checks) |
| `tools/run_experiment.sh`, `tools/plot_peak_response.py` | Extra-feature experiment and graph |

## How the modules are combined

| Tab | Module | How it runs inside the app |
|---|---|---|
| Generators | Hamza | `generators.c` linked in; `generator_worker` exec'd beside `grid_app` |
| Distribution | Umair | `distribution.c` linked in; one `feeder_worker` per feeder |
| Meters & Billing | Fahad | `meter_controller --continuous` run with `QProcess` (it forks `meter_worker` and `billing_worker`) |
| Peak Response | group | `coordinator.c` linked in; `response_control` exec'd beside `grid_app` |

Data between modules travels **only** through the three specified FIFOs:

```
 Generators --/tmp/grid_gen_to_dist.fifo--> Distribution --/tmp/grid_dist_to_meter.fifo--> Smart Meters
     ^                                                                                       |
     '----------------------------/tmp/grid_meter_to_gen.fifo <-------------------------------'
```

**Start-up order:** Generators, Distribution, coordinator. The meters start
from their tab or from "Start base generation + meters".

**Shutdown order** (window closed or Ctrl+C) is the reverse:

1. Coordinator (reaps `response_control`).
2. Meters (SIGINT to `meter_controller`, then wait).
3. Distribution.
4. Generators.

Each module restores the signal handlers it replaced, reaps only its own
children, and removes the FIFOs it created.

## Extra feature: how it works

```
 coordinator thread (every 500 ms)                      response_control process
   reads: demand    (Smart Meters -> Generators)  --STATE-->  decides: SHED / RESTORE /
          available (Generators)                  <-ACTION--           RELEASE / HOLD
          feeders   (Distribution)                  pipe pair = full-duplex channel
   acts:  SHED    -> dist_shed_stage()  + gen_peak_response(deficit)
          RESTORE -> dist_restore_stage()
          RELEASE -> gen_peak_release()
```

- **Shed** when `demand + reserve > available`: one non-critical feeder per stage, lowest priority first, at least 1.5 s apart. Fast standby generators are started at the same time.
- **Restore** in reverse order once the next feeder's load plus reserve plus recovery margin fits, at least 3 s apart.
- **Release** the standby units when they are no longer needed.
- **Closed loop:** meters on shed feeders stop consuming, so the demand Hamza receives really falls.
- **Critical feeders** (Hospital-Grid, Water-Works) are never shed.

Member parts:
- **Hamza:** publishes available generation and reserve; `gen_peak_response()` and `gen_peak_release()` are the generation-side response.
- **Umair:** `dist_shed_stage()` and `dist_restore_stage()` select feeders by priority and shed or restore them in stages.
- **Fahad:** aggregated meter demand, trend and forecast; curtailment metrics; display in the Meters tab and the Peak Response tab.

## Build, run, test

```bash
make            # from the repository root: every module + integration programs
make gui        # integration/gui/grid_app
./integration/gui/grid_app              # add --demo to start everything automatically
./integration/bin/grid_headless --scenario   # the whole system in a terminal
make test       # all module tests + group tests
make experiment # ~6 minutes, writes integration/results/peak_response.{csv,png}
```

## Experiment result

![Peak response](results/peak_response.png)

Each point is a real 20 s run of the whole system: 1150 MW of base generation
online and 370 MW of fast standby units available.

- **Response disabled:** above 1150 MW the grid is overloaded for the whole run, and unserved load grows to 426 MW.
- **Response enabled:** no overload at any level. Unserved and curtailed load stays near 8 MW up to about 1330 MW, because one short shed covers the time the standby units take to start.
- **Above 1520 MW** even the standby units are not enough, so a low-priority feeder stays shed (325 MW curtailed). That is still less than 426 MW, and critical loads stay supplied.
