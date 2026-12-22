// v1.0+ Scheduler Hybrid Parallelism, LPT Load Balancing & RunState Reuse Tests
// Covers:
//   - ekit::HasPoolExecute<S> concept and ISystem::ExecuteWithPool default forwarding
//   - Hybrid Execute(World&, ThreadPool&) systems with Query::ForEachParallel(pool, ...)
//     across owned pool, shared external ThreadPool, single-system parallel pool,
//     custom ITaskExecutor fallback, and single-threaded fallback
//   - Dual-overload systems (both Execute(World&) and Execute(World&, ThreadPool&))
//   - ReactiveSystemAdapter forwarding of Execute(World&, ThreadPool&)
//   - Mixed classic + hybrid systems with SystemGroup, UpdateBefore/UpdateAfter,
//     RequireForUpdate, and EnableProfiling(true)
//   - Dynamic LPT (Longest Processing Time First) load balancing on start waves
//     and unlocked dependent waves
//   - Scheduler::GetThreadPool() accessor across all executor configurations
//   - 100-frame repeated parallel Run() stress & exception recovery verifying
//     cached_run_state_ reuse with zero races, stale errors, or hangs.

#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace v10_hybrid_test {

using ekit::Entity;
using ekit::Scheduler;
using ekit::ThreadPool;
using ekit::TypeList;
using ekit::World;

// ---------------------------------------------------------------------------
// Test Components, Tags & Resources
// ---------------------------------------------------------------------------

struct HybPos {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(HybPos);
};

struct HybVel {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(HybVel);
};

struct HybAccel {
    float ax = 0.f;
    float ay = 0.f;
    EKIT_COMPONENT(HybAccel);
};

struct HybScore {
    std::int64_t value = 0;
    EKIT_COMPONENT(HybScore);
};

struct HybActiveTag {
    EKIT_TAG(HybActiveTag);
};

struct HybClock {
    float dt = 1.f;
    std::uint32_t frame = 0;
    EKIT_RESOURCE(HybClock);
};

// ---------------------------------------------------------------------------
// Concept & System Helpers
// ---------------------------------------------------------------------------

struct ClassicOnlySys {
    using Writes = TypeList<HybPos>;
    void Execute(World&) {}
};

struct PoolOnlySys {
    using Writes = TypeList<HybPos>;
    void Execute(World&, ThreadPool&) {}
};

struct DualOverloadSys {
    using Writes = TypeList<HybPos>;
    std::atomic<int>* world_calls = nullptr;
    std::atomic<int>* pool_calls = nullptr;
    std::atomic<std::size_t>* last_pool_threads = nullptr;

    void Execute(World& world) {
        if (world_calls) world_calls->fetch_add(1, std::memory_order_relaxed);
        world.Query<HybPos>().ForEach([](HybPos& p) { p.x += 1.f; });
    }

    void Execute(World& world, ThreadPool& pool) {
        if (pool_calls) pool_calls->fetch_add(1, std::memory_order_relaxed);
        if (last_pool_threads) last_pool_threads->store(pool.ThreadCount(), std::memory_order_relaxed);
        world.Query<HybPos>().ForEachParallel(pool, [](HybPos& p) { p.x += 10.f; });
    }
};

struct ReactivePlainSys {
    using Observe = TypeList<HybScore>;
    using Reads = TypeList<HybScore>;
    void OnAdded(World&, Entity) {}
};

struct ReactiveHybridSys {
    using Observe = TypeList<HybScore>;
    using Writes = TypeList<HybScore>;
    std::atomic<int>* added_count = nullptr;
    std::atomic<int>* pool_exec_count = nullptr;
    std::atomic<std::size_t>* seen_threads = nullptr;

    void OnAdded(World&, Entity) {
        if (added_count) added_count->fetch_add(1, std::memory_order_relaxed);
    }

    void Execute(World& world, ThreadPool& pool) {
        if (pool_exec_count) pool_exec_count->fetch_add(1, std::memory_order_relaxed);
        if (seen_threads) seen_threads->store(pool.ThreadCount(), std::memory_order_relaxed);
        world.Query<HybScore>().ForEachParallel(pool, [](HybScore& s) { s.value += 5; });
    }
};

static_assert(!ekit::HasPoolExecute<ClassicOnlySys>);
static_assert(ekit::HasPoolExecute<PoolOnlySys>);
static_assert(ekit::HasPoolExecute<DualOverloadSys>);
static_assert(!ekit::HasPoolExecute<ekit::ReactiveSystemAdapter<ReactivePlainSys>>);
static_assert(ekit::HasPoolExecute<ekit::ReactiveSystemAdapter<ReactiveHybridSys>>);

// SystemType concept & ValidateSystemType align 1:1 with Scheduler::AddSystem
// for classic, pool-only hybrid, dual-overload, and reactive hybrid systems.
static_assert(ekit::SystemType<ClassicOnlySys>);
static_assert(ekit::SystemType<PoolOnlySys>);
static_assert(ekit::SystemType<DualOverloadSys>);
static_assert(ekit::SystemType<ekit::ReactiveSystemAdapter<ReactivePlainSys>>);
static_assert(ekit::SystemType<ekit::ReactiveSystemAdapter<ReactiveHybridSys>>);

// Pool-only reactive hybrid adapter must not expose 1-arg Execute(World&) so
// Scheduler routes it through ExecuteWithPool in every execution mode.
static_assert(!ekit::detail::HasWorldExecute<ekit::ReactiveSystemAdapter<ReactiveHybridSys>>);
static_assert(ekit::detail::HasWorldExecute<ekit::ReactiveSystemAdapter<ReactivePlainSys>>);

// Hybrid system that ONLY defines Execute(World&, ThreadPool&).
struct HybridIntegrateSystem {
    using Reads = TypeList<HybVel>;
    using Writes = TypeList<HybPos>;
    using ReadResources = TypeList<HybClock>;
    static constexpr const char* GetSystemName() noexcept { return "HybridIntegrateSystem"; }

    std::atomic<std::size_t>* last_threads = nullptr;
    std::atomic<const ThreadPool*>* last_pool = nullptr;

    void Execute(World& world, ThreadPool& pool) {
        if (last_threads) last_threads->store(pool.ThreadCount(), std::memory_order_relaxed);
        if (last_pool) last_pool->store(&pool, std::memory_order_relaxed);
        const float dt = world.GetResource<HybClock>().dt;
        world.Query<HybPos, const HybVel>().ForEachParallel(
            pool, [dt](HybPos& p, const HybVel& v) {
                p.x += v.vx * dt;
                p.y += v.vy * dt;
            });
    }
};

struct HybridAccelSystem {
    using Reads = TypeList<HybAccel>;
    using Writes = TypeList<HybVel>;
    using ReadResources = TypeList<HybClock>;
    static constexpr const char* GetSystemName() noexcept { return "HybridAccelSystem"; }

    void Execute(World& world, ThreadPool& pool) {
        const float dt = world.GetResource<HybClock>().dt;
        world.Query<HybVel, const HybAccel>().ForEachParallel(
            pool, [dt](HybVel& v, const HybAccel& a) {
                v.vx += a.ax * dt;
                v.vy += a.ay * dt;
            });
    }
};

// Custom ITaskExecutor for GetThreadPool() and pool-only fallback testing.
struct InlineCountingExecutor final : ekit::ITaskExecutor {
    std::atomic<std::size_t> dispatches{0};
    std::size_t WorkerCount() const override { return 4; }
    void Dispatch(std::size_t count, const std::function<void(std::size_t)>& fn) override {
        dispatches.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t i = 0; i < count; ++i) {
            fn(i);
        }
    }
};

// Custom ISystem subclass verifying default ExecuteWithPool forwarding.
struct LegacyCustomISystem final : ekit::ISystem {
    int runs = 0;
    void Execute(World&) override { ++runs; }
    void GetDependencies(World&, std::vector<ekit::ComponentTypeId>&,
                         std::vector<ekit::ComponentTypeId>&) override {}
    const char* GetName() const override { return "LegacyCustomISystem"; }
};

// ---------------------------------------------------------------------------
// Test 1: Hybrid Execute(World&, ThreadPool&) across Owned, External & Single
// ---------------------------------------------------------------------------

TEST(v10_hybrid_execute_owned_external_and_single_fallback) {
    constexpr std::size_t kEntities = 1024;

    auto init_world = [&](World& w) {
        w.RegisterComponent<HybPos>();
        w.RegisterComponent<HybVel>();
        w.RegisterComponent<HybAccel>();
        w.RegisterResource<HybClock>();
        w.SetResource<HybClock>(HybClock{1.f, 0});
        for (std::size_t i = 0; i < kEntities; ++i) {
            Entity e = w.Create();
            w.Add<HybPos>(e, 0.f, 0.f);
            w.Add<HybVel>(e, 1.f, 2.f);
            w.Add<HybAccel>(e, 0.5f, 0.25f);
        }
    };

    // 1) Owned 4-thread pool (multi-system parallel graph).
    {
        World world;
        init_world(world);
        std::atomic<std::size_t> seen_threads{0};
        std::atomic<const ThreadPool*> seen_pool{nullptr};
        Scheduler sched(4);
        sched.AddSystem(HybridAccelSystem{})
             .AddSystem(HybridIntegrateSystem{&seen_threads, &seen_pool});

        for (int f = 0; f < 5; ++f) {
            sched.Run(world);
        }

        CHECK_EQ(seen_threads.load(), std::size_t{4});
        CHECK(seen_pool.load() != nullptr);
        CHECK(seen_pool.load() == sched.GetThreadPool());

        // Frame k (1..5): vx = 1 + 0.5*k, vy = 2 + 0.25*k
        // sum(vx, k=1..5) = 5 + 0.5*15 = 12.5; sum(vy, k=1..5) = 10 + 0.25*15 = 13.75
        std::size_t checked = 0;
        world.Query<HybPos, HybVel>().ForEach([&](const HybPos& p, const HybVel& v) {
            CHECK(std::fabs(v.vx - 3.5f) < 1e-4f);
            CHECK(std::fabs(v.vy - 3.25f) < 1e-4f);
            CHECK(std::fabs(p.x - 12.5f) < 1e-4f);
            CHECK(std::fabs(p.y - 13.75f) < 1e-4f);
            ++checked;
        });
        CHECK_EQ(checked, kEntities);
    }

    // 2) Shared external ThreadPool (4 workers).
    {
        World world;
        init_world(world);
        ThreadPool shared_pool(4);
        std::atomic<std::size_t> seen_threads{0};
        std::atomic<const ThreadPool*> seen_pool{nullptr};
        Scheduler sched(shared_pool);
        sched.AddSystem(HybridAccelSystem{})
             .AddSystem(HybridIntegrateSystem{&seen_threads, &seen_pool});

        sched.Run(world);
        sched.Run(world);

        CHECK_EQ(seen_threads.load(), std::size_t{4});
        CHECK(seen_pool.load() == &shared_pool);
        CHECK(sched.GetThreadPool() == &shared_pool);

        // 2 frames: vx = 1 + 0.5*2 = 2.0, x = 1.5 + 2.0 = 3.5
        world.Query<HybPos, HybVel>().ForEach([&](const HybPos& p, const HybVel& v) {
            CHECK(std::fabs(v.vx - 2.0f) < 1e-4f);
            CHECK(std::fabs(p.x - 3.5f) < 1e-4f);
        });
    }

    // 3) Single hybrid system (n == 1) on 4-thread Scheduler still receives the 4-thread pool.
    {
        World world;
        init_world(world);
        std::atomic<std::size_t> seen_threads{0};
        std::atomic<const ThreadPool*> seen_pool{nullptr};
        Scheduler sched(4);
        sched.AddSystem(HybridIntegrateSystem{&seen_threads, &seen_pool});
        sched.Run(world);

        CHECK_EQ(seen_threads.load(), std::size_t{4});
        CHECK(seen_pool.load() != nullptr);
        CHECK(seen_pool.load() == sched.GetThreadPool());
        world.Query<HybPos>().ForEach([](const HybPos& p) {
            CHECK(std::fabs(p.x - 1.0f) < 1e-4f);
            CHECK(std::fabs(p.y - 2.0f) < 1e-4f);
        });
    }

    // 4) Single-threaded fallback (Scheduler::RunSingleThreaded and Scheduler(1)) on pool-only systems.
    {
        World world;
        init_world(world);
        std::atomic<std::size_t> seen_threads{0};
        std::atomic<const ThreadPool*> seen_pool{nullptr};
        Scheduler sched(4);
        sched.AddSystem(HybridAccelSystem{})
             .AddSystem(HybridIntegrateSystem{&seen_threads, &seen_pool});

        sched.RunSingleThreaded(world);
        CHECK_EQ(seen_threads.load(), std::size_t{1});
        CHECK(sched.GetThreadPool() == nullptr); // Owned parallel pool not created in single-threaded run

        Scheduler single_sched(1);
        single_sched.AddSystem(HybridAccelSystem{})
                    .AddSystem(HybridIntegrateSystem{&seen_threads, &seen_pool});
        single_sched.Run(world);
        CHECK_EQ(seen_threads.load(), std::size_t{1});
        CHECK(single_sched.GetThreadPool() == nullptr);

        // 2 total frames -> vx = 2.0, x = 3.5
        world.Query<HybPos, HybVel>().ForEach([&](const HybPos& p, const HybVel& v) {
            CHECK(std::fabs(v.vx - 2.0f) < 1e-4f);
            CHECK(std::fabs(p.x - 3.5f) < 1e-4f);
        });
    }

    // 5) Dual-overload system picks Execute(World&) single-threaded and Execute(World&, ThreadPool&) parallel.
    {
        World world;
        init_world(world);
        std::atomic<int> world_calls{0};
        std::atomic<int> pool_calls{0};
        std::atomic<std::size_t> pool_threads{0};
        Scheduler sched(4);
        sched.AddSystem(DualOverloadSys{&world_calls, &pool_calls, &pool_threads});

        sched.RunSingleThreaded(world);
        CHECK_EQ(world_calls.load(), 1);
        CHECK_EQ(pool_calls.load(), 0);

        sched.Run(world);
        CHECK_EQ(world_calls.load(), 1);
        CHECK_EQ(pool_calls.load(), 1);
        CHECK_EQ(pool_threads.load(), std::size_t{4});

        world.Query<HybPos>().ForEach([](const HybPos& p) {
            CHECK(std::fabs(p.x - 11.f) < 1e-4f);
        });
    }

    // 6) Custom ISystem subclass default ExecuteWithPool forwards cleanly to Execute(World&).
    {
        World world;
        ThreadPool pool(2);
        LegacyCustomISystem legacy;
        ekit::ISystem& iface = legacy;
        iface.ExecuteWithPool(world, pool);
        CHECK_EQ(legacy.runs, 1);
    }
}

// ---------------------------------------------------------------------------
// Test 2: Mixed Classic + Hybrid + Groups + Ordering + RequireForUpdate + Profiling
// ---------------------------------------------------------------------------

struct MixedInitClockSys {
    using UpdateInGroup = ekit::InitializationGroup;
    using WriteResources = TypeList<HybClock>;
    static constexpr const char* GetSystemName() noexcept { return "MixedInitClockSys"; }

    std::vector<std::string>* log = nullptr;
    std::mutex* log_mutex = nullptr;

    void Execute(World& world) {
        auto& clk = world.GetResource<HybClock>();
        ++clk.frame;
        if (log && log_mutex) {
            std::lock_guard<std::mutex> lock(*log_mutex);
            log->push_back("InitClock");
        }
    }
};

struct MixedHybridPhysicsSys;

struct MixedClassicPreSys {
    using UpdateInGroup = ekit::SimulationGroup;
    using UpdateBefore = TypeList<MixedHybridPhysicsSys>;
    using Writes = TypeList<HybAccel>;
    static constexpr const char* GetSystemName() noexcept { return "MixedClassicPreSys"; }

    std::vector<std::string>* log = nullptr;
    std::mutex* log_mutex = nullptr;

    void Execute(World& world) {
        world.Query<HybAccel>().ForEach([](HybAccel& a) { a.ax = 2.f; });
        if (log && log_mutex) {
            std::lock_guard<std::mutex> lock(*log_mutex);
            log->push_back("ClassicPre");
        }
    }
};

struct MixedHybridPhysicsSys {
    using UpdateInGroup = ekit::SimulationGroup;
    using Reads = TypeList<HybAccel>;
    using Writes = TypeList<HybVel, HybPos>;
    using ReadResources = TypeList<HybClock>;
    static constexpr const char* GetSystemName() noexcept { return "MixedHybridPhysicsSys"; }

    std::vector<std::string>* log = nullptr;
    std::mutex* log_mutex = nullptr;

    void Execute(World& world, ThreadPool& pool) {
        const float dt = world.GetResource<HybClock>().dt;
        world.Query<HybPos, HybVel, const HybAccel>().ForEachParallel(
            pool, [dt](HybPos& p, HybVel& v, const HybAccel& a) {
                v.vx += a.ax * dt;
                p.x += v.vx * dt;
            });
        if (log && log_mutex) {
            std::lock_guard<std::mutex> lock(*log_mutex);
            log->push_back("HybridPhysics");
        }
    }
};

struct MixedGuardedHybridSys {
    using UpdateInGroup = ekit::LateUpdateGroup;
    using UpdateAfter = TypeList<MixedHybridPhysicsSys>;
    using RequireForUpdate = TypeList<HybActiveTag>;
    using Writes = TypeList<HybScore>;
    static constexpr const char* GetSystemName() noexcept { return "MixedGuardedHybridSys"; }

    std::atomic<int>* runs = nullptr;

    void Execute(World& world, ThreadPool& pool) {
        if (runs) runs->fetch_add(1, std::memory_order_relaxed);
        world.Query<HybScore>().ForEachParallel(pool, [](HybScore& s) { s.value += 100; });
    }
};

TEST(v10_mixed_classic_hybrid_groups_ordering_require_and_profiling) {
    World world;
    world.RegisterComponent<HybPos>();
    world.RegisterComponent<HybVel>();
    world.RegisterComponent<HybAccel>();
    world.RegisterComponent<HybScore>();
    world.RegisterTag<HybActiveTag>();
    world.RegisterResource<HybClock>();
    world.SetResource<HybClock>(HybClock{1.f, 0});

    constexpr std::size_t kEntities = 512;
    std::vector<Entity> entities;
    entities.reserve(kEntities);
    for (std::size_t i = 0; i < kEntities; ++i) {
        Entity e = world.Create();
        world.Add<HybPos>(e, 0.f, 0.f);
        world.Add<HybVel>(e, 0.f, 0.f);
        world.Add<HybAccel>(e, 0.f, 0.f);
        world.Add<HybScore>(e, 0);
        entities.push_back(e);
    }

    std::vector<std::string> log;
    std::mutex log_mutex;
    std::atomic<int> guarded_runs{0};
    std::atomic<int> reactive_added{0};
    std::atomic<int> reactive_pool_runs{0};
    std::atomic<std::size_t> reactive_threads{0};

    Scheduler sched(4);
    sched.EnableProfiling(true);
    sched.AddGroup<ekit::InitializationGroup>()
         .AddGroup<ekit::SimulationGroup>()
         .AddGroup<ekit::LateUpdateGroup>()
         .AddSystem(MixedGuardedHybridSys{&guarded_runs})
         .AddSystem(MixedHybridPhysicsSys{&log, &log_mutex})
         .AddSystem(MixedClassicPreSys{&log, &log_mutex})
         .AddSystem(MixedInitClockSys{&log, &log_mutex})
         .AddReactiveSystem(world, ReactiveHybridSys{&reactive_added, &reactive_pool_runs, &reactive_threads});

    // Frame 1: no HybActiveTag -> MixedGuardedHybridSys must be skipped.
    sched.Run(world);
    CHECK_EQ(guarded_runs.load(), 0);
    CHECK_EQ(reactive_pool_runs.load(), 1);
    CHECK_EQ(reactive_threads.load(), std::size_t{4});
    CHECK_EQ(log.size(), std::size_t{3});
    CHECK(log[0] == "InitClock");
    CHECK(log[1] == "ClassicPre");
    CHECK(log[2] == "HybridPhysics");

    // Frame 2: add HybActiveTag and a new entity with HybScore -> guarded & reactive both run!
    world.AddTag<HybActiveTag>(entities[0]);
    Entity extra = world.Create();
    world.Add<HybScore>(extra, 0);
    log.clear();

    sched.Run(world);
    CHECK_EQ(guarded_runs.load(), 1);
    CHECK_EQ(reactive_added.load(), 1);
    CHECK_EQ(reactive_pool_runs.load(), 2);
    CHECK_EQ(log.size(), std::size_t{3});
    CHECK(log[0] == "InitClock");
    CHECK(log[1] == "ClassicPre");
    CHECK(log[2] == "HybridPhysics");

    // Verify profiling metrics captured both classic and hybrid systems accurately.
    const ekit::SchedulerProfile prof = sched.GetProfile();
    CHECK_EQ(prof.frames, std::uint64_t{2});
    CHECK(prof.total_frame_ms >= 0.0);
    CHECK_EQ(prof.systems.size(), std::size_t{5});
    // System 0 is MixedGuardedHybridSys: skipped once, ran once.
    CHECK(prof.systems[0].name == "MixedGuardedHybridSys");
    CHECK_EQ(prof.systems[0].skip_count, std::uint64_t{1});
    CHECK_EQ(prof.systems[0].run_count, std::uint64_t{1});
    // System 1 is MixedHybridPhysicsSys: ran twice.
    CHECK(prof.systems[1].name == "MixedHybridPhysicsSys");
    CHECK_EQ(prof.systems[1].run_count, std::uint64_t{2});
    CHECK_EQ(prof.systems[1].skip_count, std::uint64_t{0});

    // Verify deterministic ECS state after 2 frames:
    // HybAccel = 2 -> frame1: v=2, x=2; frame2: v=4, x=6.
    CHECK(std::fabs(world.Get<HybPos>(entities[0]).x - 6.f) < 1e-4f);
    CHECK_EQ(world.Get<HybScore>(entities[0]).value, std::int64_t{110}); // 5 + 100 + 5
    CHECK_EQ(world.Get<HybScore>(extra).value, std::int64_t{105});       // 100 + 5
}

// ---------------------------------------------------------------------------
// Test 3: Dynamic LPT (Longest Processing Time First) Load Balancing
// ---------------------------------------------------------------------------

struct LptWaveShared {
    std::atomic<int> start_seq{0};
    std::atomic<int> heavy_seq{-1};
    std::atomic<int> fast_runs{0};
    std::atomic<int> heavy_runs{0};
};

struct LptFastStartSys {
    using Reads = TypeList<HybPos>;
    LptWaveShared* shared = nullptr;
    void Execute(World&, ThreadPool&) {
        (void)shared->start_seq.fetch_add(1, std::memory_order_relaxed);
        shared->fast_runs.fetch_add(1, std::memory_order_relaxed);
    }
};

struct LptHeavyStartSys {
    using Reads = TypeList<HybPos>;
    LptWaveShared* shared = nullptr;
    int sleep_ms = 3;
    void Execute(World&, ThreadPool&) {
        const int seq = shared->start_seq.fetch_add(1, std::memory_order_relaxed);
        shared->heavy_seq.store(seq, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        shared->heavy_runs.fetch_add(1, std::memory_order_relaxed);
    }
};

struct LptGateSys {
    using Writes = TypeList<HybPos>;
    LptWaveShared* dep_shared = nullptr;
    void Execute(World& world) {
        dep_shared->start_seq.store(0, std::memory_order_relaxed);
        dep_shared->heavy_seq.store(-1, std::memory_order_relaxed);
        world.Query<HybPos>().ForEach([](HybPos& p) { p.x += 1.f; });
    }
};

struct LptFastDepSys {
    using Reads = TypeList<HybPos>;
    LptWaveShared* shared = nullptr;
    void Execute(World&) {
        (void)shared->start_seq.fetch_add(1, std::memory_order_relaxed);
        shared->fast_runs.fetch_add(1, std::memory_order_relaxed);
    }
};

struct LptHeavyDepSys {
    using Reads = TypeList<HybPos>;
    LptWaveShared* shared = nullptr;
    int sleep_ms = 3;
    void Execute(World&) {
        const int seq = shared->start_seq.fetch_add(1, std::memory_order_relaxed);
        shared->heavy_seq.store(seq, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        shared->heavy_runs.fetch_add(1, std::memory_order_relaxed);
    }
};

TEST(v10_lpt_load_balancing_orders_heavy_system_first) {
    World world;
    world.RegisterComponent<HybPos>();
    Entity e = world.Create();
    world.Add<HybPos>(e, 0.f, 0.f);

    // Part A: Start wave LPT (Heavy registered LAST at index 4 behind 4 fast systems).
    {
        LptWaveShared shared;
        Scheduler sched(2);
        for (int i = 0; i < 4; ++i) {
            sched.AddSystem(LptFastStartSys{&shared});
        }
        sched.AddSystem(LptHeavyStartSys{&shared, 3});

        // Warmup frame 0: seeds EMA durations (~3ms for Heavy vs ~us for Fast).
        shared.start_seq.store(0, std::memory_order_relaxed);
        sched.Run(world);
        CHECK_EQ(shared.fast_runs.load(), 4);
        CHECK_EQ(shared.heavy_runs.load(), 1);

        // Post-warmup frames: Heavy is submitted FIRST (ahead of all 4 fast systems).
        // With 2 worker threads, Heavy must start in the opening slot pair (seq <= 1).
        constexpr int kProbeFrames = 5;
        int early_starts = 0;
        for (int f = 0; f < kProbeFrames; ++f) {
            shared.start_seq.store(0, std::memory_order_relaxed);
            shared.heavy_seq.store(-1, std::memory_order_relaxed);
            sched.Run(world);
            const int seq = shared.heavy_seq.load();
            CHECK(seq >= 0);
            if (seq <= 1) {
                ++early_starts;
            }
        }
        // Heavy (registered 5th of 5) launches immediately at wave front after EMA warmup.
        CHECK(early_starts >= kProbeFrames - 1);
        CHECK_EQ(shared.fast_runs.load(), 4 * (1 + kProbeFrames));
        CHECK_EQ(shared.heavy_runs.load(), 1 + kProbeFrames);
    }

    // Part B: Unlocked dependent wave LPT (Gate unlocks 4 fast deps + 1 heavy dep registered last).
    {
        LptWaveShared dep_shared;
        Scheduler sched(2);
        sched.AddSystem(LptGateSys{&dep_shared});
        for (int i = 0; i < 4; ++i) {
            sched.AddSystem(LptFastDepSys{&dep_shared});
        }
        sched.AddSystem(LptHeavyDepSys{&dep_shared, 3});

        // Warmup frame.
        sched.Run(world);
        CHECK_EQ(dep_shared.fast_runs.load(), 4);
        CHECK_EQ(dep_shared.heavy_runs.load(), 1);

        constexpr int kProbeFrames = 5;
        int early_starts = 0;
        for (int f = 0; f < kProbeFrames; ++f) {
            sched.Run(world);
            const int seq = dep_shared.heavy_seq.load();
            CHECK(seq >= 0);
            if (seq <= 1) {
                ++early_starts;
            }
        }
        CHECK(early_starts >= kProbeFrames - 1);
        CHECK_EQ(dep_shared.fast_runs.load(), 4 * (1 + kProbeFrames));
        CHECK_EQ(dep_shared.heavy_runs.load(), 1 + kProbeFrames);
        // Deterministic state: LptGateSys ran 1 + kProbeFrames times.
        CHECK(std::fabs(world.Get<HybPos>(e).x - static_cast<float>(1 + kProbeFrames)) < 1e-4f);
    }
}

// ---------------------------------------------------------------------------
// Test 4: Scheduler::GetThreadPool() Accessor Across All Executor Modes
// ---------------------------------------------------------------------------

TEST(v10_scheduler_get_thread_pool_accessor) {
    World world;
    world.RegisterComponent<HybPos>();
    world.RegisterComponent<HybVel>();
    Entity e = world.Create();
    world.Add<HybPos>(e, 0.f, 0.f);
    world.Add<HybVel>(e, 1.f, 1.f);

    // 1) Owned parallel pool: null before lazy creation, non-null after parallel Run().
    {
        Scheduler sched(4);
        const Scheduler& csched = sched;
        CHECK(sched.GetThreadPool() == nullptr);
        CHECK(csched.GetThreadPool() == nullptr);

        sched.AddSystem(ClassicOnlySys{})
             .AddSystem(PoolOnlySys{});
        sched.Run(world);

        CHECK(sched.GetThreadPool() != nullptr);
        CHECK(csched.GetThreadPool() == sched.GetThreadPool());
        CHECK_EQ(sched.GetThreadPool()->ThreadCount(), std::size_t{4});

        // Switching to custom executor resets owned pool -> nullptr.
        InlineCountingExecutor exec;
        sched.SetExecutor(exec);
        CHECK(sched.GetThreadPool() == nullptr);
        sched.Run(world);
        CHECK(sched.GetThreadPool() == nullptr);
        CHECK(exec.dispatches.load() > 0);
    }

    // 2) External ThreadPool: immediately returns &external_pool.
    {
        ThreadPool external_pool(3);
        Scheduler sched(external_pool);
        CHECK(sched.GetThreadPool() == &external_pool);
        CHECK_EQ(sched.GetThreadPool()->ThreadCount(), std::size_t{3});

        // Switching back to single-threaded owned resets external_pool_ -> nullptr.
        sched.SetThreadCount(1);
        CHECK(sched.GetThreadPool() == nullptr);
    }

    // 3) Custom ITaskExecutor constructor -> nullptr (including pool-only fallback execution).
    {
        InlineCountingExecutor exec;
        Scheduler sched(exec);
        CHECK(sched.GetThreadPool() == nullptr);
        sched.AddSystem(PoolOnlySys{});
        sched.Run(world);
        CHECK(sched.GetThreadPool() == nullptr);
        CHECK_EQ(exec.dispatches.load(), std::size_t{1});
    }

    // 4) Single-threaded Scheduler(1) -> always nullptr even after Run().
    {
        Scheduler sched(1);
        sched.AddSystem(ClassicOnlySys{})
             .AddSystem(PoolOnlySys{});
        CHECK(sched.GetThreadPool() == nullptr);
        sched.Run(world);
        CHECK(sched.GetThreadPool() == nullptr);
    }
}

// ---------------------------------------------------------------------------
// Test 5: 100-Frame Parallel Run() Stress & Exception Recovery (RunState Reuse)
// ---------------------------------------------------------------------------

struct StressSourceSys {
    using Writes = TypeList<HybAccel>;
    std::atomic<int>* count = nullptr;
    bool* should_throw = nullptr;
    void Execute(World& world, ThreadPool& pool) {
        if (should_throw && *should_throw) {
            throw std::runtime_error("intentional_stress_error");
        }
        world.Query<HybAccel>().ForEachParallel(pool, [](HybAccel& a) { a.ax += 1.f; });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct StressBranchASys {
    using Reads = TypeList<HybAccel>;
    using Writes = TypeList<HybPos>;
    std::atomic<int>* count = nullptr;
    void Execute(World& world, ThreadPool& pool) {
        world.Query<HybPos, const HybAccel>().ForEachParallel(
            pool, [](HybPos& p, const HybAccel& a) { p.x = a.ax; });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct StressBranchBSys {
    using Reads = TypeList<HybAccel>;
    using Writes = TypeList<HybVel>;
    std::atomic<int>* count = nullptr;
    void Execute(World& world, ThreadPool& pool) {
        world.Query<HybVel, const HybAccel>().ForEachParallel(
            pool, [](HybVel& v, const HybAccel& a) { v.vx = a.ax * 2.f; });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct StressSinkSys {
    using Reads = TypeList<HybPos, HybVel>;
    using Writes = TypeList<HybScore>;
    std::atomic<int>* count = nullptr;
    void Execute(World& world, ThreadPool& pool) {
        world.Query<HybScore, const HybPos, const HybVel>().ForEachParallel(
            pool, [](HybScore& s, const HybPos& p, const HybVel& v) {
                s.value += static_cast<std::int64_t>(p.x + v.vx);
            });
        count->fetch_add(1, std::memory_order_relaxed);
    }
};

TEST(v10_parallel_run_state_reuse_100_frames_and_exception_recovery) {
    World world;
    world.RegisterComponent<HybPos>();
    world.RegisterComponent<HybVel>();
    world.RegisterComponent<HybAccel>();
    world.RegisterComponent<HybScore>();

    constexpr std::size_t kEntities = 512;
    for (std::size_t i = 0; i < kEntities; ++i) {
        Entity e = world.Create();
        world.Add<HybPos>(e, 0.f, 0.f);
        world.Add<HybVel>(e, 0.f, 0.f);
        world.Add<HybAccel>(e, 0.f, 0.f);
        world.Add<HybScore>(e, 0);
    }

    std::atomic<int> source_runs{0};
    std::atomic<int> branch_a_runs{0};
    std::atomic<int> branch_b_runs{0};
    std::atomic<int> sink_runs{0};
    bool should_throw = false;

    Scheduler sched(4);
    sched.AddSystem(StressSourceSys{&source_runs, &should_throw})
         .AddSystem(StressBranchASys{&branch_a_runs})
         .AddSystem(StressBranchBSys{&branch_b_runs})
         .AddSystem(StressSinkSys{&sink_runs});

    constexpr int kTotalFrames = 100;
    int caught_errors = 0;
    int ok_frames = 0;

    for (int f = 0; f < kTotalFrames; ++f) {
        should_throw = (f == 25 || f == 75);
        if (should_throw) {
            CHECK_THROWS_AS(sched.Run(world), std::runtime_error);
            ++caught_errors;
        } else {
            sched.Run(world);
            ++ok_frames;
        }
    }

    CHECK_EQ(caught_errors, 2);
    CHECK_EQ(ok_frames, 98);
    // Downstream systems were skipped on the 2 failing frames and ran on all 98 healthy frames.
    CHECK_EQ(source_runs.load(), 98);
    CHECK_EQ(branch_a_runs.load(), 98);
    CHECK_EQ(branch_b_runs.load(), 98);
    CHECK_EQ(sink_runs.load(), 98);

    // On healthy frame k (1..98): a.ax = k, p.x = k, v.vx = 2k, s.value += 3k.
    // sum(3k, k=1..98) = 3 * 98 * 99 / 2 = 14553.
    constexpr std::int64_t kExpectedScore = 3LL * 98LL * 99LL / 2LL;
    std::size_t verified = 0;
    world.Query<HybAccel, HybPos, HybVel, HybScore>().ForEach(
        [&](const HybAccel& a, const HybPos& p, const HybVel& v, const HybScore& s) {
            CHECK(std::fabs(a.ax - 98.f) < 1e-4f);
            CHECK(std::fabs(p.x - 98.f) < 1e-4f);
            CHECK(std::fabs(v.vx - 196.f) < 1e-4f);
            CHECK_EQ(s.value, kExpectedScore);
            ++verified;
        });
    CHECK_EQ(verified, kEntities);
}

// ---------------------------------------------------------------------------
// Test 6: ReactiveHybridSys Single-Threaded / Scheduler(1) / Concept Validation
// ---------------------------------------------------------------------------

TEST(v10_reactive_hybrid_single_threaded_and_concept_validation) {
    // Compile-time & constexpr validation of SystemType / ValidateSystemType for pool-only systems.
    ekit::ValidateSystemType<PoolOnlySys>();
    ekit::ValidateSystemType<HybridIntegrateSystem>();
    ekit::ValidateSystemType<DualOverloadSys>();
    ekit::ValidateSystemType<ekit::ReactiveSystemAdapter<ReactiveHybridSys>>();
    static_assert(ekit::SystemType<HybridIntegrateSystem>);

    // 1) RunSingleThreaded must flush OnAdded AND invoke Execute(World&, ThreadPool&).
    {
        World world;
        world.RegisterComponent<HybScore>();

        std::atomic<int> added_count{0};
        std::atomic<int> pool_exec_count{0};
        std::atomic<std::size_t> seen_threads{0};

        Scheduler sched(4);
        sched.AddReactiveSystem(
            world, ReactiveHybridSys{&added_count, &pool_exec_count, &seen_threads});

        Entity e1 = world.Create();
        world.Add<HybScore>(e1, 10);
        Entity e2 = world.Create();
        world.Add<HybScore>(e2, 20);

        sched.RunSingleThreaded(world);
        CHECK_EQ(added_count.load(), 2);
        CHECK_EQ(pool_exec_count.load(), 1);
        CHECK_EQ(seen_threads.load(), std::size_t{1});
        CHECK_EQ(world.Get<HybScore>(e1).value, std::int64_t{15});
        CHECK_EQ(world.Get<HybScore>(e2).value, std::int64_t{25});
    }

    // 2) Scheduler(1).Run(world) must flush OnAdded AND invoke Execute(World&, ThreadPool&).
    {
        World world;
        world.RegisterComponent<HybScore>();

        std::atomic<int> added_count{0};
        std::atomic<int> pool_exec_count{0};
        std::atomic<std::size_t> seen_threads{0};

        Scheduler sched(1);
        sched.AddReactiveSystem(
            world, ReactiveHybridSys{&added_count, &pool_exec_count, &seen_threads});

        Entity e = world.Create();
        world.Add<HybScore>(e, 7);

        sched.Run(world);
        CHECK_EQ(added_count.load(), 1);
        CHECK_EQ(pool_exec_count.load(), 1);
        CHECK_EQ(seen_threads.load(), std::size_t{1});
        CHECK_EQ(world.Get<HybScore>(e).value, std::int64_t{12});
    }

    // 3) Custom ITaskExecutor must also flush OnAdded AND invoke Execute(World&, ThreadPool&).
    {
        World world;
        world.RegisterComponent<HybScore>();

        std::atomic<int> added_count{0};
        std::atomic<int> pool_exec_count{0};
        std::atomic<std::size_t> seen_threads{0};

        InlineCountingExecutor exec;
        Scheduler sched(exec);
        sched.AddReactiveSystem(
            world, ReactiveHybridSys{&added_count, &pool_exec_count, &seen_threads});

        Entity e = world.Create();
        world.Add<HybScore>(e, 3);

        sched.Run(world);
        CHECK_EQ(exec.dispatches.load(), std::size_t{1});
        CHECK_EQ(added_count.load(), 1);
        CHECK_EQ(pool_exec_count.load(), 1);
        CHECK_EQ(seen_threads.load(), std::size_t{1});
        CHECK_EQ(world.Get<HybScore>(e).value, std::int64_t{8});
    }
}

} // namespace v10_hybrid_test
