#pragma once
// ekit - parallel.hpp
//
// A minimal, reusable fixed-size thread pool plus a chunked parallel-for
// helper. Used by Query::ForEachParallel and by the Scheduler.
//
// Nested parallelism: ParallelFor used inside a task that already runs on the
// same pool does NOT deadlock and cannot corrupt memory. Work is tracked per
// chunk (not per task): a waiter completes chunks straight off the job's
// atomic cursor, so a run only finishes when every chunk has been executed,
// regardless of which thread executed them. The job lives on the heap behind a
// shared_ptr, so queue tasks that linger behind the run's completion stay
// valid (they just find the cursor exhausted and return). Workers that wait
// inside a nested run may also drain queued tasks to keep the pool moving,
// with a per-thread recursion cap so one deep chain cannot blow the stack.

#include "core.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace ekit {

class ThreadPool;

// ---------------------------------------------------------------------------
// External task executor interface & parallel scheduling options
// ---------------------------------------------------------------------------

// Abstract task executor allowing Scheduler to dispatch parallel waves onto an
// engine-owned job system or custom thread pool.
struct ITaskExecutor {
    virtual ~ITaskExecutor() = default;
    virtual std::size_t WorkerCount() const = 0;
    virtual void Dispatch(std::size_t count, const std::function<void(std::size_t)>& fn) = 0;
};

// Scheduling policy for ParallelFor / Query::ForEachParallel.
enum class ParallelScheduleMode {
    Auto,          // Dynamic work-stealing chunks sized heuristically (clamped by min/max_batch_size)
    FixedBatch,    // Fixed chunk size (min_batch_size or max_batch_size; defaults to 64)
    Deterministic  // Static deterministic partitioning of [0, count) across workers
};

struct ParallelOptions {
    std::size_t min_batch_size = 0;
    std::size_t max_batch_size = 0;
    ParallelScheduleMode mode = ParallelScheduleMode::Auto;
};

namespace detail {
// Keep one owning job reference per queued drainer. The queue stores this
// directly, so each worker needs no separately allocated callable.
struct ParallelWork {
    virtual void RunUntilDrained() = 0;
    virtual ~ParallelWork() = default;
};

template<typename Index, typename F>
void ParallelFor(ThreadPool& pool, Index count, F&& fn);

template<typename Index, typename F>
void ParallelFor(ThreadPool& pool, Index count, F&& fn, ParallelOptions options);

template<typename Index, typename F>
void RunParallelJob(ThreadPool& pool, std::size_t n, std::size_t chunk, F&& fn);

// The pool a thread is currently running tasks for (null for external
// threads), and the current nested task-running depth. Lets ParallelFor
// recognise pool workers so they can help instead of blocking.
inline thread_local ThreadPool* worker_pool = nullptr;
inline thread_local int help_depth = 0;

// How many levels of queued tasks a waiting worker may execute on its own
// stack. Keeps the worst-case stack depth bounded under nested parallelism.
inline constexpr int kMaxHelpDepth = 8;
} // namespace detail

// Fixed-size thread pool. Tasks are independent; WaitAll blocks until every
// submitted task has finished. Exceptions thrown inside tasks are captured and
// re-thrown by TakeError() after the wait.
class ThreadPool {
    using Task = std::variant<std::function<void()>, std::shared_ptr<detail::ParallelWork>>;

public:
    explicit ThreadPool(std::size_t thread_count) {
        if (thread_count == 0) {
            thread_count = (std::max)(1u, std::thread::hardware_concurrency());
        }
        workers_.reserve(thread_count);
        try {
            for (std::size_t i = 0; i < thread_count; ++i) {
                workers_.emplace_back([this] { WorkerLoop(); });
            }
        } catch (...) {
            Shutdown();
            throw;
        }
    }

    ~ThreadPool() {
        Shutdown();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    std::size_t ThreadCount() const {
        return workers_.size();
    }

    // True when called from one of this pool's worker threads.
    bool IsWorkerThread() const {
        return detail::worker_pool == this;
    }

    template<typename F>
    void Submit(F&& f) {
        Enqueue(std::in_place_index<0>, std::forward<F>(f));
    }

    // Blocks until every submitted task has completed. Do not call this from
    // inside a task of this pool (the calling task itself counts as pending);
    // ParallelFor is safe from inside tasks instead.
    void WaitAll() {
        std::unique_lock<std::mutex> lock(mutex_);
        done_cv_.wait(lock, [this] { return pending_ == 0; });
    }

    // Pops and executes one queued task. Returns false when the queue is
    // empty. Used by ParallelFor to let a waiting worker keep the pool moving.
    bool TryRunOne() {
        Task task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (tasks_.empty()) {
                return false;
            }
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        RunTask(task);
        return true;
    }

    // Helps execute pending queued tasks until `done()` becomes true. Safe to
    // call from one of this pool's worker threads when waiting on a sub-batch
    // or nested task group (prevents deadlock under nested parallelism).
    template<typename Pred>
    void HelpWait(Pred&& done) {
        while (!done()) {
            if (detail::help_depth < detail::kMaxHelpDepth) {
                ++detail::help_depth;
                const bool ran = TryRunOne();
                --detail::help_depth;
                if (ran) {
                    continue;
                }
            }
            std::this_thread::yield();
        }
    }

    // Returns and clears the first captured exception, if any.
    std::exception_ptr TakeError() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::exception_ptr error = first_error_;
        first_error_ = nullptr;
        return error;
    }

private:
    template<typename Index, typename F>
    friend void detail::ParallelFor(ThreadPool&, Index, F&&);

    template<typename Index, typename F>
    friend void detail::ParallelFor(ThreadPool&, Index, F&&, ParallelOptions);

    template<typename Index, typename F>
    friend void detail::RunParallelJob(ThreadPool&, std::size_t, std::size_t, F&&);

    template<typename... Args>
    void Enqueue(Args&&... args) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.emplace_back(std::forward<Args>(args)...);
            ++pending_;
        }
        cv_.notify_one();
    }

    void RunTask(Task& task) {
        try {
            if (auto* work = std::get_if<1>(&task)) (*work)->RunUntilDrained();
            else std::get<0>(task)();
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!first_error_) {
                first_error_ = std::current_exception();
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --pending_;
            if (pending_ == 0) {
                done_cv_.notify_all();
            }
        }
    }

    void WorkerLoop() {
        detail::worker_pool = this;
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) {
                    detail::worker_pool = nullptr;
                    return;
                }
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            RunTask(task);
        }
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers_.clear();
    }

    std::vector<std::thread> workers_;
    std::deque<Task> tasks_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::size_t pending_ = 0;
    std::exception_ptr first_error_;
    bool stop_ = false;
};

namespace detail {

// A parallel-for job: a chunk cursor plus a countdown of chunks left to run.
// The run is complete exactly when every chunk has been executed, no matter
// which thread executed it. Heap-allocated and shared_ptr-owned so queue tasks
// that outlive the run stay valid (they find the cursor exhausted and return).
template<typename F>
struct ParallelJob final : ParallelWork {
    const std::size_t n;
    const std::size_t chunk;
    const std::size_t chunks;
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> remaining;
    F fn;
    std::mutex mutex;             // guards error and cv wakeups
    std::condition_variable cv;   // for external (non-worker) waiters
    std::exception_ptr error;

    ParallelJob(std::size_t n_, std::size_t chunk_, F fn_)
        : n(n_), chunk(chunk_), chunks(n_ / chunk_ + (n_ % chunk_ != 0)), remaining(chunks), fn(std::move(fn_)) {}

    bool Done() const {
        return remaining.load(std::memory_order_acquire) == 0;
    }

    // Claims and executes one chunk. Returns false when the cursor is
    // exhausted (the chunk may still be in flight elsewhere).
    bool RunOneChunk() {
        const auto index = next.fetch_add(1, std::memory_order_relaxed);
        if (index >= chunks) {
            return false;
        }
        const std::size_t begin = index * chunk;
        const std::size_t end = begin + (std::min)(n - begin, chunk);
        std::exception_ptr thrown;
        try {
            fn(begin, end);
        } catch (...) {
            thrown = std::current_exception();
        }
        if (thrown) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!error) {
                error = thrown;
            }
        }
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lock(mutex);
            cv.notify_all();
        }
        return true;
    }

    // Executes chunks until the cursor is exhausted.
    void RunUntilDrained() override {
        while (RunOneChunk()) {
        }
    }

    void WaitExternal() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return Done(); });
    }

    std::exception_ptr TakeError() {
        std::lock_guard<std::mutex> lock(mutex);
        return std::exchange(error, nullptr);
    }
};

} // namespace detail

namespace detail {

// Runs fn(begin, end) over index ranges covering [0, count).
//
// Work is claimed dynamically through a single atomic cursor. The run finishes
// when every chunk has been executed; a waiting worker completes chunks off
// its own job's cursor (so nested ParallelFor on the same pool can always make
// progress by itself), and may additionally drain queued pool tasks — up to a
// per-thread recursion cap — to keep the whole pool moving. Safe to call from
// inside a task of the same pool (nested parallelism).
template<typename Index, typename F>
void ParallelFor(ThreadPool& pool, Index count, F&& fn) {
    const std::size_t workers = pool.ThreadCount();
    if (workers <= 1 || count <= 1) {
        fn(static_cast<Index>(0), count);
        return;
    }

    const std::size_t n = static_cast<std::size_t>(count);
    constexpr std::size_t kMinChunk = 64;

    // Tiny workloads are faster run serially than paying the fork/join cost.
    if (n < workers * kMinChunk) {
        fn(static_cast<Index>(0), count);
        return;
    }

    const std::size_t chunk = std::max<std::size_t>(kMinChunk, n / (workers * 4));
    auto job = std::make_shared<ParallelJob<std::decay_t<F>>>(n, chunk, std::forward<F>(fn));

    // Queue one cursor-drainer per worker. They only accelerate the run:
    // completion is tracked per chunk, so tasks that never get picked up (or
    // get picked up after the run already finished) are harmless.
    std::exception_ptr submit_error;
    try {
        // The caller also drains chunks.
        for (std::size_t i = 1; i < workers; ++i) {
            pool.Enqueue(std::in_place_index<1>, job);
        }
    } catch (...) {
        submit_error = std::current_exception();
    }

    if (pool.IsWorkerThread()) {
        // Waiting worker: first drain our own chunks (guaranteed progress),
        // then help other runs by executing queued tasks (bounded recursion).
        while (!job->Done()) {
            if (job->RunOneChunk()) {
                continue;
            }
            if (help_depth < kMaxHelpDepth) {
                ++help_depth;
                const bool ran = pool.TryRunOne();
                --help_depth;
                if (ran) {
                    continue;
                }
            }
            std::this_thread::yield();
        }
    } else {
        job->RunUntilDrained();
        job->WaitExternal();
    }

    if (submit_error) std::rethrow_exception(submit_error);
    if (std::exception_ptr error = job->TakeError()) {
        std::rethrow_exception(error);
    }
}

template<typename Index, typename F>
void RunParallelJob(ThreadPool& pool, std::size_t n, std::size_t chunk, F&& fn) {
    auto invoke_job = [&](auto&& adapted_fn) {
        const std::size_t workers = pool.ThreadCount();
        auto job = std::make_shared<ParallelJob<std::decay_t<decltype(adapted_fn)>>>(
            n, chunk, std::forward<decltype(adapted_fn)>(adapted_fn));
        std::exception_ptr submit_error;
        try {
            const std::size_t helpers = (std::min)(workers - 1, job->chunks - 1);
            for (std::size_t i = 0; i < helpers; ++i) {
                pool.Enqueue(std::in_place_index<1>, job);
            }
        } catch (...) {
            submit_error = std::current_exception();
        }

        if (pool.IsWorkerThread()) {
            while (!job->Done()) {
                if (job->RunOneChunk()) {
                    continue;
                }
                if (help_depth < kMaxHelpDepth) {
                    ++help_depth;
                    const bool ran = pool.TryRunOne();
                    --help_depth;
                    if (ran) {
                        continue;
                    }
                }
                std::this_thread::yield();
            }
        } else {
            job->RunUntilDrained();
            job->WaitExternal();
        }

        if (submit_error) std::rethrow_exception(submit_error);
        if (std::exception_ptr error = job->TakeError()) {
            std::rethrow_exception(error);
        }
    };

    if constexpr (std::is_same_v<Index, std::size_t>) {
        invoke_job(std::forward<F>(fn));
    } else {
        invoke_job([f = std::forward<F>(fn)](std::size_t begin, std::size_t end) mutable {
            f(static_cast<Index>(begin), static_cast<Index>(end));
        });
    }
}

// Configurable ParallelFor overload honoring ParallelOptions (min/max batch
// clamping and Auto / FixedBatch / Deterministic scheduling modes).
// Preserves full nested-parallelism safety when called from a pool worker.
template<typename Index, typename F>
void ParallelFor(ThreadPool& pool, Index count, F&& fn, ParallelOptions options) {
    if (options.min_batch_size != 0 && options.max_batch_size != 0 &&
        options.min_batch_size > options.max_batch_size) {
        throw EkitException("ekit: ParallelOptions::min_batch_size cannot exceed max_batch_size.");
    }

    if (count <= 0) {
        return;
    }
    const std::size_t n = static_cast<std::size_t>(count);

    const std::size_t workers = pool.ThreadCount();
    constexpr std::size_t kDefaultMinChunk = 64;

    if (options.mode == ParallelScheduleMode::FixedBatch) {
        const std::size_t batch =
            options.min_batch_size != 0
                ? options.min_batch_size
                : (options.max_batch_size != 0 ? options.max_batch_size : kDefaultMinChunk);

        if (workers <= 1 || n <= batch) {
            for (std::size_t begin = 0; begin < n; begin += batch) {
                const std::size_t end = begin + (std::min)(n - begin, batch);
                fn(static_cast<Index>(begin), static_cast<Index>(end));
            }
            return;
        }

        RunParallelJob<Index>(pool, n, batch, std::forward<F>(fn));
        return;
    }

    if (options.mode == ParallelScheduleMode::Deterministic) {
        if (workers <= 1 || n <= 1) {
            if (options.max_batch_size != 0 && n > options.max_batch_size) {
                for (std::size_t begin = 0; begin < n; begin += options.max_batch_size) {
                    const std::size_t end = begin + (std::min)(n - begin, options.max_batch_size);
                    fn(static_cast<Index>(begin), static_cast<Index>(end));
                }
            } else {
                fn(static_cast<Index>(0), count);
            }
            return;
        }

        // Deterministic static partitioning: partition [0, n) evenly across workers
        // (overflow-safe ceiling division), then clamp by min/max_batch_size.
        std::size_t chunk = n / workers + (n % workers != 0);
        if (options.min_batch_size != 0) {
            chunk = (std::max)(chunk, options.min_batch_size);
        }
        if (options.max_batch_size != 0) {
            chunk = (std::min)(chunk, options.max_batch_size);
        }
        chunk = (std::max)(std::size_t{1}, chunk);

        if (n <= chunk) {
            fn(static_cast<Index>(0), count);
            return;
        }

        RunParallelJob<Index>(pool, n, chunk, std::forward<F>(fn));
        return;
    }

    // ParallelScheduleMode::Auto
    if (workers <= 1 || n <= 1) {
        if (options.max_batch_size != 0 && n > options.max_batch_size) {
            for (std::size_t begin = 0; begin < n; begin += options.max_batch_size) {
                const std::size_t end = begin + (std::min)(n - begin, options.max_batch_size);
                fn(static_cast<Index>(begin), static_cast<Index>(end));
            }
        } else {
            fn(static_cast<Index>(0), count);
        }
        return;
    }

    if (options.min_batch_size == 0 && options.max_batch_size == 0) {
        if (n < workers * kDefaultMinChunk) {
            fn(static_cast<Index>(0), count);
            return;
        }
        const std::size_t chunk = (std::max)(kDefaultMinChunk, n / (workers * 4));
        RunParallelJob<Index>(pool, n, chunk, std::forward<F>(fn));
        return;
    }

    const std::size_t min_b = options.min_batch_size != 0 ? options.min_batch_size : kDefaultMinChunk;
    std::size_t chunk = (std::max)(min_b, n / (workers * 4));
    if (options.max_batch_size != 0) {
        chunk = (std::min)(chunk, options.max_batch_size);
    }
    chunk = (std::max)(std::size_t{1}, chunk);

    if (n <= chunk) {
        fn(static_cast<Index>(0), count);
        return;
    }

    RunParallelJob<Index>(pool, n, chunk, std::forward<F>(fn));
}

} // namespace detail
} // namespace ekit
