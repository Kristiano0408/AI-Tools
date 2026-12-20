#pragma once

// A fixed-size thread pool for the CPU-bound stage of the indexing pipeline.
//
// Contract style (deliberate): the work unit is a plain function pointer plus
// a void* context, never a std::function or a bound member. No heap
// allocation happens per task, and nothing here can throw across the pool
// boundary:
//
//     using TaskFn = void (*)(void* ctx, int task_index);
//     pool_run(&pool, task_fn, ctx, n_tasks);
//
// Each task receives its own index and must write ONLY to results[task_index]
// (the caller preallocates the slot vector). Worker threads never touch the
// SQLite store: the pool exists to parallelize read/hash/parse work, while
// every write stays on the calling thread.
//
// AI_TOOLS_INDEX_WORKERS overrides the pool size; 0 disables parallelism and
// makes pool_run execute the tasks inline on the caller (identical results,
// deterministic order — the escape hatch tests rely on).

#include <cstddef>

namespace worker_pool {

using TaskFn = void (*)(void* ctx, int task_index);

class Pool {
public:
    // Size comes from AI_TOOLS_INDEX_WORKERS, else hardware_concurrency().
    // A size <= 1 means "inline execution": pool_run() still works and the
    // results are identical, only serial.
    explicit Pool(int requested_size = 0);
    ~Pool();

    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // True when worker threads exist and tasks actually run in parallel.
    bool parallel() const { return workers_ > 0; }

    int workers() const { return workers_; }

    // Runs task_fn(ctx, i) for i in [0, n_tasks) across the workers and
    // returns when all of them are done. With no workers, the tasks run
    // inline in index order on the caller. Never throws: a task that fails
    // records its failure in its own result slot (the task's job), and this
    // function only waits.
    void run(TaskFn task_fn, void* ctx, int n_tasks);

private:
    struct Impl;
    Impl* impl_ = nullptr; // null when workers_ == 0 (inline path): the
                           // destructor and run() both branch on this.
    int workers_ = 0;
};

// A persistent worker pool for the MCP server's request dispatch. Unlike
// Pool (batch-and-join: run() publishes N tasks and waits for all), a
// ServerPool accepts one request at a time and returns immediately; tasks
// run concurrently and may finish in any order. Call wait_for_batch() to
// wait until all currently queued/running tasks finish (e.g. on initialize
// or shutdown). Destruction drains any remaining queued tasks before joining.
//
// AI_TOOLS_SERVER_WORKERS overrides the pool size; 0 or 1 disables
// parallelism and makes submit() execute the task inline on the caller.
// The default on multi-core hosts is min(4, max(2, hardware_concurrency()/2)).
class ServerPool {
public:
    explicit ServerPool(int requested_size = 0);
    ~ServerPool();

    ServerPool(const ServerPool&) = delete;
    ServerPool& operator=(const ServerPool&) = delete;

    // True when worker threads exist and tasks actually run in parallel.
    bool parallel() const { return workers_ > 0; }

    int workers() const { return workers_; }

    // Queues task_fn(ctx, slot_index) on the pool and returns immediately
    // (or runs inline when workers_ == 0). Never throws.
    void submit(TaskFn task_fn, void* ctx, int slot_index);

    // Blocks until every task submitted so far has completed (returns at once
    // when workers_ == 0 or nothing is in flight). Never throws.
    void wait_for_batch();

private:
    struct Impl;
    Impl* impl_ = nullptr; // null when workers_ == 0 (inline path)
    int workers_ = 0;
};

} // namespace worker_pool

