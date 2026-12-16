# Smart Meters & Billing Module

This directory contains the **Smart Meters & Billing** module for the Smart Power Grid Controller semester project (Stage 4A IPC pipeline + Stage 4B multithreaded billing worker).

## Directory Structure

- `include/` — Shared header (`meter_common.h`) defining the FIFO path, `MeterRecord`, record parser, and safe I/O helpers.
- `src/` — C++17 implementations for `meter_controller`, `meter_worker`, and the multithreaded `billing_worker`.
- `build/` — Compiled executables (`meter_controller`, `meter_worker`, `billing_worker`).
- `README.md` — Module overview, architecture, synchronization, and build/run instructions.

## Architecture (Stages 4A & 4B)

1. **`meter_controller`** creates the named FIFO `/tmp/grid_meters.fifo` (via `mkfifo()`) and an unnamed pipe (`pipe()`), spawns `billing_worker` and `meter_worker` with `fork()` + `execv()`, writes sample meter records (`meter_id,consumption_kwh,rate_per_kwh`) into the unnamed pipe, closes the write end, reaps both children via `waitpid()`, and unlinks the FIFO if it created it.
2. **`meter_worker`** reads records from the unnamed pipe (`STDIN_FILENO`) and forwards them into `/tmp/grid_meters.fifo` until EOF.
3. **`billing_worker`** runs two joinable POSIX threads (`pthread_t`) concurrently inside the billing process:
   - **Thread 1 — Meter Reader (`meter_reader_thread`)**: Opens `/tmp/grid_meters.fifo`, reads incoming records until EOF (handling partial reads and `EINTR`), parses each line with `parse_meter_record()`, pushes valid `MeterRecord` items onto the shared queue, posts on the semaphore for each enqueued item, and signals completion (`reader_done = true`) plus a wake-up `sem_post()` at EOF or on error.
   - **Thread 2 — Billing Processor (`billing_processor_thread`)**: Waits on the semaphore (`sem_wait()`, retrying on `EINTR`), pops records from the shared queue, calculates each meter's bill (`consumption_kwh * rate_per_kwh`), updates the running invoice total and processed-record count, prints individual invoices, and prints the final billing summary once `reader_done` is set and the queue is empty.

## Thread Synchronization & Attributes

- **Shared Queue**: `std::queue<MeterRecord>` shared between the reader and processor threads.
- **Mutexes (`pthread_mutex_t`)**:
  - `queue_mutex` protects `record_queue`, `reader_done`, and `reader_ok`.
  - `totals_mutex` protects `total_bill` and `record_count`.
  - The two mutexes are never nested simultaneously, avoiding lock-order deadlocks.
- **Semaphore (`sem_t`)**: `items_sem` notifies `billing_processor_thread` whenever a record is pushed or when `meter_reader_thread` finishes at EOF/error.
- **Custom Thread Attribute**: `meter_reader_thread` is configured with a **2 MB** (`2 * 1024 * 1024` bytes) stack using `pthread_attr_init()`, `pthread_attr_setstacksize()`, `pthread_create()`, and `pthread_attr_destroy()`. Both threads remain joinable and are joined via `pthread_join()` before synchronization primitives are destroyed.

## Build & Run

From `/home/zero/SmartPowerGrid/smart_meters`:

```bash
make clean
make
make run
```
