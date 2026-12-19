# Smart Power Grid Controller (B19)

Operating Systems Lab CS-325L, BSCS-V-B, Air University

| Member | Reg. no. | Module | Folder |
|---|---|---|---|
| Hamza | 242812 | Generators | `generators/` |
| Umair Aslam | 242791 | Distribution Controller | `distribution/` |
| Fahad | 242836 | Smart Meters & Billing | `smart_meters/` |
| Group | | Shared Qt window + Automatic Peak-Demand Response | `integration/` |
| Group | | xv6 patches (one per member + combined) | `xv6/` |

Each module folder has its own README, a Makefile, a Qt project file and tests.
`graphs/` collects the four graphs and GUI screenshots for the report.

## Quick start (Ubuntu or WSL)

```bash
sudo apt install build-essential qt6-base-dev python3-matplotlib
make            # build every module and the integration programs
make gui        # build the shared application
./integration/gui/grid_app          # or: ./integration/gui/grid_app --demo
make test       # every module's tests and the group tests
```

On WSL the GUI needs WSLg (Windows 11) or an X server. Without one,
`./integration/bin/grid_headless --scenario` runs the whole system in a terminal.

Test totals:

| Suite | Checks |
|---|---|
| Generators | 16 |
| Distribution | 27 |
| Smart Meters | 20 |
| Group | 20 |
| xv6: `powertest`, `gridtest`, `meter_test` | all pass on the combined kernel |
| xv6: `usertests -q` | all pass on the combined kernel |

## How the system fits together

```
                 /tmp/grid_gen_to_dist.fifo            /tmp/grid_dist_to_meter.fifo
   GENERATORS  ------------------------------>  DISTRIBUTION  ------------------------->  SMART METERS
   (Hamza)      available MW, reserve           (Umair)        feeder states, supply      (Fahad)
      ^                                                                                     |
      '-------------------------- /tmp/grid_meter_to_gen.fifo <-----------------------------'
                                   demand, trend, forecast

   Peak Response coordinator <== pipe pair (full duplex) ==> response_control process
   reads all three modules, sheds/restores feeders (Umair), starts/releases standby units (Hamza)
```

All four parts are tabs of one window (`integration/gui/grid_app`). Ctrl+C or
closing the window stops every module, reaps every worker and removes every FIFO.

## Rules every module follows (needed for them to share one process)

1. **Reap only your own children.** A SIGCHLD handler may only call
   `waitpid(<own pid>, …, WNOHANG)`, never `waitpid(-1, …)`.
2. **Chain signal handlers.** Save the old `sigaction` when installing a
   handler, call it from yours, and restore it at shutdown.
3. **Shut down in reverse start-up order**, so each module restores exactly
   the handlers it replaced.
4. **FIFO ownership.** The writer owns a FIFO and removes it at shutdown. A
   reader that had to create it also removes it.
5. **FIFO opening.** Readers open with `O_RDONLY | O_NONBLOCK`. Writers open
   with `O_WRONLY | O_NONBLOCK` and retry later on `ENXIO`.
6. **SIGPIPE is ignored**, so a dead peer gives `EPIPE` instead of killing the
   application.
7. **The GUI never blocks.** Workers report through pipes and FIFOs, the GUI
   is woken by `QSocketNotifier`, `QProcess` or `QTimer`, and copies
   snapshots taken under a mutex.
8. **Pipes use `O_CLOEXEC`**, so a child never inherits another module's pipe
   ends (otherwise EOF would never arrive).
