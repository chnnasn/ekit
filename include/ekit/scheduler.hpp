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
// The dependency graph and serial execution order are resolved once per
// system-set (AddSystem / Clear invalidate them), not on every Run.
// Graph construction uses component inverted indices and dynamic topological
// ordering (Pearce-Kelly) so writer-writer tie-breaking runs in near-linear
// time. Parallel execution uses topological task-flow without level barriers.

#include "world.hpp"
#include "system.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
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

    // Resolved execution plan, cached until the system set changes.
    struct ExecGraph {
        std::size_t n = 0;
        // dependents[i]: systems that must run after i (one entry per edge).
        std::vector<std::vector<std::size_t>> dependents;
        // Static indegree of every system (edges into it).
        std::vector<std::size_t> indegree;
        // Systems with no prerequisites, in registration order.
        std::vector<std::size_t> start;
        // Precomputed topological execution order for zero-allocation serial runs.
        std::vector<std::size_t> serial_order;
    };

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

        // Resolve declared dependencies to runtime component ids and normalize.
        std::vector<SystemDeps> deps(n);
        ComponentTypeId max_cid = 0;
        for (std::size_t i = 0; i < n; ++i) {
            systems_[i]->GetDependencies(world, deps[i].reads, deps[i].writes);
            std::sort(deps[i].reads.begin(), deps[i].reads.end());
            deps[i].reads.erase(std::unique(deps[i].reads.begin(), deps[i].reads.end()), deps[i].reads.end());
            std::sort(deps[i].writes.begin(), deps[i].writes.end());
            deps[i].writes.erase(std::unique(deps[i].writes.begin(), deps[i].writes.end()), deps[i].writes.end());
            if (!deps[i].reads.empty() && deps[i].reads.back() > max_cid) max_cid = deps[i].reads.back();
            if (!deps[i].writes.empty() && deps[i].writes.back() > max_cid) max_cid = deps[i].writes.back();
        }

        // Inverted indices: component id -> sorted system indices.
        const std::size_t comp_slots = static_cast<std::size_t>(max_cid) + 1;
        std::vector<std::vector<std::size_t>> readers_of(comp_slots);
        std::vector<std::vector<std::size_t>> writers_of(comp_slots);
        for (std::size_t i = 0; i < n; ++i) {
            for (ComponentTypeId c : deps[i].reads) readers_of[c].push_back(i);
            for (ComponentTypeId c : deps[i].writes) writers_of[c].push_back(i);
        }

        // Bit-matrix for O(1) edge presence check + adjacency lists for traversal.
        const std::size_t words = (n + 63) / 64;
        std::vector<std::uint64_t> edge_bits(n * words, 0);
        std::vector<std::vector<std::size_t>> adj(n);
        auto has_edge = [&](std::size_t u, std::size_t v) -> bool {
            return (edge_bits[u * words + (v / 64)] & (std::uint64_t{1} << (v % 64))) != 0;
        };
        auto add_edge = [&](std::size_t u, std::size_t v) {
            const std::size_t idx = u * words + (v / 64);
            const std::uint64_t bit = std::uint64_t{1} << (v % 64);
            if ((edge_bits[idx] & bit) == 0) {
                edge_bits[idx] |= bit;
                adj[u].push_back(v);
            }
        };

        if (order_ == ScheduleOrder::Registration) {
            // Every conflicting pair (i, j) with i < j gets edge i -> j.
            // Strictly forward in registration order, so always acyclic.
            for (std::size_t c = 0; c < comp_slots; ++c) {
                const auto& ws = writers_of[c];
                const auto& rs = readers_of[c];
                if (ws.empty()) continue;
                for (std::size_t wi = 0; wi < ws.size(); ++wi) {
                    const std::size_t i = ws[wi];
                    for (std::size_t wj = wi + 1; wj < ws.size(); ++wj) {
                        add_edge(i, ws[wj]);
                    }
                    auto rit = std::upper_bound(rs.begin(), rs.end(), i);
                    for (; rit != rs.end(); ++rit) {
                        add_edge(i, *rit);
                    }
                }
                for (std::size_t r : rs) {
                    auto wit = std::upper_bound(ws.begin(), ws.end(), r);
                    for (; wit != ws.end(); ++wit) {
                        add_edge(r, *wit);
                    }
                }
            }
        } else {
            // Hard dataflow edges: writer before reader (excluding shared RMW ties).
            for (std::size_t c = 0; c < comp_slots; ++c) {
                const auto& ws = writers_of[c];
                const auto& rs = readers_of[c];
                if (ws.empty() || rs.empty()) continue;
                const ComponentTypeId cid = static_cast<ComponentTypeId>(c);
                for (std::size_t i : ws) {
                    const bool i_reads = std::binary_search(deps[i].reads.begin(), deps[i].reads.end(), cid);
                    for (std::size_t j : rs) {
                        if (i == j) continue;
                        if (i_reads &&
                            std::binary_search(deps[j].writes.begin(), deps[j].writes.end(), cid)) {
                            continue;
                        }
                        add_edge(i, j);
                    }
                }
            }

            // Validate acyclicity of hard edges via Kahn's algorithm and build
            // initial topological order + rank table.
            std::vector<std::size_t> indeg(n, 0);
            for (std::size_t u = 0; u < n; ++u) {
                for (std::size_t v : adj[u]) ++indeg[v];
            }
            std::queue<std::size_t> q;
            for (std::size_t i = 0; i < n; ++i) {
                if (indeg[i] == 0) q.push(i);
            }
            std::vector<std::size_t> topo_order;
            topo_order.reserve(n);
            std::vector<std::size_t> topo_rank(n, 0);
            while (!q.empty()) {
                const std::size_t u = q.front();
                q.pop();
                topo_rank[u] = topo_order.size();
                topo_order.push_back(u);
                for (std::size_t v : adj[u]) {
                    if (--indeg[v] == 0) q.push(v);
                }
            }
            if (topo_order.size() != n) {
                throw EkitException(
                    "ekit: Scheduler detected a genuine dependency conflict: the "
                    "Reads/Writes declarations form a cycle. Review the declarations "
                    "of your systems.");
            }

            // Collect soft writer-writer tie-breaker pairs (i < j) in canonical
            // registration order (matching the i = 0..n-1, j = i+1..n-1 loop).
            std::vector<std::pair<std::size_t, std::size_t>> soft_edges;
            for (std::size_t c = 0; c < comp_slots; ++c) {
                const auto& ws = writers_of[c];
                if (ws.size() < 2) continue;
                for (std::size_t a = 0; a < ws.size(); ++a) {
                    for (std::size_t b = a + 1; b < ws.size(); ++b) {
                        if (!has_edge(ws[a], ws[b])) {
                            soft_edges.emplace_back(ws[a], ws[b]);
                        }
                    }
                }
            }
            std::sort(soft_edges.begin(), soft_edges.end());
            soft_edges.erase(std::unique(soft_edges.begin(), soft_edges.end()), soft_edges.end());

            // Dynamic topological maintenance (Pearce-Kelly):
            // - Forward edge (topo_rank[i] < topo_rank[j]): safe in O(1).
            // - Backward edge (topo_rank[i] > topo_rank[j]): bounded DFS from j
            //   within rank <= topo_rank[i]. If i is unreachable, add edge and
            //   shift the affected rank slice to preserve a valid topological order.
            std::vector<std::uint32_t> visited(n, 0);
            std::uint32_t stamp = 0;
            std::vector<std::size_t> stack;
            std::vector<std::size_t> delta_f; // nodes reachable from j with rank <= rank[i]
            std::vector<std::size_t> delta_b; // non-reachable nodes in [rank[j], rank[i]]

            for (const auto& [i, j] : soft_edges) {
                if (has_edge(i, j)) continue;
                const std::size_t ri = topo_rank[i];
                const std::size_t rj = topo_rank[j];
                if (ri < rj) {
                    add_edge(i, j);
                    continue;
                }

                // Bounded reachability search from j to i.
                ++stamp;
                if (stamp == 0) {
                    std::fill(visited.begin(), visited.end(), 0);
                    stamp = 1;
                }
                stack.clear();
                delta_f.clear();
                visited[j] = stamp;
                stack.push_back(j);
                bool creates_cycle = false;

                while (!stack.empty()) {
                    const std::size_t u = stack.back();
                    stack.pop_back();
                    delta_f.push_back(u);
                    for (std::size_t v : adj[u]) {
                        if (v == i) {
                            creates_cycle = true;
                            break;
                        }
                        if (topo_rank[v] < ri && visited[v] != stamp) {
                            visited[v] = stamp;
                            stack.push_back(v);
                        }
                    }
                    if (creates_cycle) break;
                }
                if (creates_cycle) {
                    continue;
                }

                add_edge(i, j);

                // Reorder [rj, ri] in topo_order: unreached nodes first (including i),
                // then reached nodes (including j), each preserving relative rank order.
                delta_b.clear();
                delta_f.clear();
                for (std::size_t pos = rj; pos <= ri; ++pos) {
                    const std::size_t node = topo_order[pos];
                    if (visited[node] == stamp) {
                        delta_f.push_back(node);
                    } else {
                        delta_b.push_back(node);
                    }
                }
                std::size_t write_pos = rj;
                for (std::size_t node : delta_b) {
                    topo_order[write_pos] = node;
                    topo_rank[node] = write_pos;
                    ++write_pos;
                }
                for (std::size_t node : delta_f) {
                    topo_order[write_pos] = node;
                    topo_rank[node] = write_pos;
                    ++write_pos;
                }
            }
        }

        // Build final deterministic dependents, indegree, start, and cached serial_order.
        graph.dependents = std::move(adj);
        graph.indegree.assign(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            std::sort(graph.dependents[i].begin(), graph.dependents[i].end());
            for (std::size_t j : graph.dependents[i]) {
                ++graph.indegree[j];
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (graph.indegree[i] == 0) {
                graph.start.push_back(i);
            }
        }

        // Precompute exact Kahn serial execution order once so serial runs allocate nothing.
        graph.serial_order.reserve(n);
        {
            std::vector<std::size_t> indegree = graph.indegree;
            std::queue<std::size_t> ready;
            for (std::size_t i : graph.start) {
                ready.push(i);
            }
            while (!ready.empty()) {
                const std::size_t i = ready.front();
                ready.pop();
                graph.serial_order.push_back(i);
                for (std::size_t j : graph.dependents[i]) {
                    if (--indegree[j] == 0) {
                        ready.push(j);
                    }
                }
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
            for (std::size_t i : graph.serial_order) {
                systems_[i]->Execute(world);
            }
            return;
        }

        EnsurePool();

        // Reuse the atomic indegree buffer across runs of the same/smaller size.
        if (run_indegree_cap_ < n) {
            run_indegree_ = std::make_unique<std::atomic<std::size_t>[]>(n);
            run_indegree_cap_ = n;
        }
        for (std::size_t i = 0; i < n; ++i) {
            run_indegree_[i].store(graph.indegree[i], std::memory_order_relaxed);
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
                    if (run_indegree_[j].fetch_sub(1, std::memory_order_acq_rel) == 1) {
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
    std::unique_ptr<std::atomic<std::size_t>[]> run_indegree_;
    std::size_t run_indegree_cap_ = 0;
    std::uint64_t cached_world_id_ = 0;
    bool graph_dirty_ = true;
    std::size_t thread_count_;
    ScheduleOrder order_;
};

} // namespace ekit
