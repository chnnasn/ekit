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
#include <utility>
#include <vector>

namespace ekit {

class ThreadPool;

namespace detail {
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
public:
    explicit ThreadPool(std::size_t thread_count) {
        workers_.reserve(thread_count);
        for (std::size_t i = 0; i < thread_count; ++i) {
            workers_.emplace_back([this] { WorkerLoop(); });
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
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++pending_;
            tasks_.emplace_back(std::forward<F>(f));
        }
        cv_.notify_one();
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
        std::function<void()> task;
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

    // Returns and clears the first captured exception, if any.
    std::exception_ptr TakeError() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::exception_ptr error = first_error_;
        first_error_ = nullptr;
        return error;
    }

private:
    void RunTask(std::function<void()>& task) {
        try {
            task();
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
            std::function<void()> task;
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
    std::deque<std::function<void()>> tasks_;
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
struct ParallelJob {
    const std::size_t n;
    const std::size_t chunk;
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> remaining;
    std::function<void(std::size_t, std::size_t)> fn;
    std::mutex mutex;             // guards error and cv wakeups
    std::condition_variable cv;   // for external (non-worker) waiters
    std::exception_ptr error;

    ParallelJob(std::size_t n_, std::size_t chunk_, std::function<void(std::size_t, std::size_t)> fn_)
        : n(n_), chunk(chunk_), remaining((n_ + chunk_ - 1) / chunk_), fn(std::move(fn_)) {}

    bool Done() const {
        return remaining.load(std::memory_order_acquire) == 0;
    }

    // Claims and executes one chunk. Returns false when the cursor is
    // exhausted (the chunk may still be in flight elsewhere).
    bool RunOneChunk() {
        const std::size_t begin = next.fetch_add(chunk, std::memory_order_relaxed);
        if (begin >= n) {
            return false;
        }
        const std::size_t end = std::min(n, begin + chunk);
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
    void RunUntilDrained() {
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
    auto job = std::make_shared<ParallelJob>(
        n, chunk,
        [f = std::forward<F>(fn)](std::size_t b, std::size_t e) {
            f(static_cast<Index>(b), static_cast<Index>(e));
        });

    // Queue one cursor-drainer per worker. They only accelerate the run:
    // completion is tracked per chunk, so tasks that never get picked up (or
    // get picked up after the run already finished) are harmless.
    for (std::size_t i = 0; i < workers; ++i) {
        pool.Submit([job] { job->RunUntilDrained(); });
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

    if (std::exception_ptr error = job->TakeError()) {
        std::rethrow_exception(error);
    }
}

} // namespace detail
} // namespace ekit
