#include "meter_common.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <pthread.h>
#include <queue>
#include <semaphore.h>
#include <string>
#include <time.h>
#include <unistd.h>

namespace {

constexpr std::size_t READER_STACK_SIZE_BYTES = 2U * 1024U * 1024U; // 2 MB
constexpr long REPORT_INTERVAL_MS = 1000;   // detached reporter period

// Signal-safe shutdown flag set only by the SIGINT handler.
volatile sig_atomic_t g_shutdown_requested = 0;

void handle_sigint(int /*sig*/) {
    g_shutdown_requested = 1;
}

bool install_sigint_handler() {
    struct sigaction sa {};
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    // Keep SA_RESTART disabled so SIGINT interrupts blocking open/read in
    // meter_reader_thread with EINTR.
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, nullptr) == -1) {
        std::perror("billing_worker sigaction SIGINT");
        return false;
    }
    return true;
}

// Shared synchronization state between Thread 1 (Meter Reader) and
// Thread 2 (Billing Processor).
struct BillingSharedState {
    std::queue<MeterRecord> record_queue;
    pthread_mutex_t queue_mutex;
    pthread_mutex_t totals_mutex;
    sem_t items_sem;

    std::atomic<bool> reader_done{false};
    std::atomic<bool> reader_ok{true};
    std::atomic<bool> processor_ok{true};
    std::atomic<bool> sem_fatal{false};

    int record_count = 0;
    double total_bill = 0.0;

    // Per-customer billing summary (protected by totals_mutex).
    struct CustomerTotals {
        int readings = 0;
        double kwh = 0.0;
        double amount = 0.0;
    };
    std::map<int, CustomerTotals> customers;

    // Detached reporter thread (M4: detached-state attribute). It cannot be
    // joined, so it posts reporter_exited when it leaves; main() waits on that
    // before destroying totals_mutex.
    std::atomic<bool> reporter_stop{false};
    sem_t reporter_exited;
};

void print_pthread_error(const char *context, int err) {
    std::fprintf(stderr, "[billing_worker] %s: %s\n", context, std::strerror(err));
}

// Push a parsed MeterRecord onto the shared queue and notify the billing processor.
// sem_post() runs inside queue_mutex before pushing so a failed post never leaves
// an un-notified record in record_queue.
bool enqueue_record(BillingSharedState &state, const MeterRecord &rec) {
    int rc = pthread_mutex_lock(&state.queue_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_lock(queue_mutex)", rc);
        state.reader_ok.store(false, std::memory_order_release);
        return false;
    }

    if (sem_post(&state.items_sem) == -1) {
        std::perror("[billing_worker] sem_post(enqueue)");
        state.reader_ok.store(false, std::memory_order_release);
        int unlock_rc = pthread_mutex_unlock(&state.queue_mutex);
        if (unlock_rc != 0) {
            print_pthread_error("pthread_mutex_unlock(queue_mutex)", unlock_rc);
        }
        return false;
    }

    state.record_queue.push(rec);

    rc = pthread_mutex_unlock(&state.queue_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_unlock(queue_mutex)", rc);
        state.reader_ok.store(false, std::memory_order_release);
        return false;
    }

    return true;
}

// Parse a single text line and enqueue it if non-empty.
bool parse_and_enqueue_line(BillingSharedState &state, const std::string &line) {
    if (line.empty()) {
        return true;
    }

    MeterRecord rec {};
    if (!parse_meter_record(line, rec)) {
        std::fprintf(stderr, "[billing_worker] Malformed record: '%s'\n", line.c_str());
        return false;
    }

    return enqueue_record(state, rec);
}

// Signal to the billing processor that the reader has finished (EOF, SIGINT, or error).
// Uses atomic flags so completion is always visible even without queue_mutex.
// If sem_post() fails here, marks sem_fatal so main() executes a fatal-error
// shutdown (cancelling billing_processor at its sem_wait() cancellation point).
bool signal_reader_finished(BillingSharedState &state, bool reader_succeeded) {
    if (!reader_succeeded) {
        state.reader_ok.store(false, std::memory_order_release);
    }
    state.reader_done.store(true, std::memory_order_release);

    // Post an extra wake-up token so billing_processor exits even if the queue is empty.
    if (sem_post(&state.items_sem) == -1) {
        std::perror("[billing_worker] FATAL: sem_post(finish)");
        state.reader_ok.store(false, std::memory_order_release);
        state.sem_fatal.store(true, std::memory_order_release);
        return false;
    }
    return true;
}

// Thread 1 (Meter Reader):
// Unblocks SIGINT so process-directed SIGINT interrupts blocking FIFO I/O here,
// reads meter records until EOF or SIGINT, parses them, pushes valid records
// into the shared queue, and notifies Thread 2 via sem_post().
void *meter_reader_thread(void *arg) {
    auto *state = static_cast<BillingSharedState *>(arg);
    bool ok = true;

    sigset_t sigint_set;
    sigemptyset(&sigint_set);
    sigaddset(&sigint_set, SIGINT);
    int mask_rc = pthread_sigmask(SIG_UNBLOCK, &sigint_set, nullptr);
    if (mask_rc != 0) {
        print_pthread_error("pthread_sigmask(UNBLOCK SIGINT)", mask_rc);
        signal_reader_finished(*state, false);
        return nullptr;
    }

    // Open the named FIFO for reading; blocks until meter_worker opens it for writing.
    int fifo_fd = -1;
    while (g_shutdown_requested == 0) {
        fifo_fd = open(GRID_METER_FIFO, O_RDONLY);
        if (fifo_fd != -1) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        std::perror("billing_worker open FIFO");
        signal_reader_finished(*state, false);
        return nullptr;
    }

    if (g_shutdown_requested != 0 && fifo_fd == -1) {
        signal_reader_finished(*state, true);
        return nullptr;
    }

    char buffer[256];
    std::string pending;

    // Read meter records from the FIFO until EOF or SIGINT, handling partial reads and EINTR.
    while (g_shutdown_requested == 0) {
        ssize_t n = read(fifo_fd, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("billing_worker read FIFO");
            ok = false;
            break;
        }
        if (n == 0) {
            // EOF: meter_worker closed the FIFO write end.
            break;
        }

        pending.append(buffer, static_cast<std::size_t>(n));

        std::size_t newline_pos = 0;
        while ((newline_pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline_pos);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!parse_and_enqueue_line(*state, line)) {
                ok = false;
                break;
            }
            pending.erase(0, newline_pos + 1);
        }
        if (!ok) {
            break;
        }
    }

    // Handle a trailing record only on normal EOF (never parse a partial fragment on SIGINT).
    if (ok && g_shutdown_requested == 0 && !pending.empty()) {
        if (!parse_and_enqueue_line(*state, pending)) {
            ok = false;
        }
    }

    // Descriptor closure: close the FIFO read descriptor cleanly without double-closing.
    if (fifo_fd != -1) {
        if (!close_fd(fifo_fd, "billing_worker close FIFO")) {
            ok = false;
        }
        fifo_fd = -1;
    }

    if (!signal_reader_finished(*state, ok)) {
        ok = false;
    }
    return nullptr;
}

// Thread 2 (Billing Processor):
// Waits on items_sem, pops records from the shared queue, calculates bills,
// updates protected totals, prints invoices, and prints the final billing summary
// after draining any already-queued records.
void *billing_processor_thread(void *arg) {
    auto *state = static_cast<BillingSharedState *>(arg);
    bool ok = true;

    // Keep cancellation disabled everywhere except inside sem_wait() so fatal
    // shutdown cancellation can never interrupt while holding a mutex or stdio lock.
    int cs_rc = pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    if (cs_rc != 0) {
        print_pthread_error("pthread_setcancelstate(DISABLE)", cs_rc);
        state->processor_ok.store(false, std::memory_order_release);
        return nullptr;
    }
    int ct_rc = pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, nullptr);
    if (ct_rc != 0) {
        print_pthread_error("pthread_setcanceltype(DEFERRED)", ct_rc);
        state->processor_ok.store(false, std::memory_order_release);
        return nullptr;
    }

    while (true) {
        while (true) {
            cs_rc = pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
            if (cs_rc != 0) {
                print_pthread_error("pthread_setcancelstate(ENABLE)", cs_rc);
                ok = false;
                break;
            }
            int sem_rc = sem_wait(&state->items_sem);
            cs_rc = pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
            if (cs_rc != 0) {
                print_pthread_error("pthread_setcancelstate(DISABLE)", cs_rc);
                ok = false;
                break;
            }
            if (sem_rc == 0) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            std::perror("[billing_worker] sem_wait");
            ok = false;
            break;
        }
        if (!ok) {
            break;
        }

        bool have_record = false;
        bool done = false;
        MeterRecord rec {};

        int rc = pthread_mutex_lock(&state->queue_mutex);
        if (rc != 0) {
            print_pthread_error("pthread_mutex_lock(queue_mutex in processor)", rc);
            ok = false;
            break;
        }

        if (!state->record_queue.empty()) {
            rec = state->record_queue.front();
            state->record_queue.pop();
            have_record = true;
        } else if (state->reader_done.load(std::memory_order_acquire)) {
            done = true;
        }

        rc = pthread_mutex_unlock(&state->queue_mutex);
        if (rc != 0) {
            print_pthread_error("pthread_mutex_unlock(queue_mutex in processor)", rc);
            ok = false;
            break;
        }

        if (done) {
            break;
        }
        if (!have_record) {
            continue;
        }

        double bill = rec.consumption_kwh * rec.rate_per_kwh;

        rc = pthread_mutex_lock(&state->totals_mutex);
        if (rc != 0) {
            print_pthread_error("pthread_mutex_lock(totals_mutex)", rc);
            ok = false;
            break;
        }

        state->total_bill += bill;
        state->record_count++;
        BillingSharedState::CustomerTotals &cust = state->customers[rec.meter_id];
        cust.readings++;
        cust.kwh += rec.consumption_kwh;
        cust.amount += bill;

        rc = pthread_mutex_unlock(&state->totals_mutex);
        if (rc != 0) {
            print_pthread_error("pthread_mutex_unlock(totals_mutex)", rc);
            ok = false;
            break;
        }

        std::printf("[billing_worker] Meter %d | Consumption: %.2f kWh | Rate: $%.2f/kWh | Bill: $%.2f\n",
                    rec.meter_id, rec.consumption_kwh, rec.rate_per_kwh, bill);
        std::fflush(stdout);
    }

    int final_count = 0;
    double final_total = 0.0;
    int rc = pthread_mutex_lock(&state->totals_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_lock(totals_mutex summary)", rc);
        ok = false;
    } else {
        final_count = state->record_count;
        final_total = state->total_bill;
        rc = pthread_mutex_unlock(&state->totals_mutex);
        if (rc != 0) {
            print_pthread_error("pthread_mutex_unlock(totals_mutex summary)", rc);
            ok = false;
        }
    }

    if (ok) {
        std::printf("[billing_worker] Processed %d records | Total Billing Amount: $%.2f\n",
                    final_count, final_total);
    }

    state->processor_ok.store(ok, std::memory_order_release);
    return nullptr;
}

// Print running totals and the per-customer billing summary (copied under
// totals_mutex, printed outside it).
void print_customer_summary(BillingSharedState &state, const char *tag) {
    int count = 0;
    double total = 0.0;
    std::map<int, BillingSharedState::CustomerTotals> copy;
    int rc = pthread_mutex_lock(&state.totals_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_lock(totals_mutex reporter)", rc);
        return;
    }
    count = state.record_count;
    total = state.total_bill;
    copy = state.customers;
    pthread_mutex_unlock(&state.totals_mutex);

    std::printf("[billing_worker] [%s] records=%d customers=%zu total=$%.2f\n",
                tag, count, copy.size(), total);
    for (const auto &kv : copy) {
        std::printf("[billing_worker] [Customer] Meter %d | readings %d | %.2f kWh | $%.2f\n",
                    kv.first, kv.second.readings, kv.second.kwh, kv.second.amount);
    }
    std::fflush(stdout);
}

// Thread 3 (Billing Reporter), created DETACHED:
// every REPORT_INTERVAL_MS prints the running totals and per-customer summary,
// then prints the final customer billing summary when asked to stop.
void *billing_reporter_thread(void *arg) {
    auto *state = static_cast<BillingSharedState *>(arg);
    long waited_ms = 0;
    while (!state->reporter_stop.load(std::memory_order_acquire)) {
        struct timespec ts {0, 100L * 1000000L};   // check stop flag every 100 ms
        nanosleep(&ts, nullptr);
        waited_ms += 100;
        if (waited_ms >= REPORT_INTERVAL_MS) {
            waited_ms = 0;
            print_customer_summary(*state, "Totals");
        }
    }
    print_customer_summary(*state, "Final customer summary");
    sem_post(&state->reporter_exited);   // last action: main may now clean up
    return nullptr;
}

// Stop the detached reporter and wait (bounded) until it has left.
bool stop_reporter(BillingSharedState &state) {
    state.reporter_stop.store(true, std::memory_order_release);
    struct timespec dl {};
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 3;
    while (sem_timedwait(&state.reporter_exited, &dl) == -1) {
        if (errno == EINTR) {
            continue;
        }
        std::perror("[billing_worker] sem_timedwait(reporter_exited)");
        return false;
    }
    return true;
}

bool destroy_sync_objects(BillingSharedState &state) {
    bool ok = true;

    if (sem_destroy(&state.reporter_exited) == -1) {
        std::perror("[billing_worker] sem_destroy(reporter_exited)");
        ok = false;
    }
    if (sem_destroy(&state.items_sem) == -1) {
        std::perror("[billing_worker] sem_destroy");
        ok = false;
    }

    int rc = pthread_mutex_destroy(&state.totals_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_destroy(totals_mutex)", rc);
        ok = false;
    }

    rc = pthread_mutex_destroy(&state.queue_mutex);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_destroy(queue_mutex)", rc);
        ok = false;
    }

    return ok;
}

} // namespace

int main() {
    // Data-flow direction:
    //   /tmp/grid_meters.fifo -> meter_reader_thread -> shared queue (items_sem)
    //   -> billing_processor_thread -> billing invoices & summary.

    // SIGINT is inherited blocked from meter_controller during startup so it
    // cannot terminate the process before install_sigint_handler() runs.
    if (!install_sigint_handler()) {
        return 1;
    }

    // Keep SIGINT blocked in main and billing_processor_thread (also safe when
    // started standalone); meter_reader_thread is the only thread that unblocks
    // SIGINT so FIFO I/O interrupts cleanly while queued records drain.
    sigset_t sigint_set;
    sigemptyset(&sigint_set);
    sigaddset(&sigint_set, SIGINT);
    int mask_rc = pthread_sigmask(SIG_BLOCK, &sigint_set, nullptr);
    if (mask_rc != 0) {
        print_pthread_error("pthread_sigmask(BLOCK SIGINT)", mask_rc);
        return 1;
    }

    BillingSharedState state {};

    // Initialize mutexes and semaphore before creating threads.
    int rc = pthread_mutex_init(&state.queue_mutex, nullptr);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_init(queue_mutex)", rc);
        return 1;
    }

    rc = pthread_mutex_init(&state.totals_mutex, nullptr);
    if (rc != 0) {
        print_pthread_error("pthread_mutex_init(totals_mutex)", rc);
        pthread_mutex_destroy(&state.queue_mutex);
        return 1;
    }

    if (sem_init(&state.items_sem, 0, 0) == -1) {
        std::perror("[billing_worker] sem_init");
        pthread_mutex_destroy(&state.totals_mutex);
        pthread_mutex_destroy(&state.queue_mutex);
        return 1;
    }
    if (sem_init(&state.reporter_exited, 0, 0) == -1) {
        std::perror("[billing_worker] sem_init(reporter_exited)");
        sem_destroy(&state.items_sem);
        pthread_mutex_destroy(&state.totals_mutex);
        pthread_mutex_destroy(&state.queue_mutex);
        return 1;
    }

    // Thread 3: billing reporter with the DETACHED-state attribute.
    pthread_attr_t detached_attr;
    rc = pthread_attr_init(&detached_attr);
    if (rc == 0) {
        rc = pthread_attr_setdetachstate(&detached_attr, PTHREAD_CREATE_DETACHED);
    }
    pthread_t reporter_tid {};
    if (rc == 0) {
        rc = pthread_create(&reporter_tid, &detached_attr, billing_reporter_thread, &state);
    }
    pthread_attr_destroy(&detached_attr);
    if (rc != 0) {
        print_pthread_error("pthread_create(billing_reporter, detached)", rc);
        sem_destroy(&state.reporter_exited);
        sem_destroy(&state.items_sem);
        pthread_mutex_destroy(&state.totals_mutex);
        pthread_mutex_destroy(&state.queue_mutex);
        return 1;
    }

    // Configure non-default 2 MB stack size attribute for meter_reader_thread.
    pthread_attr_t reader_attr;
    rc = pthread_attr_init(&reader_attr);
    if (rc != 0) {
        print_pthread_error("pthread_attr_init", rc);
        stop_reporter(state);
        destroy_sync_objects(state);
        return 1;
    }

    rc = pthread_attr_setstacksize(&reader_attr, READER_STACK_SIZE_BYTES);
    if (rc != 0) {
        print_pthread_error("pthread_attr_setstacksize", rc);
        pthread_attr_destroy(&reader_attr);
        stop_reporter(state);
        destroy_sync_objects(state);
        return 1;
    }

    // Create joinable Thread 2 (Billing Processor) first so if Thread 1 creation
    // fails, Thread 2 can be woken cleanly via reader_done + sem_post and joined.
    pthread_t processor_tid {};
    rc = pthread_create(&processor_tid, nullptr, billing_processor_thread, &state);
    if (rc != 0) {
        print_pthread_error("pthread_create(billing_processor)", rc);
        pthread_attr_destroy(&reader_attr);
        stop_reporter(state);
        destroy_sync_objects(state);
        return 1;
    }

    // Create joinable Thread 1 (Meter Reader) with the 2 MB stack attribute.
    pthread_t reader_tid {};
    int reader_create_rc = pthread_create(&reader_tid, &reader_attr, meter_reader_thread, &state);

    int attr_destroy_rc = pthread_attr_destroy(&reader_attr);
    if (attr_destroy_rc != 0) {
        print_pthread_error("pthread_attr_destroy", attr_destroy_rc);
    }

    if (reader_create_rc != 0) {
        print_pthread_error("pthread_create(meter_reader)", reader_create_rc);
        if (!signal_reader_finished(state, false)) {
            std::fprintf(stderr,
                         "[billing_worker] Fatal semaphore notification failure; cancelling billing_processor for shutdown\n");
            int cancel_rc = pthread_cancel(processor_tid);
            if (cancel_rc != 0 && cancel_rc != ESRCH) {
                print_pthread_error("pthread_cancel(billing_processor)", cancel_rc);
                std::fprintf(stderr,
                             "[billing_worker] Fail-fast shutdown without joining or destroying sync objects\n");
                return 1;
            }
        }
        int join_proc_rc = pthread_join(processor_tid, nullptr);
        if (join_proc_rc != 0) {
            print_pthread_error("pthread_join(billing_processor)", join_proc_rc);
            std::fprintf(stderr,
                         "[billing_worker] Skipping sync object destruction because processor join failed\n");
            return 1;
        }
        stop_reporter(state);
        destroy_sync_objects(state);
        return 1;
    }

    // Join reader first. If join fails, do not assume the reader stopped,
    // do not block on processor join, and do not destroy shared sync objects.
    int join_reader_rc = pthread_join(reader_tid, nullptr);
    if (join_reader_rc != 0) {
        print_pthread_error("pthread_join(meter_reader)", join_reader_rc);
        std::fprintf(stderr,
                     "[billing_worker] Fail-fast shutdown without destroying sync objects because reader join failed\n");
        return 1;
    }

    if (state.sem_fatal.load(std::memory_order_acquire)) {
        std::fprintf(stderr,
                     "[billing_worker] Fatal semaphore notification failure; cancelling billing_processor for shutdown\n");
        int cancel_rc = pthread_cancel(processor_tid);
        if (cancel_rc != 0 && cancel_rc != ESRCH) {
            print_pthread_error("pthread_cancel(billing_processor)", cancel_rc);
            std::fprintf(stderr,
                         "[billing_worker] Fail-fast shutdown without joining or destroying sync objects\n");
            return 1;
        }
    }

    int join_proc_rc = pthread_join(processor_tid, nullptr);
    if (join_proc_rc != 0) {
        print_pthread_error("pthread_join(billing_processor)", join_proc_rc);
        std::fprintf(stderr,
                     "[billing_worker] Skipping sync object destruction because processor join failed\n");
        return 1;
    }

    // Both joinable threads are done: stop the detached reporter (it prints the
    // final per-customer summary) and wait for it before destroying the mutex.
    bool reporter_ok = stop_reporter(state);
    bool sync_destroyed = reporter_ok && destroy_sync_objects(state);

    if (attr_destroy_rc != 0 || !sync_destroyed ||
        state.sem_fatal.load(std::memory_order_acquire) ||
        !state.reader_ok.load(std::memory_order_acquire) ||
        !state.processor_ok.load(std::memory_order_acquire)) {
        return 1;
    }

    return 0;
}
