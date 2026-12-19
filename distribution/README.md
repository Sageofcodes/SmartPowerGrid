# Module 2: Distribution Controller

Smart Power Grid Controller (B19), Operating Systems Lab CS-325L
Owner: **Umair Aslam (242791)**

The Distribution Controller monitors six distribution feeders. It routes the
available generation to them in priority order, isolates feeders when a fault
is signalled, and runs a queue of feeder service operations (switching,
transfers, inspections, restorations and maintenance) with **Round Robin** or
**SJF** scheduling. Each feeder is simulated by its own worker process, created
with fork + exec.

## Build and run (Ubuntu / WSL)

```bash
sudo apt install build-essential qt6-base-dev python3-matplotlib   # Qt 5 also works

make                 # bin/feeder_worker, bin/dist_cli, bin/dist_experiment, bin/libdistribution.a
make test            # automated tests (27 checks)
make graph           # results/rr_vs_sjf.csv + .png
make gui             # gui/distribution_gui (Qt tab in its own window)

./bin/dist_cli                      # terminal version, type `help`
cd gui && ./distribution_gui        # GUI version (add --demo to queue work and inject a fault)
```

## Files

| Path | What it is |
|---|---|
| `include/distribution.h` | Public API used by the GUI and the CLI |
| `include/dist_sched.h`, `src/dist_sched.c` | M6: Round Robin and SJF, the simulator and the workload generator |
| `src/distribution.c` | The module: processes, IPC, signals, threads, synchronization and routing |
| `src/feeder_worker.c` | The child program, one per feeder, started with fork + exec |
| `src/dist_cli.c` | Terminal driver for headless testing and the viva |
| `src/dist_experiment.c`, `tools/plot_experiment.py` | M6 experiment and graph |
| `gui/` | M7: `DistributionTab`, `DistExperimentGraph`, a stand-alone `main.cpp` and the `.pro` file |
| `tests/run_tests.sh` | Automated tests for the specification's test cases |

## Feeders

| ID | Feeder | Priority | Critical (never shed) | Base load |
|---|---|---|---|---|
| 1 | Hospital-Grid | 1 | yes | 80 MW |
| 2 | Water-Works | 1 | yes | 60 MW |
| 3 | Residential-N | 3 | | 250 MW |
| 4 | Commercial | 4 | | 200 MW |
| 5 | Industrial | 5 | | 300 MW |
| 6 | Residential-S | 3 | | 220 MW |

**Routing:** the supply comes from the Generators FIFO. If no data arrives, the
assumed supply is used (900 MW by default). It is given out in priority order,
and a feeder that gets less than its demand is shown as UNDERSUPPLIED.

**Feeder operations** and their service times (the CPU bursts for M6): SWITCH
400 ms, TRANSFER 1000 ms, INSPECT 1500 ms, RESTORE 2500 ms, MAINTENANCE 4000 ms.

## Where each requirement is implemented

| Req. | Implementation (in `src/distribution.c` unless noted) |
|---|---|
| **M1 Processes** | `spawn_feeder()`: one `fork()` + `execl("feeder_worker")` **per feeder** (6 children). The SIGCHLD handler loops over the feeder PIDs with `waitpid(pid, …, WNOHANG)`. `dist_shutdown()` sends QUIT and then reaps **every** child, and kills any that do not exit. |
| **M2 IPC** | **One unnamed pipe per feeder** (`pipe2(O_CLOEXEC)`): the dispatcher sends `WORK`/`ISOLATE`/`SHED`/`RECLOSE`/`QUIT`. **Named FIFO** `/tmp/grid_distribution.fifo` is shared by all workers for `LOAD`/`DONE`/`BREAKER`/`HELLO`. Each line is shorter than `PIPE_BUF`, so writes from different workers never interleave. The module also reads `/tmp/grid_gen_to_dist.fifo` and writes `/tmp/grid_dist_to_meter.fifo`. |
| **M3 Signals** | **SIGUSR2** flags a feeder fault. `dist_inject_fault()` sends it with `sigqueue()`, carrying the feeder ID in `si_value`. A plain `kill -USR2` faults the most heavily loaded feeder. The monitor thread then isolates that feeder and queues a RESTORE. **SIGCHLD** reaps only this module's children. **SIGINT** shuts the module down. Handlers chain to the previous handler, and SIGPIPE is ignored. |
| **M4 Threads** | `monitor_thread` is created with a **non-default stack size** (`pthread_attr_setstacksize`, 256 KB; the log prints the size the thread actually got). It `poll()`s both FIFOs, handles the signal flags, routes supply and publishes to Smart Meters. `dispatch_thread` runs the operation queue. |
| **M5 Sync** | **Semaphores** form a bounded buffer: `g_free_slots` (16) limits queued feeder operations and `g_pending` counts waiting ones. Producers use `sem_trywait`, so a full queue rejects the request instead of freezing the GUI. The dispatcher is the consumer. **Mutex** `g_lock` protects feeder states and routing data, and a condition variable lets the dispatcher wait for `DONE`. |
| **M6 Algorithms** | `dsched_select()` is used by the live dispatcher: RR serves the front of the queue for one 500 ms quantum and re-queues the request if unfinished, while SJF serves the shortest remaining job to completion. `dsched_simulate()` runs the experiment. Graph: `results/rr_vs_sjf.png`. |
| **M7 GUI** | `gui/DistributionTab` uses a notify pipe and `QSocketNotifier`, and copies a snapshot under the mutex, so the GUI never blocks. The experiment runs on a background `std::thread`. |
| **xv6** | `setgridquota()` and tick-budget accounting in the scheduler. See `../xv6/README.md`. |
| **Extra feature (Umair's part)** | `dist_shed_stage()` disconnects one non-critical feeder per call, lowest priority first and largest load among equals. `dist_restore_stage()` reconnects them in reverse order, so the most important comes back first. Critical feeders are never shed. |

## Experiment result (M6)

![RR vs SJF](results/rr_vs_sjf.png)

There are 50 random workloads for each X value. Inter-arrival times are
exponential with a mean of 2 s, and service times are the five operation types.
There is one crew, and Round Robin uses a 500 ms quantum.

* **SJF has about half the average waiting time** (5.7 s vs 12.0 s at 160
  requests). This is expected, because SJF is optimal for average waiting time.
* **Round Robin answers each request about 2× sooner** (3.0 s vs 5.7 s response
  time). It also never lets a long MAINTENANCE job hold up a 400 ms SWITCH. SJF
  can starve long jobs while short ones keep arriving.

## Data formats for integration (`\n` terminated)

| FIFO | Direction | Lines |
|---|---|---|
| `/tmp/grid_gen_to_dist.fifo` | Hamza → Umair | `GEN <available_mw> <reserve_mw> <standby_mw> <online_units> <total_units>` |
| `/tmp/grid_dist_to_meter.fifo` | Umair → Fahad, every 1 s, sent as one atomic block | one `FEEDER <id> <state> <demand_mw> <alloc_mw> <priority> <critical>` line per feeder, then `DIST <supply> <demand> <allocated> <unserved> <shed_count> <isolated_count>` |

`<state>` is one of `ENERGIZED UNDERSUPPLIED SHED ISOLATED COMM_LOST`.

**Integration rule (checked with both modules running in one process):** each
module's SIGCHLD handler reaps only its own PIDs and then chains to the previous
handler. In the shared MainWindow, shut the modules down in the **reverse order
of `*_init()`**, so that each module restores the handlers it replaced.

## Test cases

| Test (from the specification) | How to run | Expected |
|---|---|---|
| U1: multiple feeder requests, both algorithms | `make test` (T1), or GUI "Queue 10 random operations" with each algorithm, plus `make graph` | All requests complete, live waiting and response times are shown for RR and SJF, and the graph is produced |
| U2: feeder fault + SIGUSR2, then close the feeder channel | `make test` (T2, T3), or GUI "Fault on feeder" then "Close feeder channel" | The feeder is isolated and a RESTORE is queued. The closed pipe makes the worker exit, SIGCHLD reaps it, the feeder becomes COMM LOST, new requests for it are rejected, nothing hangs and there are no zombies |

Manual checks for the viva:

```bash
./bin/dist_cli &                                   # note the pid
kill -USR2 <pid>                                   # fault on the busiest feeder
ps -o pid,stat,cmd --ppid <pid>                    # 6 feeder_worker children, no Z
cat /tmp/grid_dist_to_meter.fifo                   # act as the Smart Meters module
echo "GEN 700 0 0 3 6" > /tmp/grid_gen_to_dist.fifo   # act as the Generators module
kill -INT <pid>; ls /tmp/grid_*                    # FIFOs are gone
```
