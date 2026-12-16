# Smart Meters & Billing Module

This directory contains the **Smart Meters & Billing** module for the Smart Power Grid Controller semester project (Stage 4A IPC pipeline, Stage 4B multithreaded billing worker, Stage 4C POSIX signal handling, and Stage 4D CPU job scheduling simulation).

## Directory Structure

- `include/` — Shared headers (`meter_common.h` for IPC/records/I/O, `meter_scheduler.h` for Stage 4D SRTF/HRRN scheduling interfaces).
- `src/` — C++17 implementations for `meter_controller`, `meter_worker`, `billing_worker`, `meter_scheduler`, and `scheduler_benchmark`.
- `scripts/` — Python plotting script (`plot_scheduling.py`) generating the SRTF vs. HRRN performance graph.
- `results/` — Generated benchmark CSV (`scheduling_comparison.csv`) and comparison chart (`scheduling_comparison.png`).
- `build/` — Compiled executables (`meter_controller`, `meter_worker`, `billing_worker`, `scheduler_benchmark`).
- `README.md` — Module overview, architecture, synchronization, signal handling, scheduling algorithms, and build/run instructions.

## Architecture (Stages 4A, 4B & 4C)

1. **`meter_controller`** creates the named FIFO `/tmp/grid_meters.fifo` (via `mkfifo()`) and an unnamed pipe (`pipe()`), spawns `billing_worker` and `meter_worker` with `fork()` + `execv()`, writes sample meter records (`meter_id,consumption_kwh,rate_per_kwh`) into the unnamed pipe, closes the write end, reaps both children via `waitpid()`, and unlinks the FIFO only if this run created it.
2. **`meter_worker`** reads newline-delimited meter records from the unnamed pipe (`STDIN_FILENO`), forwards complete records into `/tmp/grid_meters.fifo`, tracks the count of forwarded readings, and reports periodic `SIGALRM` snapshots.
3. **`billing_worker`** runs two joinable POSIX threads (`pthread_t`) concurrently inside the billing process:
   - **Thread 1 — Meter Reader (`meter_reader_thread`)**: Opens `/tmp/grid_meters.fifo`, reads incoming records until EOF or `SIGINT` (handling partial reads and `EINTR`), parses each line with `parse_meter_record()`, pushes valid `MeterRecord` items onto the shared queue, posts on the semaphore for each enqueued item, and signals completion (`reader_done = true`) plus a wake-up `sem_post()`.
   - **Thread 2 — Billing Processor (`billing_processor_thread`)**: Waits on the semaphore (`sem_wait()`, retrying on `EINTR`), pops records from the shared queue, calculates each meter's bill (`consumption_kwh * rate_per_kwh`), updates the running invoice total and processed-record count, prints individual invoices, drains any already-queued items on shutdown, and prints the final billing summary once `reader_done` is set and the queue is empty.

## Thread Synchronization & Attributes

- **Shared Queue**: `std::queue<MeterRecord>` shared between the reader and processor threads.
- **Mutexes (`pthread_mutex_t`)**:
  - `queue_mutex` protects `record_queue`.
  - `totals_mutex` protects `total_bill` and `record_count`.
  - Completion and status flags (`reader_done`, `reader_ok`, `processor_ok`, `sem_fatal`) use `std::atomic<bool>` with acquire/release ordering so completion visibility never depends on acquiring `queue_mutex`.
- **Semaphore (`sem_t`)**: `items_sem` notifies `billing_processor_thread` whenever a record is pushed (posted under `queue_mutex` prior to pushing) or when `meter_reader_thread` finishes at EOF/`SIGINT`/error.
- **Custom Thread Attribute**: `meter_reader_thread` is configured with a **2 MB** (`2 * 1024 * 1024` bytes) stack using `pthread_attr_init()`, `pthread_attr_setstacksize()`, `pthread_create()`, and `pthread_attr_destroy()`. Both threads remain joinable and are joined via `pthread_join()` before synchronization primitives are destroyed (or skipped on join/cancel failure via fail-fast exit).

## Signal Handling (Stage 4C)

All signal handlers installed via `sigaction()` (with `sa_flags = 0`, no `SA_RESTART`) are strictly async-signal-safe and only set `volatile sig_atomic_t` flags—no `printf()`, allocation, or locking occurs inside signal handlers.

- **`SIGALRM` — Periodic Meter Snapshots (`meter_worker`)**:
  - Configured with `setitimer(ITIMER_REAL, ...)` firing every `200 ms`.
  - The `SIGALRM` handler sets `g_snapshot_requested = 1`.
  - During normal execution, `meter_worker` checks `g_snapshot_requested`, clears it, and prints `[meter_worker] [Snapshot] Readings forwarded so far: <count>`.
  - During cleanup, `meter_worker` disables the timer (`setitimer()` with zeroed intervals) before closing descriptors and exiting.
- **`SIGINT` — Graceful Pipeline Shutdown**:
  - **`meter_controller`**: Stops sending further readings, closes the pipe write end once, and sends `SIGINT` to `meter_worker` first. If `meter_worker` already opened `/tmp/grid_meters.fifo`, it closes its write descriptor and exits `0`, and `meter_controller` waits without any arbitrary timeout so `billing_worker` receives EOF and drains every queued record. If `meter_worker` receives `SIGINT` before opening the FIFO, it exits with status `2` (`METER_EXIT_SIGINT_BEFORE_FIFO_OPEN`); `meter_controller` recognizes that expected shutdown status and sends `SIGINT` to `billing_worker` so it unblocks from `open()` cleanly. Unexpected non-zero child failures still clean up via `SIGTERM` and `waitpid()`, and `/tmp/grid_meters.fifo` is unlinked only if this run created it.
  - **`meter_worker`**: Stops reading new input, avoids forwarding any incomplete trailing line fragment so already-forwarded records remain valid, disables the `SIGALRM` timer, closes `STDIN_FILENO` and `fifo_fd` (if opened) once, and exits `0` (or `2` if `SIGINT` occurred before opening the FIFO).
  - **`billing_worker`**: Keeps `SIGINT` blocked in `main()` and `billing_processor_thread` via `pthread_sigmask()`, unblocking `SIGINT` in `meter_reader_thread` so blocking FIFO I/O interrupts promptly. On `SIGINT`, the reader stops accepting new FIFO input, closes `fifo_fd`, and notifies `billing_processor_thread`, which finishes processing already-queued records before both threads are joined and synchronization primitives are destroyed.

## Scheduling Simulation (Stage 4D / M6)

`meter_scheduler` provides a standalone CPU job-scheduling simulation module (`schedule_srtf()` and `schedule_hrrn()`) for meter/billing workloads (`MeterJob`). This simulates scheduling of meter/billing jobs in **simulated milliseconds (`1 tick = 1 ms`)** and is intentionally decoupled from the Linux OS kernel's scheduling of `meter_controller`, `meter_worker`, and `billing_worker` processes.

- **SRTF (`schedule_srtf`)**: Preemptive scheduling that always executes the ready job (`arrival_time <= current_time`) with the smallest `remaining_time`. Ties break deterministically by earlier `arrival_time` (preserving the currently running job over a same-remaining-time arrival), then smaller `job_id`.
- **HRRN (`schedule_hrrn`)**: Non-preemptive scheduling that selects the ready job maximizing `(Waiting Time + Burst Time) / Burst Time`, compared via exact 64-bit integer cross-multiplication. Ties break deterministically by earlier `arrival_time`, then smaller `job_id`.
- **Benchmark & Graph**: `scheduler_benchmark` runs unit tests (empty, single job, simultaneous arrivals, equal bursts, SRTF preemption, HRRN aging selection, and input validation), prints sample comparison tables, and exports workload scaling results (`5, 10, 20, 40, 60, 80, 100` jobs generated deterministically with fixed seed `42`) to `results/scheduling_comparison.csv`. `scripts/plot_scheduling.py` renders `results/scheduling_comparison.png`.

## Build & Run

From `/home/zero/SmartPowerGrid/smart_meters`:

```bash
make clean
make
make run       # Runs the Stage 4A-4C IPC/pthread/signal pipeline
make schedule  # Runs Stage 4D scheduler tests, benchmark CSV, and comparison PNG
```

To test periodic `SIGALRM` snapshots and mid-stream `SIGINT` graceful shutdown:

```bash
./build/meter_controller --delay-ms 350 &
pid=$!
sleep 0.9
kill -INT "$pid"
wait "$pid"
```
