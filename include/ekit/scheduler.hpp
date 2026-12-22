#pragma once
// ekit - scheduler.hpp
//
// Scheduler runs systems in dependency order. Systems declare Reads/Writes
// (and optional ReadResources/WriteResources, UpdateInGroup, UpdateBefore,
// UpdateAfter, RequireForUpdate, and OnCreate/OnStart/OnStop/OnDestroy hooks).
//
// Ordering priority in BuildGraph:
//   1. SystemGroup boundaries (earlier groups complete before later groups begin)
//   2. Explicit UpdateBefore / UpdateAfter edges
//   3. Dataflow edges (Reads/Writes/ReadResources/WriteResources)
//   4. Registration order for same-level ties
//
//   ekit::Scheduler scheduler(4); // 4 worker threads (0 == hardware concurrency)
//   scheduler.AddGroup<ekit::InitializationGroup>()
//            .AddGroup<ekit::SimulationGroup>()
//            .AddSystem(MoveSystem{})
//            .AddSystem(RenderSystem{});
//   scheduler.Run(world);
//
// The dependency graph and serial execution order are resolved once per
// system-set (AddGroup / AddSystem / Clear invalidate them), not on every Run.
// Graph construction uses component inverted indices and dynamic topological
// ordering (Pearce-Kelly) so writer-writer tie-breaking runs in near-linear
// time. Parallel execution uses topological task-flow without level barriers on
// ThreadPool (owned or shared) or wave-level Dispatch on custom ITaskExecutor.

#include "config.hpp"
#include "diagnostics.hpp"
#include "world.hpp"
#include "system.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ekit {

enum class ScheduleOrder { Dependency, Registration };

class Scheduler {
public:
    using DispatchFn = std::function<void(std::size_t, const std::function<void(std::size_t)>&)>;

    // thread_count == 0 uses std::thread::hardware_concurrency().
    explicit Scheduler(std::size_t thread_count = 0, ScheduleOrder order = ScheduleOrder::Dependency)
        : thread_count_(thread_count == 0 ? std::max<std::size_t>(1, std::thread::hardware_concurrency())
                                          : thread_count),
          order_(order) {}

    // Non-owning constructor sharing an external ThreadPool.
    explicit Scheduler(ThreadPool& external_pool, ScheduleOrder order = ScheduleOrder::Dependency)
        : external_pool_(&external_pool),
          thread_count_(external_pool.ThreadCount()),
          order_(order) {}

    // Non-owning constructor delegating parallel waves to an external ITaskExecutor.
    explicit Scheduler(ITaskExecutor& external_executor, ScheduleOrder order = ScheduleOrder::Dependency)
        : external_executor_(&external_executor),
          thread_count_(external_executor.WorkerCount()),
          order_(order) {}

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // Declares explicit SystemGroup execution order. Idempotent if GroupType
    // was already added.
    template<typename GroupType>
    Scheduler& AddGroup() {
        static_assert(detail::ValidGroupType<GroupType>(),
                      "ekit: AddGroup<GroupType>() requires a group tag struct/class type.");
        using Raw = std::remove_cv_t<GroupType>;
        const std::size_t gid = detail::TypeIdOf<Raw>();
        for (const auto& g : explicit_groups_) {
            if (g.id == gid) {
                return *this;
            }
        }
        explicit_groups_.push_back(GroupDescriptor{gid, detail::GroupNameOf<Raw>()});
        graph_dirty_ = true;
        return *this;
    }

    // Registers a system (a class with Execute(World&) and/or
    // Execute(World&, ThreadPool&), plus explicit Reads/Writes declarations).
    // Moves/copies the system into the scheduler.
    template<typename T>
    Scheduler& AddSystem(T&& system) {
        using System = std::decay_t<T>;
        constexpr bool has_execute =
            detail::HasWorldExecute<System> || HasPoolExecute<System>;
        constexpr bool valid_access = has_execute &&
                                      detail::ValidSystemAccess<System>();
        constexpr bool valid_group = detail::ValidSystemGroup<System>();
        constexpr bool valid_before =
            detail::ValidSystemOrderList<detail::SystemUpdateBefore_t<System>>::value;
        constexpr bool valid_after =
            detail::ValidSystemOrderList<detail::SystemUpdateAfter_t<System>>::value;
        constexpr bool valid_require =
            detail::ValidRequireForUpdateList<detail::SystemRequireForUpdate_t<System>>::value;

        static_assert(valid_access,
                      "ekit: AddSystem requires Execute(World&) or Execute(World&, ThreadPool&) "
                      "and Reads/Writes (or ReadResources/WriteResources) TypeLists. "
                      "Use TypeList<> for an independent system; check spelling.");
        static_assert(valid_group,
                      "ekit: UpdateInGroup must be a group tag struct/class type (not a TypeList or primitive).");
        static_assert(valid_before,
                      "ekit: UpdateBefore must be ekit::TypeList<SystemA, ...> of system types.");
        static_assert(valid_after,
                      "ekit: UpdateAfter must be ekit::TypeList<SystemA, ...> of system types.");
        static_assert(valid_require,
                      "ekit: RequireForUpdate must be ekit::TypeList<...> where every type satisfies "
                      "ekit::IsComponent or ekit::IsTag.");

        if constexpr (valid_access && valid_group && valid_before && valid_after && valid_require) {
            auto wrapper = std::make_unique<detail::SystemWrapper<System>>(std::forward<T>(system));
            const bool has_req = wrapper->HasRequireForUpdate();
            constexpr bool has_world_exec = detail::HasWorldExecute<System>;
            constexpr bool has_pool_exec = HasPoolExecute<System>;
            entries_.push_back(SystemEntry{std::move(wrapper), false, false, has_req,
                                           has_world_exec, has_pool_exec});
            graph_dirty_ = true;
            all_started_ = false;
        }
        return *this;
    }

    // Registers a reactive system declaring `using Observe = TypeList<...>` and
    // OnAdded / OnChanged / OnRemoved callbacks.
    template<typename T>
    Scheduler& AddReactiveSystem(World& world, T&& system) {
        return AddSystem(MakeReactiveSystem(world, std::forward<T>(system)));
    }

    // Switches back to an internal owned ThreadPool with `count` workers.
    Scheduler& SetThreadCount(std::size_t count) {
        thread_count_ = count == 0 ? std::max<std::size_t>(1, std::thread::hardware_concurrency())
                                   : count;
        external_pool_ = nullptr;
        external_executor_ = nullptr;
        executor_fn_ = nullptr;
        custom_worker_count_ = 0;
        // Rebuild the pool lazily on the next parallel Run; an existing pool
        // cannot change its worker count in place.
        pool_.reset();
        return *this;
    }

    // Switches to a non-owning shared ThreadPool.
    Scheduler& SetExecutor(ThreadPool& external_pool) {
        pool_.reset();
        external_pool_ = &external_pool;
        external_executor_ = nullptr;
        executor_fn_ = nullptr;
        custom_worker_count_ = 0;
        thread_count_ = external_pool.ThreadCount();
        return *this;
    }

    // Switches to a non-owning external ITaskExecutor.
    Scheduler& SetExecutor(ITaskExecutor& external_executor) {
        pool_.reset();
        external_pool_ = nullptr;
        external_executor_ = &external_executor;
        executor_fn_ = nullptr;
        custom_worker_count_ = 0;
        thread_count_ = external_executor.WorkerCount();
        return *this;
    }

    // Switches to a custom callback dispatcher: dispatch_fn(count, task_fn)
    // must invoke task_fn(0..count-1) and wait until all complete.
    Scheduler& SetExecutor(DispatchFn dispatch_fn, std::size_t workers) {
        if (!dispatch_fn) {
            throw EkitException("ekit: SetExecutor requires a non-empty dispatch callable.");
        }
        pool_.reset();
        external_pool_ = nullptr;
        external_executor_ = nullptr;
        executor_fn_ = std::move(dispatch_fn);
        custom_worker_count_ = workers == 0 ? 1 : workers;
        thread_count_ = custom_worker_count_;
        return *this;
    }

    // Returns the active ThreadPool (external if configured, else owned if
    // created, else nullptr when using a custom executor or single-threaded mode).
    ThreadPool* GetThreadPool() noexcept {
        if (external_pool_) return external_pool_;
        return pool_.get();
    }

    const ThreadPool* GetThreadPool() const noexcept {
        if (external_pool_) return external_pool_;
        return pool_.get();
    }

    std::size_t GetThreadCount() const {
        if (external_pool_) return external_pool_->ThreadCount();
        if (external_executor_) return external_executor_->WorkerCount();
        if (executor_fn_) return custom_worker_count_;
        return thread_count_;
    }

    std::size_t GetSystemCount() const {
        return entries_.size();
    }

    void Clear() {
        entries_.clear();
        init_order_.clear();
        explicit_groups_.clear();
        graph_.reset();
        cached_world_id_ = 0;
        graph_dirty_ = true;
        all_started_ = false;
        profile_slots_.clear();
        total_frame_ms_ = 0.0;
        profiled_frames_ = 0;
        timing_slots_count_ = 0;
        start_order_.clear();
        cached_run_state_.reset();
    }

    // Opt-in per-system & frame profiling (zero overhead when disabled).
    // Safe to toggle during Run(); changes take effect on the next Run().
    void EnableProfiling(bool enable) noexcept {
        profiling_enabled_.store(enable, std::memory_order_release);
    }

    bool IsProfilingEnabled() const noexcept {
        return profiling_enabled_.load(std::memory_order_acquire);
    }

    void ResetProfile() {
        if (in_run_.load(std::memory_order_acquire)) {
            throw EkitException(
                "ekit: Scheduler::ResetProfile() cannot be called while Scheduler::Run() is active.");
        }
        total_frame_ms_ = 0.0;
        profiled_frames_ = 0;
        for (auto& slot : profile_slots_) {
            slot.last_ms = 0.0;
            slot.total_ms = 0.0;
            slot.max_ms = 0.0;
            slot.run_count = 0;
            slot.skip_count = 0;
        }
    }

    SchedulerProfile GetProfile() const {
        if (in_run_.load(std::memory_order_acquire)) {
            throw EkitException(
                "ekit: Scheduler::GetProfile() cannot be called while Scheduler::Run() is active.");
        }
        SchedulerProfile out;
        out.total_frame_ms = total_frame_ms_;
        out.frames = profiled_frames_;
        out.systems.reserve(entries_.size());
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            SystemProfileEntry entry;
            if (i < profile_slots_.size()) {
                const auto& slot = profile_slots_[i];
                entry.name = slot.name;
                entry.last_ms = slot.last_ms;
                entry.total_ms = slot.total_ms;
                entry.max_ms = slot.max_ms;
                entry.run_count = slot.run_count;
                entry.skip_count = slot.skip_count;
            } else {
                const char* nm = entries_[i].system->GetName();
                entry.name = (nm != nullptr && nm[0] != '\0') ? nm : "<unnamed system>";
            }
            out.systems.push_back(std::move(entry));
        }
        return out;
    }

    // Runs OnCreate (once per system) then OnStart (for any unstarted system)
    // in resolved execution order.
    void Initialize(World& world) {
        if (entries_.empty()) {
            all_started_ = true;
            return;
        }
        const ExecGraph& graph = BuildGraph(world);
        for (std::size_t i : graph.serial_order) {
            if (!entries_[i].created) {
                entries_[i].system->OnCreate(world);
                entries_[i].created = true;
                init_order_.push_back(i);
            }
        }
        for (std::size_t i : graph.serial_order) {
            if (!entries_[i].started) {
                entries_[i].system->OnStart(world);
                entries_[i].started = true;
            }
        }
        all_started_ = true;
    }

    // Runs OnStop for all started systems (reverse initialization order),
    // allowing restart on the next Initialize or Run without re-calling OnCreate.
    void Stop(World& world) {
        std::exception_ptr first_error;
        for (auto it = init_order_.rbegin(); it != init_order_.rend(); ++it) {
            const std::size_t i = *it;
            if (entries_[i].started) {
                entries_[i].started = false;
                try {
                    entries_[i].system->OnStop(world);
                } catch (...) {
                    if (!first_error) first_error = std::current_exception();
                }
            }
        }
        all_started_ = false;
        if (first_error) {
            std::rethrow_exception(first_error);
        }
    }

    // Runs OnStop for started systems and then OnDestroy for created systems
    // (reverse initialization order). Safe to call multiple times.
    void Shutdown(World& world) {
        std::exception_ptr first_error;
        try {
            Stop(world);
        } catch (...) {
            first_error = std::current_exception();
        }
        for (auto it = init_order_.rbegin(); it != init_order_.rend(); ++it) {
            const std::size_t i = *it;
            if (entries_[i].created) {
                entries_[i].created = false;
                try {
                    entries_[i].system->OnDestroy(world);
                } catch (...) {
                    if (!first_error) first_error = std::current_exception();
                }
            }
        }
        init_order_.clear();
        all_started_ = false;
        if (first_error) {
            std::rethrow_exception(first_error);
        }
    }

    // Builds the dependency graph, lazily initializes unstarted systems, and
    // executes all systems. Independent systems run in parallel on the active
    // ThreadPool or external executor.
    void Run(World& world) {
        RunImpl(world, true);
    }

    // Same as Run but executes everything sequentially on the calling thread.
    void RunSingleThreaded(World& world) {
        RunImpl(world, false);
    }

private:
    struct GroupDescriptor {
        std::size_t id = 0;
        const char* name = "";
    };

    struct SystemEntry {
        std::unique_ptr<ISystem> system;
        bool created = false;
        bool started = false;
        bool has_require_for_update = false;
        bool has_world_execute = true;
        bool has_pool_execute = false;
    };

    struct SystemDeps {
        std::vector<std::size_t> reads;
        std::vector<std::size_t> writes;
    };

    enum class EdgeKind {
        GroupBoundary,
        UpdateBefore,
        UpdateAfter,
        ComponentDataflow,
        ResourceDataflow
    };

    struct EdgeReason {
        std::size_t to = 0;
        EdgeKind kind = EdgeKind::ComponentDataflow;
        std::size_t detail_a = 0;
        std::size_t detail_b = 0;
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    // Cache-line-isolated profiling counters to eliminate false sharing under parallel runs.
    struct alignas(64) ProfileSlot {
        double last_ms = 0.0;
        double total_ms = 0.0;
        double max_ms = 0.0;
        std::uint64_t run_count = 0;
        std::uint64_t skip_count = 0;
        std::string name;
    };

    // Cache-line-isolated per-system EMA duration (nanoseconds) for dynamic LPT scheduling.
    struct alignas(64) TimingSlot {
        std::atomic<std::uint64_t> ema_ns{0};
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    // Resolved execution plan, cached until the system/group set changes.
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
        // Precomputed topological waves for external ITaskExecutor::Dispatch.
        std::vector<std::vector<std::size_t>> levels;
        // True if any system in the graph declares RequireForUpdate.
        bool any_require_for_update = false;
        // True if any system defines Execute(World&, ThreadPool&).
        bool any_pool_execute = false;
        // True if any system only defines Execute(World&, ThreadPool&) (no 1-arg Execute(World&)).
        bool any_pool_only_system = false;
    };

    void EnsureTimingSlots(std::size_t n) {
        if (timing_slots_cap_ < n) {
            auto next = std::make_unique<TimingSlot[]>(n);
            for (std::size_t i = 0; i < timing_slots_count_; ++i) {
                next[i].ema_ns.store(
                    timing_slots_[i].ema_ns.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            timing_slots_ = std::move(next);
            timing_slots_cap_ = n;
        }
        for (std::size_t i = timing_slots_count_; i < n; ++i) {
            timing_slots_[i].ema_ns.store(0, std::memory_order_relaxed);
        }
        timing_slots_count_ = n;
    }

    std::uint64_t GetEmaNs(std::size_t i) const noexcept {
        return timing_slots_[i].ema_ns.load(std::memory_order_relaxed);
    }

    void UpdateEma(std::size_t i, std::uint64_t elapsed_ns) noexcept {
        // Fast integer EMA (alpha = 1/4). First non-zero sample seeds directly
        // so LPT load balancing warms up after a single parallel frame.
        auto& slot = timing_slots_[i].ema_ns;
        const std::uint64_t prev = slot.load(std::memory_order_relaxed);
        const std::uint64_t next =
            (prev == 0) ? elapsed_ns : ((prev * 3 + elapsed_ns) >> 2);
        slot.store(next, std::memory_order_relaxed);
    }

    void EnsureProfileSlots() {
        if (profile_slots_.size() != entries_.size()) {
            profile_slots_.resize(entries_.size());
            for (std::size_t i = 0; i < entries_.size(); ++i) {
                if (profile_slots_[i].name.empty()) {
                    const char* nm = entries_[i].system->GetName();
                    profile_slots_[i].name =
                        (nm != nullptr && nm[0] != '\0') ? nm : "<unnamed system>";
                }
            }
        }
    }

    void ExecuteSystem(World& world, std::size_t i, bool profile_run,
                       ThreadPool* pool = nullptr, bool record_ema = false) {
        if (entries_[i].has_require_for_update && !entries_[i].system->ShouldUpdate(world)) {
            if (profile_run) {
                profile_slots_[i].last_ms = 0.0;
                ++profile_slots_[i].skip_count;
            }
            if (record_ema) {
                UpdateEma(i, 0);
            }
            return;
        }
        auto invoke = [&]() {
            if (pool != nullptr) {
                entries_[i].system->ExecuteWithPool(world, *pool);
            } else {
                entries_[i].system->Execute(world);
            }
        };
        if (profile_run || record_ema) {
            struct SystemTimingGuard {
                Scheduler* scheduler;
                std::size_t index;
                bool profile;
                bool ema;
                std::chrono::steady_clock::time_point start;
                ~SystemTimingGuard() noexcept {
                    const auto end = std::chrono::steady_clock::now();
                    const auto elapsed = end - start;
                    if (profile) {
                        ProfileSlot& slot = scheduler->profile_slots_[index];
                        const double ms =
                            std::chrono::duration<double, std::milli>(elapsed).count();
                        slot.last_ms = ms;
                        slot.total_ms += ms;
                        if (ms > slot.max_ms) {
                            slot.max_ms = ms;
                        }
                        ++slot.run_count;
                    }
                    if (ema) {
                        const auto ns =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
                        scheduler->UpdateEma(index, ns > 0 ? static_cast<std::uint64_t>(ns) : 0);
                    }
                }
            };
            SystemTimingGuard guard{this, i, profile_run, record_ema,
                                    std::chrono::steady_clock::now()};
            invoke();
            return;
        }
        invoke();
    }

    // Resolves Reads/Writes, SystemGroups, and UpdateBefore/UpdateAfter,
    // builds and caches the graph. Throws EkitException (a std::runtime_error)
    // and leaves the cache dirty when declarations contain a cycle or
    // reference unregistered components/resources.
    const ExecGraph& BuildGraph(World& world) {
        if (!graph_dirty_ && cached_world_id_ == world.WorldId()) {
            return *graph_;
        }

        const std::size_t n = entries_.size();
        ExecGraph graph;
        graph.n = n;

        // Validate RequireForUpdate types and resolve component & resource deps.
        // Any RequireForUpdate component not already in Writes is merged into
        // Reads so writers/enablers are ordered before systems requiring it.
        std::vector<std::vector<ComponentTypeId>> comp_reads(n), comp_writes(n);
        std::vector<std::vector<ResourceTypeId>> res_reads(n), res_writes(n);
        std::vector<ComponentTypeId> req_ids;
        ComponentTypeId max_cid = 0;
        ResourceTypeId max_rid = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (entries_[i].has_pool_execute) {
                graph.any_pool_execute = true;
            }
            if (!entries_[i].has_world_execute) {
                graph.any_pool_only_system = true;
            }
            entries_[i].system->GetDependencies(world, comp_reads[i], comp_writes[i]);
            entries_[i].system->GetResourceDependencies(world, res_reads[i], res_writes[i]);
            if (entries_[i].has_require_for_update) {
                graph.any_require_for_update = true;
                entries_[i].system->ValidateRequirements(world);
                req_ids.clear();
                entries_[i].system->GetRequirementIds(world, req_ids);
                for (ComponentTypeId cid : req_ids) {
                    if (std::find(comp_writes[i].begin(), comp_writes[i].end(), cid) == comp_writes[i].end()) {
                        comp_reads[i].push_back(cid);
                    }
                }
            }
            for (ComponentTypeId c : comp_reads[i]) if (c > max_cid) max_cid = c;
            for (ComponentTypeId c : comp_writes[i]) if (c > max_cid) max_cid = c;
            for (ResourceTypeId r : res_reads[i]) if (r > max_rid) max_rid = r;
            for (ResourceTypeId r : res_writes[i]) if (r > max_rid) max_rid = r;
        }

        const std::size_t comp_slots = static_cast<std::size_t>(max_cid) + 1;
        const std::size_t total_slots = comp_slots + (max_rid != 0 ? static_cast<std::size_t>(max_rid) + 1 : 0);

        std::vector<SystemDeps> deps(n);
        for (std::size_t i = 0; i < n; ++i) {
            deps[i].reads.reserve(comp_reads[i].size() + res_reads[i].size());
            for (ComponentTypeId c : comp_reads[i]) deps[i].reads.push_back(static_cast<std::size_t>(c));
            for (ResourceTypeId r : res_reads[i]) deps[i].reads.push_back(comp_slots + static_cast<std::size_t>(r));
            std::sort(deps[i].reads.begin(), deps[i].reads.end());
            deps[i].reads.erase(std::unique(deps[i].reads.begin(), deps[i].reads.end()), deps[i].reads.end());

            deps[i].writes.reserve(comp_writes[i].size() + res_writes[i].size());
            for (ComponentTypeId c : comp_writes[i]) deps[i].writes.push_back(static_cast<std::size_t>(c));
            for (ResourceTypeId r : res_writes[i]) deps[i].writes.push_back(comp_slots + static_cast<std::size_t>(r));
            std::sort(deps[i].writes.begin(), deps[i].writes.end());
            deps[i].writes.erase(std::unique(deps[i].writes.begin(), deps[i].writes.end()), deps[i].writes.end());
        }

        // Inverted indices: unified dependency key -> sorted system indices.
        std::vector<std::vector<std::size_t>> readers_of(total_slots);
        std::vector<std::vector<std::size_t>> writers_of(total_slots);
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t c : deps[i].reads) readers_of[c].push_back(i);
            for (std::size_t c : deps[i].writes) writers_of[c].push_back(i);
        }

        // Bit-matrix for O(1) edge presence check + adjacency lists + edge reasons.
        const std::size_t words = (n + 63) / 64;
        std::vector<std::uint64_t> edge_bits(n * words, 0);
        std::vector<std::vector<std::size_t>> adj(n);
        std::vector<std::vector<EdgeReason>> adj_reasons(n);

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
        auto add_hard_edge = [&](std::size_t u, std::size_t v, EdgeKind kind,
                                 std::size_t detail_a, std::size_t detail_b) {
            const std::size_t idx = u * words + (v / 64);
            const std::uint64_t bit = std::uint64_t{1} << (v % 64);
            if ((edge_bits[idx] & bit) == 0) {
                edge_bits[idx] |= bit;
                adj[u].push_back(v);
                adj_reasons[u].push_back(EdgeReason{v, kind, detail_a, detail_b});
            }
        };

        // 1) SystemGroup boundaries: build deterministic group rank order.
        std::vector<GroupDescriptor> group_order = explicit_groups_;
        std::vector<std::size_t> group_rank(n, 0);
        for (std::size_t i = 0; i < n; ++i) {
            const std::size_t gid = entries_[i].system->GetGroupTypeId();
            std::size_t rank = group_order.size();
            for (std::size_t g = 0; g < group_order.size(); ++g) {
                if (group_order[g].id == gid) {
                    rank = g;
                    break;
                }
            }
            if (rank == group_order.size()) {
                group_order.push_back(GroupDescriptor{gid, entries_[i].system->GetGroupName()});
            }
            group_rank[i] = rank;
        }

        if (group_order.size() > 1) {
            std::vector<std::vector<std::size_t>> systems_in_group(group_order.size());
            for (std::size_t i = 0; i < n; ++i) {
                systems_in_group[group_rank[i]].push_back(i);
            }
            std::vector<std::size_t> present_groups;
            present_groups.reserve(group_order.size());
            for (std::size_t g = 0; g < group_order.size(); ++g) {
                if (!systems_in_group[g].empty()) {
                    present_groups.push_back(g);
                }
            }
            for (std::size_t k = 0; k + 1 < present_groups.size(); ++k) {
                const std::size_t g_prev = present_groups[k];
                const std::size_t g_next = present_groups[k + 1];
                for (std::size_t u : systems_in_group[g_prev]) {
                    for (std::size_t v : systems_in_group[g_next]) {
                        add_hard_edge(u, v, EdgeKind::GroupBoundary, g_prev, g_next);
                    }
                }
            }
        }

        // 2) Explicit UpdateBefore / UpdateAfter hard edges.
        std::unordered_map<std::size_t, std::vector<std::size_t>> systems_of_type;
        systems_of_type.reserve(n);
        std::vector<std::size_t> scratch_ids;
        for (std::size_t i = 0; i < n; ++i) {
            scratch_ids.clear();
            entries_[i].system->GetSystemTypeIds(scratch_ids);
            for (std::size_t tid : scratch_ids) {
                systems_of_type[tid].push_back(i);
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            scratch_ids.clear();
            entries_[i].system->GetUpdateBefore(scratch_ids);
            for (std::size_t target_tid : scratch_ids) {
                if (auto it = systems_of_type.find(target_tid); it != systems_of_type.end()) {
                    for (std::size_t j : it->second) {
                        add_hard_edge(i, j, EdgeKind::UpdateBefore, 0, 0);
                    }
                }
            }
            scratch_ids.clear();
            entries_[i].system->GetUpdateAfter(scratch_ids);
            for (std::size_t target_tid : scratch_ids) {
                if (auto it = systems_of_type.find(target_tid); it != systems_of_type.end()) {
                    for (std::size_t j : it->second) {
                        add_hard_edge(j, i, EdgeKind::UpdateAfter, 0, 0);
                    }
                }
            }
        }

        // 3) Hard dataflow edges (Dependency order: writer before reader, excluding shared RMW ties).
        if (order_ == ScheduleOrder::Dependency) {
            for (std::size_t c = 0; c < total_slots; ++c) {
                const auto& ws = writers_of[c];
                const auto& rs = readers_of[c];
                if (ws.empty() || rs.empty()) continue;
                const bool is_resource = c >= comp_slots;
                const EdgeKind kind =
                    is_resource ? EdgeKind::ResourceDataflow : EdgeKind::ComponentDataflow;
                const std::size_t raw_id = is_resource ? (c - comp_slots) : c;
                for (std::size_t i : ws) {
                    const bool i_reads =
                        std::binary_search(deps[i].reads.begin(), deps[i].reads.end(), c);
                    for (std::size_t j : rs) {
                        if (i == j) continue;
                        if (i_reads &&
                            std::binary_search(deps[j].writes.begin(), deps[j].writes.end(), c)) {
                            continue;
                        }
                        add_hard_edge(i, j, kind, raw_id, 0);
                    }
                }
            }
        }

        // Validate acyclicity of all hard edges via Kahn's algorithm and build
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
            ThrowCycleError(world, adj, adj_reasons, indeg, group_order);
        }

        // 4) Soft conflict edges (tie-broken by registration order via Pearce-Kelly
        // dynamic topological maintenance without contradicting hard edges).
        std::vector<std::pair<std::size_t, std::size_t>> soft_edges;
        if (order_ == ScheduleOrder::Registration) {
            for (std::size_t c = 0; c < total_slots; ++c) {
                const auto& ws = writers_of[c];
                const auto& rs = readers_of[c];
                if (ws.empty()) continue;
                for (std::size_t wi = 0; wi < ws.size(); ++wi) {
                    const std::size_t i = ws[wi];
                    for (std::size_t wj = wi + 1; wj < ws.size(); ++wj) {
                        if (!has_edge(i, ws[wj])) {
                            soft_edges.emplace_back(i, ws[wj]);
                        }
                    }
                    auto rit = std::upper_bound(rs.begin(), rs.end(), i);
                    for (; rit != rs.end(); ++rit) {
                        if (!has_edge(i, *rit)) {
                            soft_edges.emplace_back(i, *rit);
                        }
                    }
                }
                for (std::size_t r : rs) {
                    auto wit = std::upper_bound(ws.begin(), ws.end(), r);
                    for (; wit != ws.end(); ++wit) {
                        if (!has_edge(r, *wit)) {
                            soft_edges.emplace_back(r, *wit);
                        }
                    }
                }
            }
        } else {
            for (std::size_t c = 0; c < total_slots; ++c) {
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

        // Build final deterministic dependents, indegree, start, serial_order, and levels.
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

        // Precompute exact serial execution order (registration-order tie-breaking)
        // so steady-state serial runs allocate nothing.
        graph.serial_order.reserve(n);
        {
            std::vector<std::size_t> indegree = graph.indegree;
            std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<std::size_t>> ready;
            for (std::size_t i : graph.start) {
                ready.push(i);
            }
            while (!ready.empty()) {
                const std::size_t i = ready.top();
                ready.pop();
                graph.serial_order.push_back(i);
                for (std::size_t j : graph.dependents[i]) {
                    if (--indegree[j] == 0) {
                        ready.push(j);
                    }
                }
            }
        }

        // Precompute topological wave levels for custom ITaskExecutor::Dispatch.
        {
            std::vector<std::size_t> indegree = graph.indegree;
            std::vector<std::size_t> current = graph.start;
            std::vector<std::size_t> next;
            while (!current.empty()) {
                next.clear();
                for (std::size_t i : current) {
                    for (std::size_t j : graph.dependents[i]) {
                        if (--indegree[j] == 0) {
                            next.push_back(j);
                        }
                    }
                }
                std::sort(next.begin(), next.end());
                graph.levels.push_back(std::move(current));
                current = std::move(next);
            }
        }

        graph_ = std::make_unique<ExecGraph>(std::move(graph));
        cached_world_id_ = world.WorldId();
        graph_dirty_ = false;
        return *graph_;
    }

    [[noreturn]] void ThrowCycleError(
        const World& world,
        const std::vector<std::vector<std::size_t>>& adj,
        const std::vector<std::vector<EdgeReason>>& adj_reasons,
        const std::vector<std::size_t>& remaining_indeg,
        const std::vector<GroupDescriptor>& group_order) const {
        const std::size_t n = entries_.size();
        // 3-color DFS over nodes remaining with indegree > 0 to extract an exact directed cycle.
        std::vector<std::uint8_t> color(n, 0); // 0=unvisited, 1=active, 2=done
        std::vector<std::size_t> path;
        std::vector<std::size_t> pos_in_path(n, 0);
        std::vector<std::size_t> cycle;

        auto dfs = [&](auto&& self, std::size_t u) -> bool {
            color[u] = 1;
            pos_in_path[u] = path.size();
            path.push_back(u);
            for (std::size_t v : adj[u]) {
                if (remaining_indeg[v] == 0) continue;
                if (color[v] == 1) {
                    for (std::size_t k = pos_in_path[v]; k < path.size(); ++k) {
                        cycle.push_back(path[k]);
                    }
                    cycle.push_back(v);
                    return true;
                }
                if (color[v] == 0 && self(self, v)) {
                    return true;
                }
            }
            path.pop_back();
            color[u] = 2;
            return false;
        };

        for (std::size_t i = 0; i < n; ++i) {
            if (remaining_indeg[i] > 0 && color[i] == 0) {
                if (dfs(dfs, i)) break;
            }
        }

        auto safe_name = [](const char* s, const char* fallback) -> const char* {
            return (s != nullptr && s[0] != '\0') ? s : fallback;
        };

        auto describe_edge = [&](std::size_t u, std::size_t v) -> std::string {
            for (const EdgeReason& r : adj_reasons[u]) {
                if (r.to != v) continue;
                switch (r.kind) {
                    case EdgeKind::GroupBoundary:
                        return std::string("group boundary (") +
                               safe_name(group_order[r.detail_a].name, "<unnamed group>") +
                               " -> " +
                               safe_name(group_order[r.detail_b].name, "<unnamed group>") + ")";
                    case EdgeKind::UpdateBefore:
                        return "UpdateBefore";
                    case EdgeKind::UpdateAfter:
                        return "UpdateAfter";
                    case EdgeKind::ComponentDataflow:
                        return std::string("component '") +
                               safe_name(world.GetComponentInfo(static_cast<ComponentTypeId>(r.detail_a)).name,
                                         "<unnamed component>") +
                               "' (writer -> reader)";
                    case EdgeKind::ResourceDataflow:
                        return std::string("resource '") +
                               safe_name(world.GetResourceName(static_cast<ResourceTypeId>(r.detail_a)),
                                         "<unnamed resource>") +
                               "' (writer -> reader)";
                }
            }
            return "dependency";
        };

        std::string msg = "ekit: Scheduler detected a cyclic dependency (cycle: ";
        for (std::size_t k = 0; k < cycle.size(); ++k) {
            if (k != 0) msg += " -> ";
            msg += safe_name(entries_[cycle[k]].system->GetName(), "<unnamed system>");
        }
        msg += "). Conflict reasons: [";
        for (std::size_t k = 0; k + 1 < cycle.size(); ++k) {
            if (k != 0) msg += "; ";
            msg += safe_name(entries_[cycle[k]].system->GetName(), "<unnamed system>");
            msg += " -> ";
            msg += safe_name(entries_[cycle[k + 1]].system->GetName(), "<unnamed system>");
            msg += ": ";
            msg += describe_edge(cycle[k], cycle[k + 1]);
        }
        msg += "]. Review SystemGroup, UpdateBefore/UpdateAfter, and Reads/Writes declarations.";
        throw EkitException(std::move(msg));
    }

    void RunWithCustomExecutor(World& world, const ExecGraph& graph, bool profile_run,
                               ThreadPool* fallback_pool) {
        for (const auto& level : graph.levels) {
            if (level.empty()) continue;
            std::mutex error_mutex;
            std::exception_ptr first_error;
            const std::function<void(std::size_t)> task_fn = [&](std::size_t idx) {
                try {
                    const std::size_t sys_idx = level[idx];
                    ThreadPool* sys_pool = entries_[sys_idx].has_world_execute ? nullptr : fallback_pool;
                    ExecuteSystem(world, sys_idx, profile_run, sys_pool, false);
                } catch (...) {
                    std::lock_guard<std::mutex> lock(error_mutex);
                    if (!first_error) {
                        first_error = std::current_exception();
                    }
                }
            };
            if (external_executor_) {
                external_executor_->Dispatch(level.size(), task_fn);
            } else {
                executor_fn_(level.size(), task_fn);
            }
            if (first_error) {
                std::rethrow_exception(first_error);
            }
        }
    }

    struct ReadyItem {
        std::size_t index = 0;
        std::uint64_t weight = 0;
    };

    struct ReadyLess {
        // Max-heap: higher EMA weight first; ties broken by smaller registration index.
        bool operator()(const ReadyItem& a, const ReadyItem& b) const noexcept {
            return (a.weight != b.weight) ? (a.weight < b.weight) : (a.index > b.index);
        }
    };

    struct RunState {
        Scheduler* scheduler = nullptr;
        World* world = nullptr;
        const ExecGraph* graph = nullptr;
        ThreadPool* pool = nullptr;
        bool profile_run = false;

        std::atomic<std::size_t> in_flight{1}; // +1 held by caller during initial submission
        std::atomic<std::size_t> active_tasks{0}; // submitted lambdas not yet finished on pool workers
        std::atomic<bool> failed{false};
        std::mutex ready_mutex;
        std::vector<ReadyItem> ready;
        std::mutex done_mutex;
        std::condition_variable done_cv;
        std::mutex error_mutex;
        std::exception_ptr first_error;

        void Reset(Scheduler* sched, World* w, const ExecGraph* g, ThreadPool* p, bool prof) noexcept {
            scheduler = sched;
            world = w;
            graph = g;
            pool = p;
            profile_run = prof;
            in_flight.store(1, std::memory_order_relaxed);
            failed.store(false, std::memory_order_relaxed);
            ready.clear(); // retains capacity across frames -> 0 heap allocations
            first_error = nullptr;
        }

        void FinishOne() {
            if (in_flight.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(done_mutex);
                done_cv.notify_all();
            }
        }

        void RecordError(std::exception_ptr err) {
            if (!err) return;
            failed.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(error_mutex);
            if (!first_error) {
                first_error = std::move(err);
            }
        }

        bool TryPopReady(std::size_t& out) {
            std::lock_guard<std::mutex> lock(ready_mutex);
            if (ready.empty()) return false;
            std::pop_heap(ready.begin(), ready.end(), ReadyLess{});
            out = ready.back().index;
            ready.pop_back();
            return true;
        }

        void ExecuteOne(std::size_t i, const std::shared_ptr<RunState>& self) {
            // Skip downstream systems (indegree > 0) once any upstream system has failed.
            if (graph->indegree[i] == 0 || !failed.load(std::memory_order_acquire)) {
                bool this_failed = false;
                try {
                    scheduler->ExecuteSystem(*world, i, profile_run, pool, true);
                } catch (...) {
                    this_failed = true;
                    RecordError(std::current_exception());
                }
                // Only launch dependents when this system succeeded and the run has not failed.
                if (!this_failed && !failed.load(std::memory_order_acquire)) {
                    try {
                        const auto& deps = graph->dependents[i];
                        if (deps.size() <= 1) {
                            for (std::size_t j : deps) {
                                if (scheduler->run_indegree_[j].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                                    PushAndSubmit(j, self);
                                }
                            }
                        } else {
                            // Batch newly-unlocked dependents on stack (zero heap allocation)
                            // and submit heaviest-EMA first for LPT load balancing.
                            std::size_t unlocked[32];
                            std::size_t count = 0;
                            auto flush_unlocked = [&]() {
                                if (count > 1) {
                                    std::sort(unlocked, unlocked + count,
                                              [sched = scheduler](std::size_t a, std::size_t b) noexcept {
                                                  const std::uint64_t ea = sched->GetEmaNs(a);
                                                  const std::uint64_t eb = sched->GetEmaNs(b);
                                                  return (ea != eb) ? (ea > eb) : (a < b);
                                              });
                                }
                                for (std::size_t k = 0; k < count; ++k) {
                                    PushAndSubmit(unlocked[k], self);
                                }
                                count = 0;
                            };
                            for (std::size_t j : deps) {
                                if (scheduler->run_indegree_[j].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                                    unlocked[count++] = j;
                                    if (count == 32) {
                                        flush_unlocked();
                                    }
                                }
                            }
                            if (count > 0) {
                                flush_unlocked();
                            }
                        }
                    } catch (...) {
                        RecordError(std::current_exception());
                    }
                }
            }
            FinishOne();
        }

        bool TryRunOneReady(const std::shared_ptr<RunState>& self) {
            std::size_t i = 0;
            if (!TryPopReady(i)) return false;
            ExecuteOne(i, self);
            return true;
        }

        void PushAndSubmit(std::size_t i, const std::shared_ptr<RunState>& self) {
            const std::uint64_t weight = scheduler->GetEmaNs(i);
            in_flight.fetch_add(1, std::memory_order_relaxed);
            bool pushed = false;
            bool task_counted = false;
            try {
                {
                    std::lock_guard<std::mutex> lock(ready_mutex);
                    ready.push_back(ReadyItem{i, weight});
                    std::push_heap(ready.begin(), ready.end(), ReadyLess{});
                    pushed = true;
                }
                active_tasks.fetch_add(1, std::memory_order_relaxed);
                task_counted = true;
                pool->Submit([state = self] {
                    struct ActiveTaskGuard {
                        RunState* rs;
                        ~ActiveTaskGuard() noexcept {
                            rs->active_tasks.fetch_sub(1, std::memory_order_release);
                        }
                    } guard{state.get()};
                    state->TryRunOneReady(state);
                });
            } catch (...) {
                if (task_counted) {
                    active_tasks.fetch_sub(1, std::memory_order_release);
                }
                failed.store(true, std::memory_order_release);
                if (pushed) {
                    bool removed = false;
                    {
                        std::lock_guard<std::mutex> lock(ready_mutex);
                        if (!ready.empty()) {
                            auto it = std::find_if(
                                ready.begin(), ready.end(),
                                [i](const ReadyItem& item) noexcept { return item.index == i; });
                            if (it != ready.end()) {
                                ready.erase(it);
                                std::make_heap(ready.begin(), ready.end(), ReadyLess{});
                            } else {
                                // A worker already popped `i` (higher priority); cancel one
                                // remaining queued leaf to preserve (# wakeups) >= (# ready items).
                                ready.pop_back();
                            }
                            removed = true;
                        }
                    }
                    if (removed) {
                        FinishOne();
                    }
                } else {
                    FinishOne();
                }
                throw;
            }
        }
    };

    void RunWithThreadPool(World& world, const ExecGraph& graph, ThreadPool& active_pool,
                           bool profile_run) {
        const std::size_t n = entries_.size();

        // Reuse the atomic indegree and EMA timing buffers across runs.
        if (run_indegree_cap_ < n) {
            run_indegree_ = std::make_unique<std::atomic<std::size_t>[]>(n);
            run_indegree_cap_ = n;
        }
        for (std::size_t i = 0; i < n; ++i) {
            run_indegree_[i].store(graph.indegree[i], std::memory_order_relaxed);
        }
        EnsureTimingSlots(n);

        // Reuse RunState across parallel runs (0 heap allocations once warmed).
        // When active_tasks == 0 (acquire), every previously submitted worker
        // task has finished touching RunState and synchronized via release.
        std::shared_ptr<RunState> state;
        if (cached_run_state_ &&
            cached_run_state_->active_tasks.load(std::memory_order_acquire) == 0) {
            state = cached_run_state_;
            state->Reset(this, &world, &graph, &active_pool, profile_run);
        } else {
            state = std::make_shared<RunState>();
            state->Reset(this, &world, &graph, &active_pool, profile_run);
            cached_run_state_ = state;
        }

        // Order initial ready wave by descending EMA duration (LPT), ties broken
        // by original registration order. Reuses start_order_ with 0 allocations.
        if (graph.start.size() > 1) {
            start_order_.assign(graph.start.begin(), graph.start.end());
            std::sort(start_order_.begin(), start_order_.end(),
                      [this](std::size_t a, std::size_t b) noexcept {
                          const std::uint64_t ea = GetEmaNs(a);
                          const std::uint64_t eb = GetEmaNs(b);
                          return (ea != eb) ? (ea > eb) : (a < b);
                      });
        }
        const auto& initial_systems =
            (graph.start.size() > 1) ? start_order_ : graph.start;

        std::exception_ptr submit_error;
        try {
            for (std::size_t i : initial_systems) {
                state->PushAndSubmit(i, state);
            }
        } catch (...) {
            state->failed.store(true, std::memory_order_release);
            submit_error = std::current_exception();
        }
        state->FinishOne(); // release caller's initial submission guard

        if (active_pool.IsWorkerThread()) {
            // Guaranteed self-progress regardless of detail::help_depth: always
            // drain this RunState's ready queue first before falling back to
            // bounded helping of unrelated pool tasks.
            while (state->in_flight.load(std::memory_order_acquire) != 0) {
                if (state->TryRunOneReady(state)) {
                    continue;
                }
                if (detail::help_depth < detail::kMaxHelpDepth) {
                    ++detail::help_depth;
                    const bool ran = active_pool.TryRunOne();
                    --detail::help_depth;
                    if (ran) {
                        continue;
                    }
                }
                std::this_thread::yield();
            }
        } else {
            std::unique_lock<std::mutex> lock(state->done_mutex);
            state->done_cv.wait(lock, [&] {
                return state->in_flight.load(std::memory_order_acquire) == 0;
            });
        }

        std::exception_ptr run_error = std::move(state->first_error);
        if (submit_error) std::rethrow_exception(submit_error);
        if (run_error) std::rethrow_exception(run_error);
    }

    void RunImpl(World& world, bool parallel) {
        if (entries_.empty()) {
            return;
        }

        struct RunActiveGuard {
            std::atomic<bool>& flag;
            explicit RunActiveGuard(std::atomic<bool>& f) : flag(f) {
                bool expected = false;
                if (!flag.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                    throw EkitException(
                        "ekit: Scheduler::Run() cannot be invoked concurrently or re-entrantly.");
                }
            }
            ~RunActiveGuard() noexcept {
                flag.store(false, std::memory_order_release);
            }
        };
        RunActiveGuard run_guard(in_run_);

        const ExecGraph& graph = BuildGraph(world);
        if (!all_started_) {
            Initialize(world);
        }
        const std::size_t n = entries_.size();

        struct FrameProfileGuard {
            Scheduler* self = nullptr;
            std::chrono::steady_clock::time_point start{};
            ~FrameProfileGuard() noexcept {
                if (self != nullptr) {
                    const auto end = std::chrono::steady_clock::now();
                    const double ms = std::chrono::duration<double, std::milli>(end - start).count();
                    self->total_frame_ms_ += ms;
                    ++self->profiled_frames_;
                }
            }
        };

        // Snapshot profiling_enabled_ once per Run so mid-frame EnableProfiling()
        // never causes OOB writes or data races (takes effect cleanly on next Run).
        const bool profile_run = profiling_enabled_.load(std::memory_order_acquire);
        FrameProfileGuard frame_guard;
        if (profile_run) {
            EnsureProfileSlots();
            frame_guard.self = this;
            frame_guard.start = std::chrono::steady_clock::now();
        }

        if (!parallel) {
            if (!profile_run && !graph.any_require_for_update && !graph.any_pool_only_system) {
                for (std::size_t i : graph.serial_order) {
                    entries_[i].system->Execute(world);
                }
                return;
            }
            ThreadPool* fallback = graph.any_pool_only_system ? EnsureInlineFallbackPool() : nullptr;
            for (std::size_t i : graph.serial_order) {
                ThreadPool* sys_pool = entries_[i].has_world_execute ? nullptr : fallback;
                ExecuteSystem(world, i, profile_run, sys_pool, false);
            }
            return;
        }

        if (external_executor_ || executor_fn_) {
            ThreadPool* fallback = graph.any_pool_only_system ? EnsureInlineFallbackPool() : nullptr;
            RunWithCustomExecutor(world, graph, profile_run, fallback);
            return;
        }

        const std::size_t workers = external_pool_ ? external_pool_->ThreadCount() : thread_count_;
        if (workers <= 1) {
            if (!profile_run && !graph.any_require_for_update && !graph.any_pool_only_system &&
                !(external_pool_ != nullptr && graph.any_pool_execute)) {
                for (std::size_t i : graph.serial_order) {
                    entries_[i].system->Execute(world);
                }
                return;
            }
            ThreadPool* fallback =
                (graph.any_pool_only_system && !external_pool_) ? EnsureInlineFallbackPool() : nullptr;
            for (std::size_t i : graph.serial_order) {
                ThreadPool* sys_pool = nullptr;
                if (entries_[i].has_pool_execute && external_pool_ != nullptr) {
                    sys_pool = external_pool_;
                } else if (!entries_[i].has_world_execute) {
                    sys_pool = fallback;
                }
                ExecuteSystem(world, i, profile_run, sys_pool, false);
            }
            return;
        }

        if (n == 1) {
            if (entries_[0].has_pool_execute) {
                ThreadPool* active_pool = external_pool_;
                if (!active_pool) {
                    EnsurePool();
                    active_pool = pool_.get();
                }
                ExecuteSystem(world, 0, profile_run, active_pool, false);
                return;
            }
            if (!profile_run && !graph.any_require_for_update) {
                entries_[0].system->Execute(world);
                return;
            }
            ExecuteSystem(world, 0, profile_run, nullptr, false);
            return;
        }

        ThreadPool* active_pool = external_pool_;
        if (!active_pool) {
            EnsurePool();
            active_pool = pool_.get();
        }
        RunWithThreadPool(world, graph, *active_pool, profile_run);
    }

    void EnsurePool() {
        if (!pool_) {
            pool_ = std::make_unique<ThreadPool>(thread_count_);
        }
    }

    ThreadPool* EnsureInlineFallbackPool() {
        if (!inline_fallback_pool_) {
            inline_fallback_pool_ = std::make_unique<ThreadPool>(1);
        }
        return inline_fallback_pool_.get();
    }

    std::vector<SystemEntry> entries_;
    std::vector<std::size_t> init_order_;
    std::vector<GroupDescriptor> explicit_groups_;
    std::unique_ptr<ThreadPool> pool_;
    std::unique_ptr<ThreadPool> inline_fallback_pool_;
    ThreadPool* external_pool_ = nullptr;
    ITaskExecutor* external_executor_ = nullptr;
    DispatchFn executor_fn_;
    std::size_t custom_worker_count_ = 0;
    std::unique_ptr<ExecGraph> graph_;
    std::unique_ptr<std::atomic<std::size_t>[]> run_indegree_;
    std::size_t run_indegree_cap_ = 0;
    std::unique_ptr<TimingSlot[]> timing_slots_;
    std::size_t timing_slots_cap_ = 0;
    std::size_t timing_slots_count_ = 0;
    std::vector<std::size_t> start_order_;
    std::shared_ptr<RunState> cached_run_state_;
    std::uint64_t cached_world_id_ = 0;
    bool graph_dirty_ = true;
    bool all_started_ = false;
    std::atomic<bool> in_run_{false};
    std::atomic<bool> profiling_enabled_{EKIT_ENABLE_PROFILING != 0};
    std::vector<ProfileSlot> profile_slots_;
    double total_frame_ms_ = 0.0;
    std::uint64_t profiled_frames_ = 0;
    std::size_t thread_count_;
    ScheduleOrder order_;
};

} // namespace ekit
