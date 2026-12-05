#pragma once
// ekit - scheduler.hpp
//
// Scheduler runs systems in dependency order. Systems declare Reads/Writes;
// the scheduler builds a DAG (a writer is ordered before every reader/writer
// of the same component; two readers of the same component run in parallel)
// and executes independent systems concurrently on a small thread pool.
//
//   ekit::Scheduler scheduler(4); // 4 worker threads (0 == hardware concurrency)
//   scheduler.AddSystem(MoveSystem{})
//            .AddSystem(RenderSystem{});
//   scheduler.Run(world);
//
// The dependency graph is resolved once per system-set (AddSystem / Clear
// invalidate it), not on every Run. Execution is topological task-flow:
// a system is submitted the moment its last prerequisite finishes, instead of
// level-by-level barriers, so a single slow system never stalls unrelated
// independent systems in the next level.

#include "world.hpp"
#include "system.hpp"
#include "parallel.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace ekit {

enum class ScheduleOrder { Dependency, Registration };

class Scheduler {
public:
    // thread_count == 0 uses std::thread::hardware_concurrency().
    explicit Scheduler(std::size_t thread_count = 0, ScheduleOrder order = ScheduleOrder::Dependency)
        : thread_count_(thread_count == 0 ? std::max<std::size_t>(1, std::thread::hardware_concurrency())
                                          : thread_count), order_(order) {}

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // Registers a system (a class with Execute(World&) and explicit
    // Reads/Writes declarations). Copies the system into the scheduler.
    template<typename T>
    Scheduler& AddSystem(T&& system) {
        using System = std::decay_t<T>;
        constexpr bool valid = detail::IsSystemLike<System>::value &&
                               detail::ValidSystemAccess<System>();
        if constexpr (valid) {
            systems_.push_back(std::make_unique<detail::SystemWrapper<System>>(std::forward<T>(system)));
            graph_dirty_ = true;
        } else {
            static_assert(valid, "ekit: AddSystem requires Execute(World&) and Reads/Writes component TypeLists. "
                                 "Use TypeList<> for an independent system; check the spelling of Reads and Writes.");
        }
        return *this;
    }

    Scheduler& SetThreadCount(std::size_t count) {
        thread_count_ = count == 0 ? std::max<std::size_t>(1, std::thread::hardware_concurrency())
                                   : count;
        // Rebuild the pool lazily on the next parallel Run; an existing pool
        // cannot change its worker count in place.
        pool_.reset();
        return *this;
    }

    std::size_t GetThreadCount() const {
        return thread_count_;
    }

    std::size_t GetSystemCount() const {
        return systems_.size();
    }

    void Clear() {
        systems_.clear();
        cached_world_id_ = 0;
        graph_dirty_ = true;
    }

    // Builds the dependency graph and executes all systems. Independent
    // systems run in parallel on the internal thread pool.
    void Run(World& world) {
        RunImpl(world, true);
    }

    // Same as Run but executes everything sequentially in dependency order.
    void RunSingleThreaded(World& world) {
        RunImpl(world, false);
    }

private:
    struct SystemDeps {
        std::vector<ComponentTypeId> reads;
        std::vector<ComponentTypeId> writes;
    };

    // Resolved dependency graph, cached until the system set changes.
    struct ExecGraph {
        std::size_t n = 0;
        // dependents[i]: systems that must run after i (one entry per edge).
        std::vector<std::vector<std::size_t>> dependents;
        // Static indegree of every system (edges into it).
        std::vector<std::size_t> indegree;
        // Systems with no prerequisites, in registration order.
        std::vector<std::size_t> start;
    };

    static bool Overlaps(const std::vector<ComponentTypeId>& a,
                         const std::vector<ComponentTypeId>& b) {
        for (ComponentTypeId x : a) {
            for (ComponentTypeId y : b) {
                if (x == y) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool ProducesFor(const SystemDeps& producer, const SystemDeps& consumer) {
        auto contains = [](const auto& ids, auto id) {
            return std::find(ids.begin(), ids.end(), id) != ids.end();
        };
        for (auto id : consumer.reads) {
            if (contains(producer.writes, id) &&
                !(contains(producer.reads, id) && contains(consumer.writes, id))) {
                return true;
            }
        }
        return false;
    }

    // Kahn's algorithm: true when the dependency graph has no cycle.
    static bool IsAcyclic(const std::vector<std::vector<bool>>& depends) {
        const std::size_t n = depends.size();
        std::vector<std::size_t> indegree(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t j = 0; j < n; ++j) {
                if (depends[i][j]) {
                    ++indegree[j];
                }
            }
        }
        std::queue<std::size_t> ready;
        for (std::size_t i = 0; i < n; ++i) {
            if (indegree[i] == 0) {
                ready.push(i);
            }
        }
        std::size_t processed = 0;
        while (!ready.empty()) {
            const std::size_t i = ready.front();
            ready.pop();
            ++processed;
            for (std::size_t j = 0; j < n; ++j) {
                if (depends[i][j] && --indegree[j] == 0) {
                    ready.push(j);
                }
            }
        }
        return processed == n;
    }

    // Resolves Reads/Writes, builds and caches the graph. Throws (and leaves
    // the cache dirty, so the failure is reported on every Run) when the
    // declarations contain a genuine cycle or reference unregistered
    // components.
    const ExecGraph& BuildGraph(World& world) {
        if (!graph_dirty_ && cached_world_id_ == world.WorldId()) {
            return *graph_;
        }

        const std::size_t n = systems_.size();
        ExecGraph graph;
        graph.n = n;

        // Resolve declared dependencies to runtime component ids.
        std::vector<SystemDeps> deps(n);
        for (std::size_t i = 0; i < n; ++i) {
            systems_[i]->GetDependencies(world, deps[i].reads, deps[i].writes);
        }

        // depends[i][j] == true  =>  system i must finish before system j.
        //
        // Hard edges: a writer is ordered before every reader of the same
        // component (writes_i ? reads_j -> i before j). If these alone form a
        // cycle, the declared dependencies genuinely contradict each other and
        // we report a cycle.
        std::vector<std::vector<bool>> depends(n, std::vector<bool>(n, false));
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t j = 0; j < n; ++j) {
                if (i == j) continue;
                if (order_ == ScheduleOrder::Registration) {
                    depends[i][j] = i < j && (Overlaps(deps[i].writes, deps[j].reads) ||
                                               Overlaps(deps[i].reads, deps[j].writes) ||
                                               Overlaps(deps[i].writes, deps[j].writes));
                } else {
                    // A shared read-modify-write is a writer tie, not two
                    // opposite producer/consumer edges on the same component.
                    depends[i][j] = ProducesFor(deps[i], deps[j]);
                }
            }
        }

        if (!IsAcyclic(depends)) {
            throw EkitException(
                "ekit: Scheduler detected a genuine dependency conflict: the "
                "Reads/Writes declarations form a cycle. Review the declarations "
                "of your systems.");
        }

        // Soft edges: two writers of the same component do NOT form a cycle -
        // they are serialized in registration order (the earlier-registered
        // system runs first). Such an edge is only a tie-breaker, so it is
        // dropped when it would conflict with the hard dataflow edges.
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t j = i + 1; j < n; ++j) {
                if (order_ == ScheduleOrder::Registration || !Overlaps(deps[i].writes, deps[j].writes)) {
                    continue;
                }
                depends[i][j] = true; // i was registered before j
                if (!IsAcyclic(depends)) {
                    depends[i][j] = false;
                }
            }
        }

        graph.dependents.assign(n, {});
        graph.indegree.assign(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t j = 0; j < n; ++j) {
                if (depends[i][j]) {
                    graph.dependents[i].push_back(j);
                    ++graph.indegree[j];
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (graph.indegree[i] == 0) {
                graph.start.push_back(i);
            }
        }

        graph_ = std::make_unique<ExecGraph>(std::move(graph));
        cached_world_id_ = world.WorldId();
        graph_dirty_ = false;
        return *graph_;
    }

    void RunImpl(World& world, bool parallel) {
        if (systems_.empty()) {
            return;
        }
        const ExecGraph& graph = BuildGraph(world);
        const std::size_t n = systems_.size();

        if (!parallel || thread_count_ <= 1 || n <= 1) {
            // Kahn's algorithm in queue order: a valid topological sequence.
            std::vector<std::size_t> indegree = graph.indegree;
            std::queue<std::size_t> ready;
            for (std::size_t i : graph.start) {
                ready.push(i);
            }
            std::size_t processed = 0;
            while (!ready.empty()) {
                const std::size_t i = ready.front();
                ready.pop();
                systems_[i]->Execute(world);
                ++processed;
                for (std::size_t j : graph.dependents[i]) {
                    if (--indegree[j] == 0) {
                        ready.push(j);
                    }
                }
            }
            (void)processed;
            return;
        }

        EnsurePool();

        // Topological task-flow: every system is submitted the moment its
        // last prerequisite finishes. No per-level barriers: independent
        // systems keep the pool busy even when an unrelated level-mate is
        // slow. Systems already in flight are never skipped when a sibling
        // throws; the first exception is rethrown once the run drains.
        auto indegree = std::make_unique<std::atomic<std::size_t>[]>(n);
        for (std::size_t i = 0; i < n; ++i) {
            indegree[i].store(graph.indegree[i], std::memory_order_relaxed);
        }
        std::mutex error_mutex;
        std::exception_ptr first_error;

        std::function<void(std::size_t)> launch = [&](std::size_t i) {
            pool_->Submit([&, i] {
                std::exception_ptr error;
                try {
                    systems_[i]->Execute(world);
                } catch (...) {
                    error = std::current_exception();
                }
                if (error) {
                    std::lock_guard<std::mutex> lock(error_mutex);
                    if (!first_error) {
                        first_error = error;
                    }
                }
                // A dependent becomes runnable exactly once (its indegree
                // hits zero on its last prerequisite's completion).
                for (std::size_t j : graph.dependents[i]) {
                    if (indegree[j].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        launch(j);
                    }
                }
            });
        };

        std::exception_ptr submit_error;
        try {
            for (std::size_t i : graph.start) launch(i);
        } catch (...) {
            submit_error = std::current_exception();
        }
        // The scheduler owns this pool. Its pending count includes each
        // running parent until all its successful child submissions finish queuing.
        pool_->WaitAll();
        auto worker_error = pool_->TakeError();
        if (submit_error) std::rethrow_exception(submit_error);
        if (worker_error) std::rethrow_exception(worker_error);
        if (first_error) {
            std::rethrow_exception(first_error);
        }
    }

    void EnsurePool() {
        if (!pool_) {
            pool_ = std::make_unique<ThreadPool>(thread_count_);
        }
    }

    std::vector<std::unique_ptr<ISystem>> systems_;
    std::unique_ptr<ThreadPool> pool_;
    std::unique_ptr<ExecGraph> graph_;
    std::uint64_t cached_world_id_ = 0;
    bool graph_dirty_ = true;
    std::size_t thread_count_;
    ScheduleOrder order_;
};

} // namespace ekit
