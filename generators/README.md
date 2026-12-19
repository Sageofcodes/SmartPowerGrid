# Module 1: Generators

Smart Power Grid Controller (B19), Operating Systems Lab CS-325L
Owner: **Hamza (242812)**

The Generators module keeps track of the generator units. It shows how much power
is available and how much is in reserve, and it handles operator requests to start
or stop a unit. Start requests are queued and dispatched with **FCFS** or
**non-preemptive Priority** scheduling. Each start is carried out by a separate
worker process that is created with fork + exec.

## Build and run (Ubuntu / WSL)

```bash
sudo apt install build-essential qt6-base-dev python3-matplotlib   # Qt 5 also works

make                 # bin/generator_worker, bin/gen_cli, bin/gen_experiment, bin/libgenerators.a
make test            # automated tests (16 checks)
make graph           # results/fcfs_vs_priority.csv + .png
make gui             # gui/generators_gui (Qt tab in its own window)

./bin/gen_cli -c generators.conf                  # terminal version, type `help`
cd gui && ./generators_gui -c ../generators.conf  # GUI version (add --demo to auto-queue)
```

On WSL the GUI needs WSLg (Windows 11) or an X server. Without one, use `gen_cli`,
which runs exactly the same module code.

## Files

| Path | What it is |
|---|---|
| `include/generators.h` | Public API used by the GUI and the CLI |
| `include/scheduling.h`, `src/scheduling.c` | M6: FCFS and Priority, the simulator and the workload generator |
| `src/generators.c` | The module: processes, IPC, signals, threads and synchronization |
| `src/generator_worker.c` | The child program started with fork + exec |
| `src/gen_cli.c` | Terminal driver for headless testing and the viva |
| `src/gen_experiment.c`, `tools/plot_experiment.py` | M6 experiment and graph |
| `gui/` | M7: `GeneratorsTab` (the panel), `ExperimentGraph`, a stand-alone `main.cpp` and the `.pro` file |
| `tests/run_tests.sh` | Automated tests for the specification's test cases |
| `generators.conf` | Generator fleet, which is reloaded on SIGUSR1 |

## Where each requirement is implemented

| Req. | Implementation (in `src/generators.c` unless noted) |
|---|---|
| **M1 Processes** | `spawn_worker()`: `fork()` and then `execl("generator_worker")`. The worker is reaped with `waitpid(pid, …, WNOHANG)` in the SIGCHLD handler, or with `waitpid` in `stop_worker()` at shutdown. If the worker dies while the module is running, it is respawned (up to 5 times). |
| **M2 IPC** | **Unnamed pipe** (`pipe2`): the module sends `START`/`STOP`/`QUIT` to the worker's stdin. **Named FIFO** `/tmp/grid_generators.fifo`: the worker sends `HELLO`/`RAMPING`/`ONLINE`/`OFFLINE`/`HEARTBEAT` back to the module. The module also writes `/tmp/grid_gen_to_dist.fifo` and reads `/tmp/grid_meter_to_gen.fifo`. All FIFOs are unlinked in `gen_shutdown()`. |
| **M3 Signals** | `SIGUSR1` sets a flag, and the monitor thread then reloads `generators.conf` and republishes capacity. `SIGCHLD` reaps only *our* worker. `SIGINT` sets a flag, and the owner thread then calls `gen_shutdown()`. Handlers use only async-signal-safe calls and chain to any handler that was installed before them. `SIGPIPE` is ignored, so a dead worker gives `EPIPE` instead of killing the application. |
| **M4 Threads** | `monitor_thread` (**detached** via `pthread_attr_setdetachstate`), `dispatch_thread` and `reader_thread`. |
| **M5 Sync** | **Semaphore** `g_start_slots` (initial value 2) limits how many generators ramp up at once. The dispatcher waits on it, and an `ONLINE` reply posts it. **Mutex** `g_lock` (with a condition variable for the queue) protects unit status, the queue, reserve/demand values, statistics and the event log. |
| **M6 Algorithms** | `sched_select()` chooses the next request for the live dispatcher, and `sched_simulate()` runs the experiment with the same two start slots. Graph: `results/fcfs_vs_priority.png`. |
| **M7 GUI** | `gui/GeneratorsTab`. Module threads write a byte to a notify pipe, a `QSocketNotifier` wakes the GUI, and the GUI copies a snapshot taken under the mutex. The GUI thread never blocks on IPC. The experiment runs on a background `std::thread`. |
| **xv6** | `setpowerprio()` and a power-priority scheduler. See `../xv6/README.md`. |
| **Extra feature (my part)** | Available and reserve MW are published every second. `gen_peak_response(deficit)` starts the fastest standby units at priority 1, and `gen_peak_release()` returns them to standby. |

## Experiment result (M6)

![FCFS vs Priority](results/fcfs_vs_priority.png)

There are 50 random workloads for each X value. Inter-arrival times are exponential
with a mean of 1 s, burst times are the fleet's ramp times, and priorities are
uniform from 1 to 5. Both algorithms get the same two start slots.

* The **overall average waiting time is almost the same** (11.1 s vs 11.2 s at 160
  requests). Priority only reorders the queue. It does not finish the work sooner.
* **Critical requests (priority 1) wait about 10× less** under Priority (1.1 s vs
  11.2 s). This is why Priority is used for generator starts.
* The cost is that **priority-5 requests wait about 3.5× longer** (38.8 s vs
  11.0 s), which is starvation. Aging would fix this.

## Data formats for integration (one line each, `\n` terminated)

| FIFO | Writer → Reader | Line |
|---|---|---|
| `/tmp/grid_gen_to_dist.fifo` | Hamza → Umair, every 1 s and on SIGUSR1 | `GEN <available_mw> <reserve_mw> <standby_mw> <online_units> <total_units>` |
| `/tmp/grid_meter_to_gen.fifo` | Fahad → Hamza | `DEMAND <mw> [trend_mw_per_min] [forecast_mw]` |

`reserve_mw` = online MW − demand. **A negative value means there is a deficit.**

Notes for teammates, since we all share one process inside the Qt app:

1. **SIGCHLD:** only call `waitpid(<your own child pid>, …, WNOHANG)` in your handler.
   **Never** call `waitpid(-1, …)`, because it would reap the other modules'
   children. Save the old `sigaction` and call it from your handler (see `chain()`).
2. Open the FIFO you *read* with `O_RDONLY | O_NONBLOCK` before the writer opens it.
   Open the FIFO you *write* with `O_WRONLY | O_NONBLOCK`, and retry when it fails
   with `ENXIO` (the reader isn't open yet).
3. Ignore `SIGPIPE` and handle `EPIPE`.
4. In the shared MainWindow: `tabs->addTab(new GeneratorsTab, "Generators")`, and
   connect `shutdownRequested()` to the code that shuts down all modules.

## Test cases

| Test (from the specification) | How to run | Expected |
|---|---|---|
| H1: start request through fork/exec, pipe and FIFO | `make test` (T1), or GUI "Request start" | Unit goes STARTING → ONLINE, and the log shows the worker's reply |
| H2: worker killed, then SIGINT | `make test` (T4, T5), or GUI "Kill worker" and then Ctrl+C in the terminal | Worker is reaped by SIGCHLD with no zombie, in-flight starts become FAULT, the worker respawns, and SIGINT removes the FIFOs and exits |

Manual checks for the viva:

```bash
./bin/gen_cli &                     # note the pid
kill -USR1 <pid>                    # capacity update
pkill -9 -f "generator_worker /tmp" # crash the worker
ps -o pid,stat,cmd --ppid <pid>     # no 'Z' (zombie) entries
cat /tmp/grid_gen_to_dist.fifo      # act as the Distribution module
echo "DEMAND 700" > /tmp/grid_meter_to_gen.fifo   # act as the Smart Meters module
kill -INT <pid>; ls /tmp/grid_*     # FIFOs are gone
```
