#include "worker_pool.h"
#include "../utils/perf_metrics.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace worker_pool {

// Requested size, or the machine's concurrency. AI_TOOLS_INDEX_WORKERS=0
// forces the inline path (deterministic single-threaded execution).
static int configured_size() {
    if (const char* env = std::getenv("AI_TOOLS_INDEX_WORKERS")) {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end != env && value >= 0) return static_cast<int>(value);
    }
    const unsigned hw = std::thread::hardware_concurrency();
    return hw > 0 ? static_cast<int>(hw) : 1;
}

struct Pool::Impl {
    // One slot per worker: the next task index to claim. Workers pull;
    // nobody pushes. A run publishes tasks_total and the workers drain it
    // until every index is claimed; run() then waits for done_count.
    std::atomic<int> next_task{0};
    std::atomic<int> tasks_total{0};
    std::atomic<int> done_count{0};

    // Set once per run() so idle workers know when a run is over.
    std::atomic<bool> run_active{false};

    TaskFn task_fn = nullptr;
    void* ctx = nullptr;

    std::mutex mutex;
    std::condition_variable work_available;
    std::condition_variable run_finished;

    std::vector<std::jthread> threads;

    void worker_loop(std::stop_token stop) {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                work_available.wait(lock, [this, stop] {
                    return stop.stop_requested() ||
                           run_active.load(std::memory_order_acquire);
                });
            }
            if (stop.stop_requested()) return;

            const int index = next_task.fetch_add(1, std::memory_order_relaxed);
            if (index >= tasks_total.load(std::memory_order_relaxed)) {
                std::unique_lock<std::mutex> lock(mutex);
                work_available.wait(lock, [this, stop] {
                    return stop.stop_requested() ||
                           !run_active.load(std::memory_order_acquire);
                });
                continue;
            }

            task_fn(ctx, index);
            if (done_count.fetch_add(1, std::memory_order_release) + 1 ==
                tasks_total.load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> lock(mutex);
                run_finished.notify_one();
            }
        }
    }
};

Pool::Pool(int requested_size) {
    const int desired = requested_size > 0 ? requested_size : configured_size();
    workers_ = desired > 1 ? desired - 1 : 0; // the caller is one worker too
    if (workers_ == 0) return;

    impl_ = new Impl();
    impl_->threads.reserve(static_cast<size_t>(workers_));
    for (int i = 0; i < workers_; ++i) {
        impl_->threads.emplace_back([this](std::stop_token stop) { impl_->worker_loop(stop); });
    }
}

Pool::~Pool() {
    if (!impl_) return;
    // jthread::request_stop() wakes the workers; ~jthread joins them.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& t : impl_->threads) t.request_stop();
    }
    impl_->work_available.notify_all();
    delete impl_;
    impl_ = nullptr;
}

void Pool::run(TaskFn task_fn, void* ctx, int n_tasks) {
    if (n_tasks <= 0) return;
    PERF_SCOPE("worker_pool.run");
    PERF_VALUE("worker_pool.run.tasks", n_tasks);

    if (workers_ == 0) {
        // Inline path: same function, same indices, same results — just on
        // the caller, in order. This is what AI_TOOLS_INDEX_WORKERS=0 and
        // single-core machines get.
        for (int i = 0; i < n_tasks; ++i) task_fn(ctx, i);
        return;
    }

    // Publish the run BEFORE waking anyone, so a worker that wakes up never
    // sees an empty task list for a run that is about to start.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->task_fn = task_fn;
        impl_->ctx = ctx;
        impl_->done_count.store(0, std::memory_order_relaxed);
        impl_->tasks_total.store(n_tasks, std::memory_order_relaxed);
        impl_->next_task.store(0, std::memory_order_relaxed);
        impl_->run_active.store(true, std::memory_order_release);
    }
    impl_->work_available.notify_all();

    // The caller participates as a worker: drain until every task is claimed.
    for (;;) {
        const int index = impl_->next_task.fetch_add(1, std::memory_order_relaxed);
        if (index >= n_tasks) break;
        task_fn(ctx, index);
        if (impl_->done_count.fetch_add(1, std::memory_order_release) + 1 == n_tasks) {
            std::lock_guard<std::mutex> completion_lock(impl_->mutex);
            impl_->run_finished.notify_one();
        }
    }

    // Wait for the workers to finish the tasks they claimed.
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->run_finished.wait(lock, [this] {
        return impl_->done_count.load(std::memory_order_acquire) >=
               impl_->tasks_total.load(std::memory_order_relaxed);
    });
    impl_->run_active.store(false, std::memory_order_release);
    lock.unlock();
    impl_->work_available.notify_all();
}

// ---- ServerPool: persistent dispatch for the MCP server ----
//
// Unlike Pool (batch-and-join), a ServerPool accepts one request at a time:
// submit() hands a task to a worker and returns immediately; the caller
// waits for the whole batch with wait_for_batch(). The task contract is the
// same as Pool's — a plain function pointer plus a void* context, no
// std::function, no heap per task — and nothing throws across the pool
// boundary: a task that throws is caught here and records its failure in its
// own result slot (the caller's slot vector), exactly like Pool's contract.

namespace {

// Requested size, or min(4, max(2, hardware_concurrency()/2)) on multi-core
// hosts. AI_TOOLS_SERVER_WORKERS=0 or 1 forces the inline path (deterministic
// single-threaded execution).
int configured_server_size() {
    if (const char* env = std::getenv("AI_TOOLS_SERVER_WORKERS")) {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end != env && value >= 0) return static_cast<int>(value);
    }
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw <= 1) return 0;
    const int half = static_cast<int>(hw) / 2;
    return half > 4 ? 4 : (half > 2 ? half : 2);
}

} // namespace

struct ServerPool::Impl {
    struct Task {
        TaskFn fn = nullptr;
        void* ctx = nullptr;
        int slot = -1;
    };

    std::deque<Task> queue; // guarded by mutex; workers pull the front
    size_t in_flight = 0;   // queued + currently running; guarded by mutex

    std::mutex mutex;
    std::condition_variable work_available;
    std::condition_variable batch_finished;

    std::vector<std::jthread> threads;

    void worker_loop(std::stop_token stop) {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                work_available.wait(lock, [this, stop] {
                    return stop.stop_requested() || !queue.empty();
                });
                // Drain every queued task before exiting on stop so shutdown
                // never drops already-submitted requests.
                if (queue.empty()) return;
                task = queue.front();
                queue.pop_front();
            }

            // Never throws across the pool boundary: a task that throws is
            // caught here and in_flight is still decremented, so wait/shutdown
            // never hangs.
            try {
                task.fn(task.ctx, task.slot);
            } catch (...) {
                // Task owns its own error reporting.
            }

            bool idle = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (in_flight > 0) --in_flight;
                idle = (in_flight == 0);
            }
            if (idle) batch_finished.notify_all();
        }
    }
};

ServerPool::ServerPool(int requested_size) {
    const int desired = requested_size > 0 ? requested_size : configured_server_size();
    workers_ = desired > 1 ? desired : 0; // 0 or 1 runs inline on the caller
    if (workers_ == 0) return;

    impl_ = new Impl();
    impl_->threads.reserve(static_cast<size_t>(workers_));
    for (int i = 0; i < workers_; ++i) {
        impl_->threads.emplace_back([this](std::stop_token stop) { impl_->worker_loop(stop); });
    }
}

ServerPool::~ServerPool() {
    if (!impl_) return;
    // jthread::request_stop() wakes the workers; workers drain queue before
    // exiting, and ~jthread joins them.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& t : impl_->threads) t.request_stop();
    }
    impl_->work_available.notify_all();
    delete impl_;
    impl_ = nullptr;
}

void ServerPool::submit(TaskFn task_fn, void* ctx, int slot_index) {
    if (workers_ == 0) {
        // Inline path: same function, same result — just on the caller.
        try {
            task_fn(ctx, slot_index);
        } catch (...) {
            // Preserve the never-throws boundary.
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->queue.push_back({task_fn, ctx, slot_index});
        ++impl_->in_flight;
    }
    impl_->work_available.notify_one();
}

void ServerPool::wait_for_batch() {
    if (workers_ == 0) return; // inline path: every task is already done

    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->batch_finished.wait(lock, [this] { return impl_->in_flight == 0; });
}

} // namespace worker_pool
