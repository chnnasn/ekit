#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using ekit::CleanupGroup;
using ekit::DefaultSystemGroup;
using ekit::EkitException;
using ekit::Entity;
using ekit::ITaskExecutor;
using ekit::InitializationGroup;
using ekit::LateUpdateGroup;
using ekit::ParallelOptions;
using ekit::ParallelScheduleMode;
using ekit::PresentationGroup;
using ekit::ScheduleOrder;
using ekit::Scheduler;
using ekit::SimulationGroup;
using ekit::ThreadPool;
using ekit::TypeList;
using ekit::World;

// ---------------------------------------------------------------------------
// Components, Tags, Resources, and Custom Groups for v0.4.0 tests
// ---------------------------------------------------------------------------

struct V4Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V4Position);
};

struct V4Velocity {
    float vx = 1.f;
    float vy = 0.f;
    EKIT_COMPONENT(V4Velocity);
};

struct V4Target {
    int id = 0;
    EKIT_COMPONENT(V4Target);
};

struct V4SparseNote {
    std::string text;
    EKIT_COMPONENT(V4SparseNote);
};

struct V4ActiveTag {
    EKIT_TAG(V4ActiveTag);
};

struct V4SparseFlagTag {
    EKIT_TAG(V4SparseFlagTag);
};

struct V4Config {
    int tick = 0;
    EKIT_RESOURCE(V4Config);
};

struct CustomPhysicsGroup {
    static constexpr const char* GetGroupName() noexcept { return "CustomPhysicsGroup"; }
};

struct CustomPostGroup {};

// Forward-declared unregistered system type to verify UpdateBefore/UpdateAfter
// safely ignore unregistered (and even incomplete) target types.
struct V4UnregisteredForwardSystem;

// ---------------------------------------------------------------------------
// 1. SystemGroup Ordering
// ---------------------------------------------------------------------------

struct V4InitSys {
    using Writes = TypeList<>;
    using UpdateInGroup = InitializationGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Init");
    }
};

struct V4SimSys {
    using Writes = TypeList<>;
    using UpdateInGroup = SimulationGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Sim");
    }
};

struct V4PhysicsSys {
    using Writes = TypeList<>;
    using UpdateInGroup = CustomPhysicsGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Physics");
    }
};

struct V4LateSys {
    using Writes = TypeList<>;
    using UpdateInGroup = LateUpdateGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Late");
    }
};

struct V4PresentSys {
    using Writes = TypeList<>;
    using UpdateInGroup = PresentationGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Present");
    }
};

struct V4CleanupSys {
    using Writes = TypeList<>;
    using UpdateInGroup = CleanupGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Cleanup");
    }
};

struct V4DefaultGroupSys {
    using Writes = TypeList<>;
    // No UpdateInGroup -> defaults to DefaultSystemGroup
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Default");
    }
};

struct V4UnregisteredGroupSys {
    using Writes = TypeList<>;
    using UpdateInGroup = CustomPostGroup;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("CustomPost");
    }
};

TEST(v04_system_group_ordering) {
    World world;
    std::vector<std::string> log;
    std::mutex mtx;

    Scheduler sched(4);
    // Explicit group order (AddGroup is idempotent when repeated).
    sched.AddGroup<InitializationGroup>()
         .AddGroup<SimulationGroup>()
         .AddGroup<SimulationGroup>() // idempotent duplicate
         .AddGroup<CustomPhysicsGroup>()
         .AddGroup<LateUpdateGroup>()
         .AddGroup<PresentationGroup>()
         .AddGroup<CleanupGroup>();

    // Register systems intentionally out of group order.
    sched.AddSystem(V4CleanupSys{&log, &mtx})
         .AddSystem(V4UnregisteredGroupSys{&log, &mtx}) // not in AddGroup -> appended after Cleanup
         .AddSystem(V4DefaultGroupSys{&log, &mtx})      // DefaultSystemGroup not in AddGroup -> appended after CustomPost
         .AddSystem(V4PresentSys{&log, &mtx})
         .AddSystem(V4LateSys{&log, &mtx})
         .AddSystem(V4PhysicsSys{&log, &mtx})
         .AddSystem(V4SimSys{&log, &mtx})
         .AddSystem(V4InitSys{&log, &mtx});

    sched.Run(world);

    const std::vector<std::string> expected = {
        "Init", "Sim", "Physics", "Late", "Present", "Cleanup", "CustomPost", "Default"
    };
    CHECK(log == expected);

    // Single-threaded must match identically.
    log.clear();
    sched.RunSingleThreaded(world);
    CHECK(log == expected);

    // Empty intermediate group still enforces boundary between Init and Cleanup.
    log.clear();
    Scheduler sparse_groups(4);
    sparse_groups.AddGroup<InitializationGroup>()
                 .AddGroup<SimulationGroup>() // no systems in this group
                 .AddGroup<CleanupGroup>()
                 .AddSystem(V4CleanupSys{&log, &mtx})
                 .AddSystem(V4InitSys{&log, &mtx});
    sparse_groups.Run(world);
    CHECK(log == std::vector<std::string>({"Init", "Cleanup"}));
}

// ---------------------------------------------------------------------------
// 2. Explicit UpdateBefore / UpdateAfter & ReactiveSystem Forwarding
// ---------------------------------------------------------------------------

struct V4OrderMid;

struct V4OrderFirst {
    using Writes = TypeList<V4Position>;
    using UpdateBefore = TypeList<V4OrderMid, V4UnregisteredForwardSystem>;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("First");
    }
};

struct V4OrderMid {
    using Writes = TypeList<V4Position>;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Mid");
    }
};

struct V4OrderLast {
    using Writes = TypeList<V4Position>;
    using UpdateAfter = TypeList<V4OrderMid, V4UnregisteredForwardSystem>;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("Last");
    }
};

struct V4ReactiveWithMeta {
    using Observe = TypeList<V4Position>;
    using Reads = TypeList<V4Position>;
    using UpdateInGroup = LateUpdateGroup;
    using RequireForUpdate = TypeList<V4Position>;

    std::vector<std::string>* log;
    void OnCreate(World&) { log->push_back("Reactive:OnCreate"); }
    void OnStart(World&) { log->push_back("Reactive:OnStart"); }
    void OnStop(World&) { log->push_back("Reactive:OnStop"); }
    void OnDestroy(World&) { log->push_back("Reactive:OnDestroy"); }
    void OnAdded(World&, Entity) { log->push_back("Reactive:OnAdded"); }
};

struct V4AfterReactiveSys {
    using Reads = TypeList<V4Position>;
    using UpdateInGroup = LateUpdateGroup;
    using UpdateAfter = TypeList<V4ReactiveWithMeta>;
    std::vector<std::string>* log;
    void Execute(World&) { log->push_back("AfterReactive"); }
};

TEST(v04_explicit_update_before_after_and_reactive_forwarding) {
    World world;
    world.RegisterComponent<V4Position>();

    std::vector<std::string> log;
    std::mutex mtx;

    // Register in reverse order; UpdateBefore / UpdateAfter override writer-writer registration order.
    Scheduler sched(4);
    sched.AddSystem(V4OrderLast{&log, &mtx})
         .AddSystem(V4OrderMid{&log, &mtx})
         .AddSystem(V4OrderFirst{&log, &mtx});
    sched.Run(world);
    CHECK(log == std::vector<std::string>({"First", "Mid", "Last"}));

    // Also works with ScheduleOrder::Registration (UpdateBefore/After > Registration order).
    log.clear();
    Scheduler reg_sched(4, ScheduleOrder::Registration);
    reg_sched.AddSystem(V4OrderLast{&log, &mtx})
             .AddSystem(V4OrderMid{&log, &mtx})
             .AddSystem(V4OrderFirst{&log, &mtx});
    reg_sched.Run(world);
    CHECK(log == std::vector<std::string>({"First", "Mid", "Last"}));

    // ReactiveSystemAdapter forwards UpdateInGroup, UpdateAfter target match,
    // RequireForUpdate, and lifecycle hooks.
    log.clear();
    Scheduler reactive_sched(1);
    reactive_sched.AddGroup<SimulationGroup>()
                  .AddGroup<LateUpdateGroup>()
                  .AddSystem(V4AfterReactiveSys{&log})
                  .AddReactiveSystem(world, V4ReactiveWithMeta{&log});

    // No V4Position entities yet -> Reactive Execute skipped via RequireForUpdate,
    // but OnCreate & OnStart still ran, and AfterReactive ran after.
    reactive_sched.Run(world);
    CHECK(log == std::vector<std::string>({"Reactive:OnCreate", "Reactive:OnStart", "AfterReactive"}));

    // Create a V4Position entity -> Reactive OnAdded fires BEFORE AfterReactive.
    log.clear();
    auto e = world.Create();
    world.Add<V4Position>(e, 1.f, 2.f);
    reactive_sched.Run(world);
    CHECK(log == std::vector<std::string>({"Reactive:OnAdded", "AfterReactive"}));

    log.clear();
    reactive_sched.Shutdown(world);
    CHECK(log == std::vector<std::string>({"Reactive:OnStop", "Reactive:OnDestroy"}));
}

// ---------------------------------------------------------------------------
// 3. Actionable Cycle Diagnostics
// ---------------------------------------------------------------------------

struct V4DataCycleAlpha {
    static constexpr const char* GetSystemName() noexcept { return "V4DataCycleAlpha"; }
    using Reads = TypeList<V4Position>;
    using Writes = TypeList<V4Velocity>;
    void Execute(World&) {}
};

struct V4DataCycleBeta {
    static constexpr const char* GetSystemName() noexcept { return "V4DataCycleBeta"; }
    using Reads = TypeList<V4Velocity>;
    using Writes = TypeList<V4Position>;
    void Execute(World&) {}
};

struct V4GroupConflictSimReader {
    static constexpr const char* GetSystemName() noexcept { return "V4GroupConflictSimReader"; }
    using UpdateInGroup = SimulationGroup;
    using Reads = TypeList<V4Position>;
    void Execute(World&) {}
};

struct V4GroupConflictLateWriter {
    static constexpr const char* GetSystemName() noexcept { return "V4GroupConflictLateWriter"; }
    using UpdateInGroup = LateUpdateGroup;
    using Writes = TypeList<V4Position>;
    void Execute(World&) {}
};

struct V4OrderCycleA;
struct V4OrderCycleB {
    static constexpr const char* GetSystemName() noexcept { return "V4OrderCycleB"; }
    using UpdateInGroup = LateUpdateGroup;
    using UpdateBefore = TypeList<V4OrderCycleA>;
    using Reads = TypeList<>;
    void Execute(World&) {}
};
struct V4OrderCycleA {
    static constexpr const char* GetSystemName() noexcept { return "V4OrderCycleA"; }
    using UpdateInGroup = SimulationGroup;
    using Reads = TypeList<>;
    void Execute(World&) {}
};

struct V4ResCycleA {
    static constexpr const char* GetSystemName() noexcept { return "V4ResCycleA"; }
    using Writes = TypeList<V4Position>;
    using ReadResources = TypeList<V4Config>;
    void Execute(World&) {}
};

struct V4ResCycleB {
    static constexpr const char* GetSystemName() noexcept { return "V4ResCycleB"; }
    using Reads = TypeList<V4Position>;
    using WriteResources = TypeList<V4Config>;
    void Execute(World&) {}
};

struct V4SelfCycleSys {
    static constexpr const char* GetSystemName() noexcept { return "V4SelfCycleSys"; }
    using Reads = TypeList<>;
    using UpdateBefore = TypeList<V4SelfCycleSys>;
    void Execute(World&) {}
};

TEST(v04_cycle_diagnostics) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity>();
    world.RegisterResource<V4Config>();

    // 1) Component dataflow cycle
    {
        Scheduler sched(2);
        sched.AddSystem(V4DataCycleAlpha{})
             .AddSystem(V4DataCycleBeta{});
        bool caught = false;
        try {
            sched.Run(world);
        } catch (const std::runtime_error& err) {
            caught = true;
            const std::string msg = err.what();
            CHECK(msg.find("cyclic") != std::string::npos || msg.find("cycle") != std::string::npos);
            CHECK(msg.find("V4DataCycleAlpha") != std::string::npos);
            CHECK(msg.find("V4DataCycleBeta") != std::string::npos);
            CHECK(msg.find("->") != std::string::npos);
            CHECK(msg.find("V4Position") != std::string::npos);
            CHECK(msg.find("V4Velocity") != std::string::npos);
        }
        CHECK(caught);
        // Must NOT cache failed graph
        CHECK_THROWS_AS(sched.Run(world), EkitException);
    }

    // 2) Cross-group + dataflow cycle
    {
        Scheduler sched(2);
        sched.AddGroup<SimulationGroup>()
             .AddGroup<LateUpdateGroup>()
             .AddSystem(V4GroupConflictSimReader{})
             .AddSystem(V4GroupConflictLateWriter{});
        bool caught = false;
        try {
            sched.Run(world);
        } catch (const std::runtime_error& err) {
            caught = true;
            const std::string msg = err.what();
            CHECK(msg.find("cycle") != std::string::npos);
            CHECK(msg.find("V4GroupConflictSimReader") != std::string::npos);
            CHECK(msg.find("V4GroupConflictLateWriter") != std::string::npos);
            CHECK(msg.find("group boundary") != std::string::npos);
            CHECK(msg.find("SimulationGroup") != std::string::npos);
            CHECK(msg.find("LateUpdateGroup") != std::string::npos);
            CHECK(msg.find("V4Position") != std::string::npos);
        }
        CHECK(caught);
    }

    // 3) Cross-group + UpdateBefore cycle (also caught under Registration order)
    {
        Scheduler sched(2, ScheduleOrder::Registration);
        sched.AddGroup<SimulationGroup>()
             .AddGroup<LateUpdateGroup>()
             .AddSystem(V4OrderCycleA{})
             .AddSystem(V4OrderCycleB{});
        bool caught = false;
        try {
            sched.Run(world);
        } catch (const std::runtime_error& err) {
            caught = true;
            const std::string msg = err.what();
            CHECK(msg.find("cycle") != std::string::npos);
            CHECK(msg.find("V4OrderCycleA") != std::string::npos);
            CHECK(msg.find("V4OrderCycleB") != std::string::npos);
            CHECK(msg.find("group boundary") != std::string::npos);
            CHECK(msg.find("UpdateBefore") != std::string::npos);
        }
        CHECK(caught);
    }

    // 4) Resource + component cycle
    {
        Scheduler sched(2);
        sched.AddSystem(V4ResCycleA{})
             .AddSystem(V4ResCycleB{});
        bool caught = false;
        try {
            sched.Run(world);
        } catch (const std::runtime_error& err) {
            caught = true;
            const std::string msg = err.what();
            CHECK(msg.find("V4ResCycleA") != std::string::npos);
            CHECK(msg.find("V4ResCycleB") != std::string::npos);
            CHECK(msg.find("V4Config") != std::string::npos);
            CHECK(msg.find("V4Position") != std::string::npos);
        }
        CHECK(caught);
    }

    // 5) Self-cycle via UpdateBefore
    {
        Scheduler sched(1);
        sched.AddSystem(V4SelfCycleSys{});
        bool caught = false;
        try {
            sched.Run(world);
        } catch (const std::runtime_error& err) {
            caught = true;
            const std::string msg = err.what();
            CHECK(msg.find("V4SelfCycleSys -> V4SelfCycleSys") != std::string::npos);
            CHECK(msg.find("UpdateBefore") != std::string::npos);
        }
        CHECK(caught);
    }
}

// ---------------------------------------------------------------------------
// 4. System Lifecycle Hooks (OnCreate / OnStart / OnStop / OnDestroy)
// ---------------------------------------------------------------------------

struct V4LifecycleSys {
    using Reads = TypeList<>;
    std::string label;
    std::vector<std::string>* log;
    void OnCreate(World&) { log->push_back(label + ":Create"); }
    void OnStart(World&) { log->push_back(label + ":Start"); }
    void Execute(World&) { log->push_back(label + ":Exec"); }
    void OnStop(World&) { log->push_back(label + ":Stop"); }
    void OnDestroy(World&) { log->push_back(label + ":Destroy"); }
};

struct V4LateLifecycleSys {
    using Reads = TypeList<>;
    using UpdateInGroup = LateUpdateGroup;
    std::string label;
    std::vector<std::string>* log;
    void OnCreate(World&) { log->push_back(label + ":Create"); }
    void OnStart(World&) { log->push_back(label + ":Start"); }
    void Execute(World&) { log->push_back(label + ":Exec"); }
    void OnStop(World&) { log->push_back(label + ":Stop"); }
    void OnDestroy(World&) { log->push_back(label + ":Destroy"); }
};

struct V4CreateOnlySys {
    using Reads = TypeList<>;
    int* created_count;
    int* exec_count;
    void OnCreate(World&) { ++(*created_count); }
    void Execute(World&) { ++(*exec_count); }
};

TEST(v04_system_lifecycle_hooks) {
    World world;
    std::vector<std::string> log;

    Scheduler sched(1);
    sched.AddGroup<DefaultSystemGroup>()
         .AddGroup<LateUpdateGroup>()
         .AddSystem(V4LateLifecycleSys{"B", &log})
         .AddSystem(V4LifecycleSys{"A", &log});

    // Explicit Initialize: 2-phase (all OnCreate in order, then all OnStart in order).
    sched.Initialize(world);
    CHECK(log == std::vector<std::string>({"A:Create", "B:Create", "A:Start", "B:Start"}));

    // Idempotent second Initialize does nothing.
    log.clear();
    sched.Initialize(world);
    CHECK(log.empty());

    // Run executes without re-calling OnCreate/OnStart.
    sched.Run(world);
    CHECK(log == std::vector<std::string>({"A:Exec", "B:Exec"}));

    // Stop runs OnStop in reverse order; restart on next Run calls OnStart (NOT OnCreate).
    log.clear();
    sched.Stop(world);
    CHECK(log == std::vector<std::string>({"B:Stop", "A:Stop"}));

    log.clear();
    sched.Run(world);
    CHECK(log == std::vector<std::string>({"A:Start", "B:Start", "A:Exec", "B:Exec"}));

    // Adding a system after Run lazily initializes ONLY the newly added system.
    log.clear();
    int create_only_created = 0;
    int create_only_exec = 0;
    sched.AddSystem(V4CreateOnlySys{&create_only_created, &create_only_exec});
    sched.RunSingleThreaded(world);
    CHECK_EQ(create_only_created, 1);
    CHECK_EQ(create_only_exec, 1);
    CHECK(log == std::vector<std::string>({"A:Exec", "B:Exec"}));

    // Shutdown runs OnStop (if started) then OnDestroy (if created) in reverse order.
    log.clear();
    sched.Shutdown(world);
    CHECK(log == std::vector<std::string>({"B:Stop", "A:Stop", "B:Destroy", "A:Destroy"}));

    // Second Shutdown is a safe no-op.
    log.clear();
    sched.Shutdown(world);
    CHECK(log.empty());

    // Lazy initialization directly via Run (without calling Initialize first).
    log.clear();
    Scheduler lazy_sched(1);
    lazy_sched.AddSystem(V4LifecycleSys{"L", &log});
    lazy_sched.Run(world);
    lazy_sched.Run(world);
    CHECK(log == std::vector<std::string>({"L:Create", "L:Start", "L:Exec", "L:Exec"}));
    log.clear();
    lazy_sched.Shutdown(world);
    CHECK(log == std::vector<std::string>({"L:Stop", "L:Destroy"}));
}

// ---------------------------------------------------------------------------
// 5. RequireForUpdate (components, dense tags, sparse tags, mixed)
// ---------------------------------------------------------------------------

struct V4RequireCompSys {
    using Reads = TypeList<V4Position>;
    using RequireForUpdate = TypeList<V4Position, V4Target>;
    std::atomic<int>* runs;
    void Execute(World&) { runs->fetch_add(1, std::memory_order_relaxed); }
};

struct V4RequireDenseTagSys {
    using Reads = TypeList<>;
    using RequireForUpdate = TypeList<V4ActiveTag>;
    std::atomic<int>* runs;
    void Execute(World&) { runs->fetch_add(1, std::memory_order_relaxed); }
};

struct V4RequireSparseTagSys {
    using Reads = TypeList<>;
    using RequireForUpdate = TypeList<V4SparseFlagTag>;
    std::atomic<int>* runs;
    void Execute(World&) { runs->fetch_add(1, std::memory_order_relaxed); }
};

struct V4RequireMixedSys {
    using Reads = TypeList<V4Position>;
    using RequireForUpdate = TypeList<V4Position, V4ActiveTag>;
    std::atomic<int>* runs;
    void Execute(World&) { runs->fetch_add(1, std::memory_order_relaxed); }
};

struct V4DownstreamSys {
    using Reads = TypeList<V4Position>;
    using UpdateAfter = TypeList<V4RequireCompSys>;
    std::atomic<int>* runs;
    void Execute(World&) { runs->fetch_add(1, std::memory_order_relaxed); }
};

TEST(v04_require_for_update) {
    World world;
    world.RegisterComponents<V4Position, V4Target>();
    world.RegisterTag<V4ActiveTag>();
    world.RegisterSparseTag<V4SparseFlagTag>();

    std::atomic<int> comp_runs{0};
    std::atomic<int> dense_tag_runs{0};
    std::atomic<int> sparse_tag_runs{0};
    std::atomic<int> mixed_runs{0};
    std::atomic<int> downstream_runs{0};

    Scheduler sched(2);
    sched.AddSystem(V4RequireCompSys{&comp_runs})
         .AddSystem(V4RequireDenseTagSys{&dense_tag_runs})
         .AddSystem(V4RequireSparseTagSys{&sparse_tag_runs})
         .AddSystem(V4RequireMixedSys{&mixed_runs})
         .AddSystem(V4DownstreamSys{&downstream_runs});

    // Empty world: all RequireForUpdate systems skipped, downstream still runs!
    sched.Run(world);
    CHECK_EQ(comp_runs.load(), 0);
    CHECK_EQ(dense_tag_runs.load(), 0);
    CHECK_EQ(sparse_tag_runs.load(), 0);
    CHECK_EQ(mixed_runs.load(), 0);
    CHECK_EQ(downstream_runs.load(), 1);

    // Entity with only V4Position: still does NOT satisfy (V4Position, V4Target) or (V4Position, V4ActiveTag).
    Entity e1 = world.CreateWith(V4Position{1.f, 0.f});
    sched.RunSingleThreaded(world);
    CHECK_EQ(comp_runs.load(), 0);
    CHECK_EQ(dense_tag_runs.load(), 0);
    CHECK_EQ(sparse_tag_runs.load(), 0);
    CHECK_EQ(mixed_runs.load(), 0);
    CHECK_EQ(downstream_runs.load(), 2);

    // Add V4Target + V4ActiveTag + V4SparseFlagTag -> all run!
    world.Add<V4Target>(e1, 7);
    world.AddTag<V4ActiveTag>(e1);
    world.AddTag<V4SparseFlagTag>(e1);
    sched.Run(world);
    CHECK_EQ(comp_runs.load(), 1);
    CHECK_EQ(dense_tag_runs.load(), 1);
    CHECK_EQ(sparse_tag_runs.load(), 1);
    CHECK_EQ(mixed_runs.load(), 1);
    CHECK_EQ(downstream_runs.load(), 3);

    // Destroy entity -> all skipped again!
    world.Destroy(e1);
    sched.Run(world);
    CHECK_EQ(comp_runs.load(), 1);
    CHECK_EQ(dense_tag_runs.load(), 1);
    CHECK_EQ(sparse_tag_runs.load(), 1);
    CHECK_EQ(mixed_runs.load(), 1);
    CHECK_EQ(downstream_runs.load(), 4);

    // Unregistered component in RequireForUpdate throws cleanly.
    World empty_world;
    empty_world.RegisterComponent<V4Position>(); // V4Target NOT registered
    Scheduler bad_sched(1);
    bad_sched.AddSystem(V4RequireCompSys{&comp_runs});
    CHECK_THROWS_AS(bad_sched.Run(empty_world), EkitException);
}

// ---------------------------------------------------------------------------
// 6. External Executor / Shared ThreadPool & Nested Parallelism
// ---------------------------------------------------------------------------

class RecordingTaskExecutor final : public ITaskExecutor {
public:
    explicit RecordingTaskExecutor(std::size_t workers) : pool_(workers) {}

    std::size_t WorkerCount() const override { return pool_.ThreadCount(); }

    void Dispatch(std::size_t count, const std::function<void(std::size_t)>& fn) override {
        ++dispatch_calls;
        dispatched_items += count;
        ekit::detail::ParallelFor(
            pool_, count,
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    fn(i);
                }
            },
            ParallelOptions{1, 1, ParallelScheduleMode::FixedBatch});
    }

    std::size_t dispatch_calls = 0;
    std::size_t dispatched_items = 0;

private:
    ThreadPool pool_;
};

struct V4WritePos {
    using Writes = TypeList<V4Position>;
    std::atomic<int>* count;
    void Execute(World& w) {
        w.ForEach<V4Position>([](V4Position& p) { p.x += 1.f; });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4WriteVel {
    using Writes = TypeList<V4Velocity>;
    std::atomic<int>* count;
    void Execute(World& w) {
        w.ForEach<V4Velocity>([](V4Velocity& v) { v.vx += 1.f; });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4ReadBoth {
    using Reads = TypeList<V4Position, V4Velocity>;
    std::atomic<int>* count;
    void Execute(World&) {
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4ThrowSys {
    using Reads = TypeList<>;
    void Execute(World&) { throw EkitException("executor-boom"); }
};

TEST(v04_shared_thread_pool_and_custom_executors) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity>();
    for (int i = 0; i < 64; ++i) {
        world.CreateWith(V4Position{0.f, 0.f}, V4Velocity{0.f, 0.f});
    }

    // 1) Shared non-owning ThreadPool constructor
    ThreadPool shared_pool(4);
    {
        std::atomic<int> count{0};
        Scheduler sched(shared_pool);
        CHECK_EQ(sched.GetThreadCount(), 4u);
        sched.AddSystem(V4WritePos{&count})
             .AddSystem(V4WriteVel{&count})
             .AddSystem(V4ReadBoth{&count});
        sched.Run(world);
        CHECK_EQ(count.load(), 3);
    }
    // Pool must still be alive & usable after Scheduler destruction!
    {
        std::atomic<int> after{0};
        shared_pool.Submit([&] { after.fetch_add(1); });
        shared_pool.WaitAll();
        CHECK_EQ(after.load(), 1);
    }

    // 2) Custom ITaskExecutor via SetExecutor
    {
        RecordingTaskExecutor executor(3);
        std::atomic<int> count{0};
        Scheduler sched(1);
        sched.SetExecutor(executor);
        CHECK_EQ(sched.GetThreadCount(), 3u);
        sched.AddSystem(V4WritePos{&count})
             .AddSystem(V4WriteVel{&count})
             .AddSystem(V4ReadBoth{&count});
        sched.Run(world);
        CHECK_EQ(count.load(), 3);
        // Wave 0: {V4WritePos, V4WriteVel} (2 items), Wave 1: {V4ReadBoth} (1 item)
        CHECK_EQ(executor.dispatch_calls, 2u);
        CHECK_EQ(executor.dispatched_items, 3u);

        // Exception propagation through ITaskExecutor
        sched.AddSystem(V4ThrowSys{});
        CHECK_THROWS_AS(sched.Run(world), EkitException);
    }

    // 3) Callback-based SetExecutor(DispatchFn, workers)
    {
        std::size_t waves = 0;
        std::size_t items = 0;
        std::atomic<int> count{0};
        Scheduler sched;
        CHECK_THROWS_AS(sched.SetExecutor(Scheduler::DispatchFn{}, 2), EkitException);
        sched.SetExecutor(
            [&](std::size_t n, const std::function<void(std::size_t)>& fn) {
                ++waves;
                items += n;
                for (std::size_t i = 0; i < n; ++i) fn(i);
            },
            2);
        CHECK_EQ(sched.GetThreadCount(), 2u);
        sched.AddSystem(V4WritePos{&count})
             .AddSystem(V4ReadBoth{&count});
        sched.Run(world);
        CHECK_EQ(count.load(), 2);
        CHECK_EQ(waves, 2u);
        CHECK_EQ(items, 2u);

        // Switch back to SetExecutor(ThreadPool&) and SetThreadCount
        sched.SetExecutor(shared_pool);
        CHECK_EQ(sched.GetThreadCount(), 4u);
        sched.Run(world);
        CHECK_EQ(count.load(), 4);

        sched.SetThreadCount(2);
        CHECK_EQ(sched.GetThreadCount(), 2u);
        sched.Run(world);
        CHECK_EQ(count.load(), 6);
    }
}

struct V4NestedParallelPosSystem {
    using Writes = TypeList<V4Position>;
    ThreadPool* pool;
    std::atomic<int>* visited;
    void Execute(World& world) {
        world.Query<V4Position>().ForEachParallel(
            *pool,
            [&](V4Position& p) {
                p.x += 1.f;
                visited->fetch_add(1, std::memory_order_relaxed);
            },
            ParallelOptions{32, 64, ParallelScheduleMode::FixedBatch});
    }
};

struct V4NestedParallelVelSystem {
    using Writes = TypeList<V4Velocity>;
    ThreadPool* pool;
    std::atomic<int>* visited;
    void Execute(World& world) {
        world.Query<V4Velocity>().ForEachParallel(
            *pool,
            [&](V4Velocity& v) {
                v.vx += 2.f;
                visited->fetch_add(1, std::memory_order_relaxed);
            },
            ParallelOptions{16, 64, ParallelScheduleMode::Deterministic});
    }
};

struct V4NestedParallelTargetSystem {
    using Writes = TypeList<V4Target>;
    ThreadPool* pool;
    std::atomic<int>* visited;
    void Execute(World& world) {
        world.Query<V4Target>().ForEachParallel(
            *pool,
            [&](V4Target& t) {
                t.id += 1;
                visited->fetch_add(1, std::memory_order_relaxed);
            });
    }
};

TEST(v04_nested_foreach_parallel_inside_scheduler_no_deadlock) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity, V4Target>();
    constexpr int kEntities = 512;
    for (int i = 0; i < kEntities; ++i) {
        world.CreateWith(V4Position{0.f, 0.f}, V4Velocity{0.f, 0.f}, V4Target{0});
    }

    // Small 2-thread shared pool forces worker contention & nested help!
    ThreadPool shared_pool(2);
    Scheduler sched(shared_pool);

    std::atomic<int> pos_visits{0};
    std::atomic<int> vel_visits{0};
    std::atomic<int> tgt_visits{0};

    sched.AddSystem(V4NestedParallelPosSystem{&shared_pool, &pos_visits})
         .AddSystem(V4NestedParallelVelSystem{&shared_pool, &vel_visits})
         .AddSystem(V4NestedParallelTargetSystem{&shared_pool, &tgt_visits});

    constexpr int kRounds = 8;
    for (int r = 0; r < kRounds; ++r) {
        sched.Run(world);
    }

    CHECK_EQ(pos_visits.load(), kRounds * kEntities);
    CHECK_EQ(vel_visits.load(), kRounds * kEntities);
    CHECK_EQ(tgt_visits.load(), kRounds * kEntities);

    // Also test nested Scheduler::Run called from inside a worker thread of the same pool!
    std::atomic<int> inner_runs{0};
    Scheduler inner_sched(shared_pool);
    inner_sched.AddSystem(V4WritePos{&inner_runs})
               .AddSystem(V4WriteVel{&inner_runs});
    shared_pool.Submit([&] { inner_sched.Run(world); });
    shared_pool.WaitAll();
    CHECK_EQ(inner_runs.load(), 2);
}

// ---------------------------------------------------------------------------
// 7. ParallelOptions (Auto, FixedBatch, Deterministic, min/max batch clamping)
// ---------------------------------------------------------------------------

TEST(v04_parallel_options_modes_and_clamping) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity>();
    world.RegisterSparseComponent<V4SparseNote>();

    constexpr int kEntities = 600;
    for (int i = 0; i < kEntities; ++i) {
        Entity e = world.CreateWith(V4Position{static_cast<float>(i), 0.f});
        if (i % 2 == 0) {
            world.Add<V4Velocity>(e, 1.f, 2.f); // creates 2 dense archetypes
        }
        if (i % 3 == 0) {
            world.Add<V4SparseNote>(e, "n");
        }
    }

    ThreadPool pool(4);

    // Invalid options: min_batch_size > max_batch_size throws EkitException.
    CHECK_THROWS_AS(
        world.Query<V4Position>().ForEachParallel(
            pool, [](V4Position&) {}, ParallelOptions{128, 64, ParallelScheduleMode::Auto}),
        EkitException);

    // Test all three modes on dense multi-archetype query + sparse query + World shortcut.
    for (auto mode : {ParallelScheduleMode::Auto,
                      ParallelScheduleMode::FixedBatch,
                      ParallelScheduleMode::Deterministic}) {
        std::atomic<int> dense_seen{0};
        world.Query<V4Position>().ForEachParallel(
            pool,
            [&](V4Position& p) {
                p.y += 1.f;
                dense_seen.fetch_add(1, std::memory_order_relaxed);
            },
            ParallelOptions{32, 64, mode});
        CHECK_EQ(dense_seen.load(), kEntities);

        std::atomic<int> sparse_seen{0};
        world.ForEachParallel<V4SparseNote>(
            pool,
            [&](V4SparseNote&) { sparse_seen.fetch_add(1, std::memory_order_relaxed); },
            ParallelOptions{16, 32, mode});
        CHECK_EQ(sparse_seen.load(), kEntities / 3);
    }

    // Verify every entity got y incremented exactly 3 times (once per mode).
    bool all_three = true;
    world.ForEach<V4Position>([&](const V4Position& p) {
        if (p.y != 3.f) all_three = false;
    });
    CHECK(all_three);

    // Verify exact chunk clamping in detail::ParallelFor:
    // 1) FixedBatch(batch=25) on 200 items -> 8 chunks of exact size 25.
    {
        std::mutex m;
        std::vector<std::pair<std::size_t, std::size_t>> ranges;
        ekit::detail::ParallelFor(
            pool, std::size_t{200},
            [&](std::size_t b, std::size_t e) {
                std::lock_guard<std::mutex> lock(m);
                ranges.emplace_back(b, e);
            },
            ParallelOptions{25, 25, ParallelScheduleMode::FixedBatch});
        std::sort(ranges.begin(), ranges.end());
        CHECK_EQ(ranges.size(), 8u);
        for (std::size_t k = 0; k < 8; ++k) {
            CHECK_EQ(ranges[k].first, k * 25);
            CHECK_EQ(ranges[k].second, (k + 1) * 25);
        }
    }

    // 2) Auto with max_batch_size=32 on 1000 items -> every chunk <= 32.
    {
        std::atomic<std::size_t> max_seen{0};
        std::atomic<std::size_t> total{0};
        ekit::detail::ParallelFor(
            pool, std::size_t{1000},
            [&](std::size_t b, std::size_t e) {
                const std::size_t sz = e - b;
                total.fetch_add(sz, std::memory_order_relaxed);
                std::size_t cur = max_seen.load(std::memory_order_relaxed);
                while (sz > cur && !max_seen.compare_exchange_weak(cur, sz)) {}
            },
            ParallelOptions{16, 32, ParallelScheduleMode::Auto});
        CHECK_EQ(total.load(), 1000u);
        CHECK(max_seen.load() <= 32u);
    }

    // 3) Auto with min_batch_size=400 on 1000 items -> chunks of 400, 400, 200.
    {
        std::mutex m;
        std::vector<std::size_t> sizes;
        ekit::detail::ParallelFor(
            pool, std::size_t{1000},
            [&](std::size_t b, std::size_t e) {
                std::lock_guard<std::mutex> lock(m);
                sizes.push_back(e - b);
            },
            ParallelOptions{400, 0, ParallelScheduleMode::Auto});
        std::sort(sizes.begin(), sizes.end());
        CHECK(sizes == std::vector<std::size_t>({200u, 400u, 400u}));
    }

    // 4) Deterministic produces identical partition ranges across repeated runs.
    {
        auto capture = [&] {
            std::mutex m;
            std::vector<std::pair<std::size_t, std::size_t>> ranges;
            ekit::detail::ParallelFor(
                pool, std::size_t{300},
                [&](std::size_t b, std::size_t e) {
                    std::lock_guard<std::mutex> lock(m);
                    ranges.emplace_back(b, e);
                },
                ParallelOptions{0, 0, ParallelScheduleMode::Deterministic});
            std::sort(ranges.begin(), ranges.end());
            return ranges;
        };
        const auto run1 = capture();
        const auto run2 = capture();
        CHECK(run1 == run2);
        // 300 / 4 workers = 75 per partition -> 4 exact partitions
        CHECK_EQ(run1.size(), 4u);
        CHECK_EQ(run1[0].first, 0u);
        CHECK_EQ(run1[0].second, 75u);
        CHECK_EQ(run1[3].first, 225u);
        CHECK_EQ(run1[3].second, 300u);
    }
}

// ---------------------------------------------------------------------------
// 8. Review Regression Tests (Critical / High / Medium / Low)
// ---------------------------------------------------------------------------

struct V4EnableableFlag {
    int value = 0;
    EKIT_COMPONENT(V4EnableableFlag);
    EKIT_ENABLEABLE();
};

struct V4UpstreamThrow {
    using Writes = TypeList<V4Position>;
    std::atomic<int>* ran;
    void Execute(World&) {
        ran->fetch_add(1, std::memory_order_relaxed);
        throw EkitException("upstream-failure");
    }
};

struct V4DownstreamDirect {
    using Reads = TypeList<V4Position>;
    using Writes = TypeList<V4Velocity>;
    std::atomic<int>* ran;
    void Execute(World&) {
        ran->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4DownstreamTransitive {
    using Reads = TypeList<V4Velocity>;
    std::atomic<int>* ran;
    void Execute(World&) {
        ran->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4IndependentSibling {
    using Writes = TypeList<V4Target>;
    std::atomic<int>* ran;
    void Execute(World&) {
        ran->fetch_add(1, std::memory_order_relaxed);
    }
};

struct V4DiamondJoin {
    using Reads = TypeList<V4Position, V4Target>;
    std::atomic<int>* ran;
    void Execute(World&) {
        ran->fetch_add(1, std::memory_order_relaxed);
    }
};

TEST(v04_regression_upstream_throw_skips_downstream_dependents) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity, V4Target>();

    std::atomic<int> upstream{0};
    std::atomic<int> direct{0};
    std::atomic<int> transitive{0};
    std::atomic<int> sibling{0};
    std::atomic<int> join{0};

    Scheduler sched(4);
    sched.AddSystem(V4UpstreamThrow{&upstream})
         .AddSystem(V4DownstreamDirect{&direct})
         .AddSystem(V4DownstreamTransitive{&transitive})
         .AddSystem(V4IndependentSibling{&sibling})
         .AddSystem(V4DiamondJoin{&join});

    for (int round = 0; round < 20; ++round) {
        CHECK_THROWS_AS(sched.Run(world), EkitException);
    }
    CHECK_EQ(upstream.load(), 20);
    CHECK_EQ(direct.load(), 0);
    CHECK_EQ(transitive.load(), 0);
    CHECK_EQ(join.load(), 0);
    CHECK_EQ(sibling.load(), 20);
}

struct V4RequireEnableableReader {
    using Reads = TypeList<>; // intentionally does NOT list V4EnableableFlag in Reads
    using RequireForUpdate = TypeList<V4EnableableFlag>;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World&) {
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("RequireConsumer");
    }
};

struct V4EnablerWriter {
    using Writes = TypeList<V4EnableableFlag>;
    Entity target;
    std::vector<std::string>* log;
    std::mutex* mtx;
    void Execute(World& w) {
        w.Enable<V4EnableableFlag>(target);
        std::lock_guard<std::mutex> lock(*mtx);
        log->push_back("EnablerWriter");
    }
};

TEST(v04_regression_require_for_update_adds_implicit_read_dependency) {
    World world;
    world.RegisterComponent<V4EnableableFlag>();
    Entity e = world.CreateWith(V4EnableableFlag{42});
    world.Disable<V4EnableableFlag>(e);

    std::vector<std::string> log;
    std::mutex mtx;

    // Register RequireForUpdate consumer FIRST, writer/enabler SECOND.
    // Implicit read dependency on V4EnableableFlag must order EnablerWriter -> RequireConsumer!
    Scheduler sched(4);
    sched.AddSystem(V4RequireEnableableReader{&log, &mtx})
         .AddSystem(V4EnablerWriter{e, &log, &mtx});

    sched.Run(world);
    CHECK(log == std::vector<std::string>({"EnablerWriter", "RequireConsumer"}));

    // Repeated ticks reuse cached RequireForUpdate query cleanly.
    log.clear();
    world.Disable<V4EnableableFlag>(e);
    sched.RunSingleThreaded(world);
    CHECK(log == std::vector<std::string>({"EnablerWriter", "RequireConsumer"}));
}

TEST(v04_regression_teardown_order_preserved_when_graph_dirty) {
    World world;
    std::vector<std::string> log;

    Scheduler sched(1);
    sched.AddGroup<DefaultSystemGroup>()
         .AddGroup<LateUpdateGroup>()
         // Registered in reverse execution order: B (LateUpdateGroup) before A (DefaultSystemGroup)
         .AddSystem(V4LateLifecycleSys{"B", &log})
         .AddSystem(V4LifecycleSys{"A", &log});

    sched.Initialize(world);
    CHECK(log == std::vector<std::string>({"A:Create", "B:Create", "A:Start", "B:Start"}));

    // Mutate scheduler so graph_dirty_ becomes true (AddGroup + AddSystem of uninitialized C)
    log.clear();
    sched.AddGroup<CleanupGroup>();
    sched.AddSystem(V4LifecycleSys{"C", &log});

    // Stop must tear down in reverse init order (B then A), NOT reverse registration order!
    sched.Stop(world);
    CHECK(log == std::vector<std::string>({"B:Stop", "A:Stop"}));

    // Shutdown must destroy in reverse init order (B then A), skipping uncreated C.
    log.clear();
    sched.Shutdown(world);
    CHECK(log == std::vector<std::string>({"B:Destroy", "A:Destroy"}));
}

struct V4DeepNestedSystem {
    using Reads = TypeList<V4Position>;
    ThreadPool* pool;
    int remaining_depth;
    std::atomic<int>* leaf_hits;

    void Execute(World& world) {
        if (remaining_depth <= 0) {
            world.Query<V4Position>().ForEachParallel(
                *pool,
                [&](const V4Position&) {
                    leaf_hits->fetch_add(1, std::memory_order_relaxed);
                },
                ParallelOptions{16, 32, ParallelScheduleMode::FixedBatch});
            return;
        }
        // Spawn a nested 2-system Scheduler on the SAME 2-thread shared pool!
        Scheduler child(*pool);
        child.AddSystem(V4DeepNestedSystem{pool, remaining_depth - 1, leaf_hits})
             .AddSystem(V4ReadBoth{leaf_hits});
        child.Run(world);
    }
};

TEST(v04_regression_deep_nested_scheduler_beyond_help_depth_no_deadlock) {
    World world;
    world.RegisterComponents<V4Position, V4Velocity>();
    for (int i = 0; i < 64; ++i) {
        world.CreateWith(V4Position{static_cast<float>(i), 0.f}, V4Velocity{1.f, 0.f});
    }

    // 2-thread pool with nesting depth 12 (> kMaxHelpDepth == 8) must NEVER livelock/deadlock!
    ThreadPool shared_pool(2);
    std::atomic<int> leaf_hits{0};

    constexpr int kDepth = 12;
    Scheduler root(shared_pool);
    root.AddSystem(V4DeepNestedSystem{&shared_pool, kDepth, &leaf_hits})
        .AddSystem(V4ReadBoth{&leaf_hits});
    root.Run(world);

    // 1 root V4ReadBoth + kDepth nested V4ReadBoth + 64 entities at leaf ForEachParallel
    CHECK_EQ(leaf_hits.load(), 1 + kDepth + 64);
}

TEST(v04_regression_negative_count_parallel_for_and_const_world_shortcut) {
    ThreadPool pool(4);
    std::atomic<int> calls{0};

    for (auto mode : {ParallelScheduleMode::Auto,
                      ParallelScheduleMode::FixedBatch,
                      ParallelScheduleMode::Deterministic}) {
        ekit::detail::ParallelFor(
            pool, -5,
            [&](int, int) { calls.fetch_add(1, std::memory_order_relaxed); },
            ParallelOptions{8, 16, mode});
        ekit::detail::ParallelFor(
            pool, std::ptrdiff_t{-100},
            [&](std::ptrdiff_t, std::ptrdiff_t) { calls.fetch_add(1, std::memory_order_relaxed); },
            ParallelOptions{0, 0, mode});
    }
    CHECK_EQ(calls.load(), 0);

    // Signed int Index type is preserved consistently in parallel callback.
    std::atomic<int> int_sum{0};
    ekit::detail::ParallelFor(
        pool, 200,
        [&](int b, int e) {
            static_assert(std::is_same_v<decltype(b), int>);
            static_assert(std::is_same_v<decltype(e), int>);
            for (int i = b; i < e; ++i) {
                int_sum.fetch_add(i, std::memory_order_relaxed);
            }
        },
        ParallelOptions{25, 25, ParallelScheduleMode::FixedBatch});
    CHECK_EQ(int_sum.load(), 199 * 200 / 2);

    // const World::ForEachParallel overloads
    World world;
    world.RegisterComponent<V4Position>();
    for (int i = 0; i < 128; ++i) {
        world.CreateWith(V4Position{1.f, 0.f});
    }
    const World& cworld = world;
    std::atomic<int> const_count{0};
    cworld.ForEachParallel<V4Position>(pool, [&](const V4Position&) {
        const_count.fetch_add(1, std::memory_order_relaxed);
    });
    cworld.ForEachParallel<V4Position>(
        pool,
        [&](const V4Position&) { const_count.fetch_add(1, std::memory_order_relaxed); },
        ParallelOptions{16, 32, ParallelScheduleMode::Deterministic});
    CHECK_EQ(const_count.load(), 256);
}

} // namespace
