#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using ekit::CommandBuffer;
using ekit::DeferredEntity;
using ekit::EkitException;
using ekit::Entity;
using ekit::ScheduleOrder;
using ekit::Scheduler;
using ekit::ScopedEventSubscription;
using ekit::ThreadPool;
using ekit::TypeList;
using ekit::World;

struct V2Pos {
    float x = 1.5f;
    float y = 2.5f;
    EKIT_COMPONENT(V2Pos);
};

struct V2Vel {
    float vx = 0.5f;
    float vy = -0.5f;
    EKIT_COMPONENT(V2Vel);
};

struct V2Health {
    int hp = 100;
    EKIT_COMPONENT(V2Health);
};

struct V2TagA {
    std::uint8_t v = 1;
    EKIT_COMPONENT(V2TagA);
};

struct V2TagB {
    std::uint8_t v = 2;
    EKIT_COMPONENT(V2TagB);
};

struct V2SparseLabel {
    std::string text = "default";
    EKIT_COMPONENT(V2SparseLabel);
};

struct V2SparseFlag {
    int value = 7;
    EKIT_COMPONENT(V2SparseFlag);
};

struct alignas(64) V2OverAligned {
    std::uint64_t a = 11;
    std::uint64_t b = 22;
    EKIT_COMPONENT(V2OverAligned);
};

struct V2Immovable {
    EKIT_STABLE_SPARSE_COMPONENT(V2Immovable);
    int id;
    explicit V2Immovable(int v) : id(v) {}
    V2Immovable(const V2Immovable&) = delete;
    V2Immovable& operator=(const V2Immovable&) = delete;
};

struct V2ThrowingSparse {
    int value = 0;
    explicit V2ThrowingSparse(int v) : value(v) {
        if (v < 0) throw 99;
    }
    EKIT_COMPONENT(V2ThrowingSparse);
};

struct V2Event {
    int value = 0;
};

// ---------------------------------------------------------------------------
// Entity bulk operations
// ---------------------------------------------------------------------------

TEST(v02_entity_create_many_and_destroy_many) {
    World world;
    world.RegisterComponent<V2Pos>();

    auto batch1 = world.CreateMany(100);
    CHECK_EQ(batch1.size(), 100u);
    CHECK_EQ(world.GetAliveEntityCount(), 100u);
    for (Entity e : batch1) {
        CHECK(world.IsAlive(e));
        world.Add<V2Pos>(e, 3.f, 4.f);
    }

    // DestroyMany with duplicates and null handles must be safe.
    std::vector<Entity> to_destroy;
    to_destroy.push_back(Entity::Null);
    for (std::size_t i = 0; i < 50; ++i) {
        to_destroy.push_back(batch1[i]);
        to_destroy.push_back(batch1[i]); // duplicate
    }
    world.DestroyMany(to_destroy);
    CHECK_EQ(world.GetAliveEntityCount(), 50u);
    CHECK_EQ(world.Count<V2Pos>(), 50u);

    // Caller-provided buffer reuses freed slots first, then allocates fresh slots.
    std::vector<Entity> batch2(80);
    world.CreateMany(batch2);
    CHECK_EQ(world.GetAliveEntityCount(), 130u);
    for (Entity e : batch2) {
        CHECK(world.IsAlive(e));
    }
    // At least the first 50 came from free_list_ with bumped generation (>= 2).
    for (std::size_t i = 0; i < 50; ++i) {
        CHECK(batch2[i].GetGeneration() == 2);
    }
    for (std::size_t i = 50; i < 80; ++i) {
        CHECK(batch2[i].GetGeneration() == 1);
    }
}

TEST(v02_create_with_and_create_many_with) {
    World world;
    world.RegisterComponents<V2Pos, V2Vel, V2Health>();
    world.RegisterSparseComponents<V2SparseLabel, V2ThrowingSparse>();

    int pos_constructs = 0;
    int label_constructs = 0;
    world.OnConstruct<V2Pos>([&](Entity) { ++pos_constructs; });
    world.OnConstruct<V2SparseLabel>([&](Entity) { ++label_constructs; });

    Entity hero = world.CreateWith(V2Pos{10.f, 20.f}, V2Vel{1.f, 2.f}, V2SparseLabel{"hero"});
    CHECK(world.IsAlive(hero));
    CHECK(world.Get<V2Pos>(hero).x == 10.f);
    CHECK(world.Get<V2Vel>(hero).vy == 2.f);
    CHECK(world.Get<V2SparseLabel>(hero).text == "hero");
    CHECK_EQ(pos_constructs, 1);
    CHECK_EQ(label_constructs, 1);

    // Throwing sparse constructor rolls back entity creation cleanly.
    const std::size_t alive_before = world.GetAliveEntityCount();
    const std::size_t pos_before = world.Count<V2Pos>();
    CHECK_THROWS_AS(world.CreateWith(V2Pos{1.f, 1.f}, V2ThrowingSparse{-1}), int);
    CHECK_EQ(world.GetAliveEntityCount(), alive_before);
    CHECK_EQ(world.Count<V2Pos>(), pos_before);

    // CreateManyWith default-initializes non-zero defaults and runs initializer.
    auto mob = world.CreateManyWith<V2Pos, V2Health, V2SparseLabel>(
        25, [](Entity e, V2Pos& p, V2Health& h, V2SparseLabel& l) {
            CHECK(p.x == 1.5f);
            CHECK(h.hp == 100);
            CHECK(l.text == "default");
            p.x = static_cast<float>(e.GetIndex());
            h.hp = 50;
            l.text = "mob";
        });
    CHECK_EQ(mob.size(), 25u);
    CHECK_EQ((world.Count<V2Pos, V2Health>()), 25u);
    CHECK_EQ(world.Count<V2SparseLabel>(), 26u);
    CHECK_EQ(pos_constructs, 26);
    CHECK_EQ(label_constructs, 26);
    CHECK_EQ(world.Get<V2Health>(mob[0]).hp, 50);
    CHECK(world.Get<V2SparseLabel>(mob[0]).text == "mob");

    // Default-only overload (no initializer).
    auto defaults = world.CreateManyWith<V2Health>(5);
    CHECK_EQ(defaults.size(), 5u);
    for (Entity e : defaults) {
        CHECK_EQ(world.Get<V2Health>(e).hp, 100);
    }
}

// ---------------------------------------------------------------------------
// Storage: AddRange, RemoveRange, Sparse ClearComponent, TrimExcess, Stats
// ---------------------------------------------------------------------------

TEST(v02_add_range_and_remove_range) {
    World world;
    world.RegisterComponents<V2Pos, V2Vel, V2Health>();
    world.RegisterSparseComponents<V2SparseLabel, V2ThrowingSparse>();

    int destroys = 0;
    world.OnDestroy<V2Pos>([&](World& w, Entity e) {
        // Every sibling component must still be readable during OnDestroy.
        CHECK(w.Has<V2Vel>(e));
        CHECK(w.Has<V2SparseLabel>(e));
        ++destroys;
    });
    world.OnDestroy<V2SparseLabel>([&](World& w, Entity e) {
        CHECK(w.Has<V2Pos>(e));
        ++destroys;
    });

    Entity e = world.Create();
    auto [p, v, l] = world.AddRange(e, V2Pos{5.f, 6.f}, V2Vel{7.f, 8.f}, V2SparseLabel{"unit"});
    CHECK(p.x == 5.f && v.vx == 7.f && l.text == "unit");

    // Duplicate component throws without mutating entity.
    CHECK_THROWS_AS(world.AddRange(e, V2Health{80}, V2Pos{0.f, 0.f}), EkitException);
    CHECK(!world.Has<V2Health>(e));

    // Throwing sparse component rolls back without partial addition.
    CHECK_THROWS_AS(world.AddRange(e, V2Health{90}, V2ThrowingSparse{-5}), int);
    CHECK(!world.Has<V2Health>(e));
    CHECK(!world.Has<V2ThrowingSparse>(e));

    // RemoveRange handles mix of present & absent components cleanly.
    const std::size_t removed = world.RemoveRange<V2Pos, V2Health, V2SparseLabel>(e);
    CHECK_EQ(removed, 2u);
    CHECK(!world.Has<V2Pos>(e));
    CHECK(!world.Has<V2SparseLabel>(e));
    CHECK(world.Has<V2Vel>(e));
    CHECK(world.Get<V2Vel>(e).vx == 7.f);
    CHECK_EQ(destroys, 2);
}

TEST(v02_sparse_clear_low_and_high_coverage_and_trim_excess) {
    World world;
    world.RegisterComponent<V2Pos>();
    world.RegisterSparseComponents<V2SparseFlag, V2Immovable>();

    auto entities = world.CreateMany(2000);
    // Low coverage (1% = 20 entities)
    for (std::size_t i = 0; i < entities.size(); i += 100) {
        world.Add<V2SparseFlag>(entities[i], static_cast<int>(i));
    }
    CHECK_EQ(world.Count<V2SparseFlag>(), 20u);
    world.ClearComponent<V2SparseFlag>();
    CHECK_EQ(world.Count<V2SparseFlag>(), 0u);
    for (Entity e : entities) {
        CHECK(!world.Has<V2SparseFlag>(e));
    }

    // High coverage (75% = 1500 entities)
    for (std::size_t i = 0; i < 1500; ++i) {
        world.Add<V2SparseFlag>(entities[i], static_cast<int>(i));
    }
    CHECK_EQ(world.Count<V2SparseFlag>(), 1500u);
    world.ClearComponent<V2SparseFlag>();
    CHECK_EQ(world.Count<V2SparseFlag>(), 0u);
    for (Entity e : entities) {
        CHECK(!world.Has<V2SparseFlag>(e));
    }

    // TrimExcess releases unused capacity while keeping live StableSparse addresses stable.
    auto& body = world.Add<V2Immovable>(entities[0], 42);
    const V2Immovable* addr = &body;
    world.Add<V2Pos>(entities[0], 1.f, 2.f);
    world.TrimExcess<V2SparseFlag>();
    auto stats_sparse = world.GetStorageStatistics<V2SparseFlag>();
    CHECK(stats_sparse.kind == ekit::StorageKind::Sparse);
    CHECK_EQ(stats_sparse.count, 0u);
    CHECK_EQ(stats_sparse.capacity, 0u);

    world.TrimExcess();
    CHECK(&world.Get<V2Immovable>(entities[0]) == addr);
    CHECK_EQ(world.Get<V2Immovable>(entities[0]).id, 42);
    auto stats_dense = world.GetStorageStatistics<V2Pos>();
    CHECK(stats_dense.kind == ekit::StorageKind::Dense);
    CHECK_EQ(stats_dense.count, 1u);
}

// ---------------------------------------------------------------------------
// Query upgrades: fast Count, Any/Empty/FirstOrNull, CopyEntitiesTo,
// WithAny, Skip/Take, Compile, Sum/Min/Max/Reduce
// ---------------------------------------------------------------------------

TEST(v02_query_any_empty_first_copy_and_const_component) {
    World world;
    world.RegisterComponents<V2Pos, V2Vel>();
    world.RegisterSparseComponent<V2SparseFlag>();

    CHECK(world.Query<V2Pos>().Empty());
    CHECK(!world.Any<V2Pos>());
    CHECK(world.Query<V2Pos>().FirstOrNull() == Entity::Null);
    CHECK(world.Query<V2SparseFlag>().Empty());
    CHECK(world.Query<V2SparseFlag>().FirstOrNull() == Entity::Null);

    auto entities = world.CreateManyWith<V2Pos, V2Vel>(
        10, [](Entity, V2Pos& p, V2Vel& v) { p.x = 1.f; v.vx = 2.f; });
    world.Add<V2SparseFlag>(entities[3], 30);
    world.Add<V2SparseFlag>(entities[7], 70);

    CHECK((world.Any<V2Pos, V2Vel>()));
    CHECK((!world.Query<V2Pos, V2Vel>().Empty()));
    CHECK((world.Query<V2Pos, V2Vel>().FirstOrNull() == entities[0]));
    CHECK(world.Query<V2SparseFlag>().FirstOrNull() == entities[3]);
    CHECK_EQ(world.Query<V2SparseFlag>().Count(), 2u);

    // Predicate short-circuit on Any() and FirstOrNull().
    int pred_calls = 0;
    bool hit = world.Query<V2Pos>()
        .Where([&](const V2Pos&) {
            ++pred_calls;
            return true;
        })
        .Any();
    CHECK(hit);
    CHECK_EQ(pred_calls, 1);

    // const component qualification on mutable World.
    float total_vx = 0.f;
    world.Query<V2Pos, const V2Vel>().ForEach([&](V2Pos& p, const V2Vel& v) {
        static_assert(std::is_same_v<decltype(p), V2Pos&>);
        static_assert(std::is_same_v<decltype(v), const V2Vel&>);
        p.x += v.vx;
        total_vx += v.vx;
    });
    CHECK(total_vx == 20.f);

    // CopyEntitiesTo reuses caller buffer capacity.
    std::vector<Entity> buf;
    buf.reserve(64);
    const Entity* data_ptr = buf.data();
    world.Query<V2Pos, V2Vel>().CopyEntitiesTo(buf);
    CHECK_EQ(buf.size(), 10u);
    CHECK(buf.data() == data_ptr); // no reallocation
    world.Query<V2SparseFlag>().CopyEntitiesTo(buf);
    CHECK_EQ(buf.size(), 2u);
    CHECK(buf[0] == entities[3] && buf[1] == entities[7]);
}

TEST(v02_query_with_any_dense_sparse_and_chained) {
    World world;
    world.RegisterComponents<V2Pos, V2TagA, V2TagB>();
    world.RegisterSparseComponents<V2SparseFlag, V2SparseLabel>();

    auto e0 = world.CreateWith(V2Pos{0.f, 0.f});                                  // none
    auto e1 = world.CreateWith(V2Pos{1.f, 0.f}, V2TagA{});                        // TagA
    auto e2 = world.CreateWith(V2Pos{2.f, 0.f}, V2TagB{});                        // TagB
    auto e3 = world.CreateWith(V2Pos{3.f, 0.f}, V2TagA{}, V2SparseFlag{1});       // TagA + Flag
    auto e4 = world.CreateWith(V2Pos{4.f, 0.f}, V2SparseLabel{"hi"});             // Label
    (void)e0;

    // Pure dense WithAny
    CHECK_EQ((world.Query<V2Pos>().WithAny<V2TagA, V2TagB>().Count()), 3u);
    auto dense_any_ents = world.Query<V2Pos>().WithAny<V2TagA, V2TagB>().ToEntities();
    CHECK_EQ(dense_any_ents.size(), 3u);

    // Pure dense WithAny supports ForEachBatch!
    std::size_t batch_total = 0;
    world.Query<V2Pos>().WithAny<V2TagA, V2TagB>().ForEachBatch(
        [&](V2Pos*, std::size_t n) { batch_total += n; });
    CHECK_EQ(batch_total, 3u);

    // Mixed dense + sparse WithAny
    CHECK_EQ((world.Query<V2Pos>().WithAny<V2TagB, V2SparseLabel>().Count()), 2u);
    auto mixed = world.Query<V2Pos>().WithAny<V2TagB, V2SparseLabel>().ToEntities();
    CHECK(std::find(mixed.begin(), mixed.end(), e2) != mixed.end());
    CHECK(std::find(mixed.begin(), mixed.end(), e4) != mixed.end());

    // Chained WithAny: (TagA || TagB) && (SparseFlag || SparseLabel) -> only e3
    auto chained = world.Query<V2Pos>()
        .WithAny<V2TagA, V2TagB>()
        .WithAny<V2SparseFlag, V2SparseLabel>()
        .ToEntities();
    CHECK_EQ(chained.size(), 1u);
    CHECK(chained[0] == e3);

    // ForEachBatch rejects sparse WithAny cleanly.
    CHECK_THROWS_AS(
        (world.Query<V2Pos>().WithAny<V2TagA, V2SparseFlag>().ForEachBatch(
            [](V2Pos*, std::size_t) {})),
        EkitException);
    (void)e1;
}

TEST(v02_query_skip_take_compile_and_aggregations) {
    World world;
    world.RegisterComponents<V2Health, V2TagA>();
    world.RegisterSparseComponent<V2SparseFlag>();

    for (int i = 1; i <= 10; ++i) {
        auto e = world.CreateWith(V2Health{i * 10});
        if (i % 2 == 0) world.Add<V2SparseFlag>(e, i);
    }

    // Compiled query + automatic refresh on new archetype.
    auto compiled = world.Query<V2Health>().Compile();
    CHECK_EQ(compiled.Count(), 10u);
    auto extra = world.CreateWith(V2Health{110}, V2TagA{});
    CHECK_EQ(compiled.Count(), 11u);
    world.Destroy(extra);

    // Skip & Take
    CHECK_EQ(world.Query<V2Health>().Skip(3).Take(4).Count(), 4u);
    CHECK_EQ(world.Query<V2Health>().Take(6).Skip(4).Count(), 2u);
    CHECK_EQ(world.Query<V2Health>().Skip(20).Count(), 0u);
    CHECK(world.Query<V2Health>().Take(0).Empty());
    CHECK(world.Query<V2Health>().Take(0).FirstOrNull() == Entity::Null);
    CHECK_EQ(world.Query<V2Health>().Skip(2).Take(3).ToEntities().size(), 3u);

    // Parallel / Batch reject Skip/Take
    ThreadPool pool(2);
    CHECK_THROWS_AS(world.Query<V2Health>().Take(2).ForEachParallel(pool, [](V2Health&) {}), EkitException);
    CHECK_THROWS_AS(world.Query<V2Health>().Skip(1).ForEachBatch([](V2Health*, std::size_t) {}), EkitException);

    // Aggregations: Sum, Min, Max, Reduce
    const int sum_hp = world.Query<V2Health>().Sum([](const V2Health& h) { return h.hp; });
    CHECK_EQ(sum_hp, 550);
    auto min_hp = world.Query<V2Health>().Min([](const V2Health& h) { return h.hp; });
    auto max_hp = world.Query<V2Health>().Max([](const V2Health& h) { return h.hp; });
    CHECK(min_hp.has_value() && *min_hp == 10);
    CHECK(max_hp.has_value() && *max_hp == 100);

    const int reduced = world.Query<V2Health>()
        .Where([](const V2Health& h) { return h.hp <= 30; })
        .Reduce(1000, [](int acc, const V2Health& h) { return acc + h.hp; });
    CHECK_EQ(reduced, 1060);

    // Empty aggregations return 0 / nullopt / init.
    auto empty_q = world.Query<V2Health>().Where([](const V2Health& h) { return h.hp > 999; });
    CHECK_EQ(empty_q.Sum([](const V2Health& h) { return h.hp; }), 0);
    CHECK(!empty_q.Min([](const V2Health& h) { return h.hp; }).has_value());
    CHECK(!empty_q.Max([](const V2Health& h) { return h.hp; }).has_value());
    CHECK_EQ(empty_q.Reduce(77, [](int acc, const V2Health& h) { return acc + h.hp; }), 77);
}

// ---------------------------------------------------------------------------
// EventBus: SubscribeScoped and re-entrant zero-alloc unsubscribe
// ---------------------------------------------------------------------------

TEST(v02_scoped_event_subscription_and_reentrant_unsubscribe) {
    World world;
    int count = 0;

    {
        auto scoped = world.SubscribeScoped<V2Event>([&](const V2Event& ev) { count += ev.value; });
        CHECK(scoped.IsValid());
        world.Emit<V2Event>(5);
        CHECK_EQ(count, 5);

        ScopedEventSubscription moved = std::move(scoped);
        CHECK(!scoped.IsValid());
        CHECK(moved.IsValid());
        world.Emit<V2Event>(7);
        CHECK_EQ(count, 12);
    }
    world.Emit<V2Event>(100);
    CHECK_EQ(count, 12);

    // Re-entrant self-unsubscribe and nested Emit.
    int nested_hits = 0;
    ekit::EventSubscription self_sub;
    self_sub = world.Subscribe<V2Event>([&](const V2Event& ev) {
        ++nested_hits;
        self_sub.Unsubscribe();
        if (ev.value == 1) {
            world.Emit<V2Event>(2); // must not invoke self_sub again
        }
    });
    world.Emit<V2Event>(1);
    CHECK_EQ(nested_hits, 1);
    CHECK(!self_sub.IsValid());

    // Subsequent subscribe reuses recycled slot cleanly.
    auto reused = world.SubscribeScoped<V2Event>([&](const V2Event& ev) { nested_hits += ev.value; });
    world.Emit<V2Event>(10);
    CHECK_EQ(nested_hits, 11);
}

// ---------------------------------------------------------------------------
// Scheduler: Pearce-Kelly dynamic topological order & cached serial order
// ---------------------------------------------------------------------------

struct V2OrderRecorder {
    using Reads = TypeList<V2Pos>;
    using Writes = TypeList<V2Pos>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2ProduceVelFromPos {
    using Reads = TypeList<V2Pos>;
    using Writes = TypeList<V2Vel>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2ProduceHealthFromVel {
    using Reads = TypeList<V2Vel>;
    using Writes = TypeList<V2Health>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2WritePosOnly {
    using Writes = TypeList<V2Pos>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2ReadVelWritePos {
    using Reads = TypeList<V2Vel>;
    using Writes = TypeList<V2Pos>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2WriteVelOnly {
    using Writes = TypeList<V2Vel>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

struct V2WriteVelAndPos {
    using Writes = TypeList<V2Vel, V2Pos>;
    std::vector<int>* log;
    int id;
    void Execute(World&) { log->push_back(id); }
};

TEST(v02_scheduler_dynamic_topo_and_cached_serial_order) {
    World world;
    world.RegisterComponents<V2Pos, V2Vel, V2Health>();

    // Case A: Backward non-cycling soft edge (Pearce-Kelly dynamic reorder).
    // System 0 reads Vel, writes Pos (registered first)
    // System 1 writes Vel -> hard edge 1 -> 0
    // System 2 writes Pos -> soft edge 0 -> 2 (backward relative to initial Kahn rank, acyclic)
    std::vector<int> log;
    Scheduler sched_a(1, ScheduleOrder::Dependency);
    sched_a.AddSystem(V2ReadVelWritePos{&log, 0})
           .AddSystem(V2WriteVelOnly{&log, 1})
           .AddSystem(V2WritePosOnly{&log, 2});

    // Run twice to verify cached serial_order produces identical sequence.
    sched_a.RunSingleThreaded(world);
    std::vector<int> first_run = log;
    CHECK_EQ(first_run.size(), 3u);
    CHECK_EQ(first_run[0], 1);
    CHECK_EQ(first_run[1], 0);
    CHECK_EQ(first_run[2], 2);

    log.clear();
    sched_a.RunSingleThreaded(world);
    CHECK(log == first_run);

    // Case B: Soft writer-writer edge that contradicts a hard edge must be dropped cleanly.
    // System 0 reads Vel, writes Pos (registered before 1)
    // System 1 writes Vel & Pos -> hard edge 1 -> 0, so soft edge 0 -> 1 must be dropped.
    log.clear();
    Scheduler sched_b(1, ScheduleOrder::Dependency);
    sched_b.AddSystem(V2ReadVelWritePos{&log, 0})
           .AddSystem(V2WriteVelAndPos{&log, 1});
    sched_b.RunSingleThreaded(world);
    CHECK_EQ(log.size(), 2u);
    CHECK_EQ(log[0], 1);
    CHECK_EQ(log[1], 0);

    // Case C: 60 shared writers must execute strictly in registration order.
    log.clear();
    Scheduler many(1, ScheduleOrder::Dependency);
    for (int i = 0; i < 60; ++i) {
        many.AddSystem(V2OrderRecorder{&log, i});
    }
    many.RunSingleThreaded(world);
    CHECK_EQ(log.size(), 60u);
    for (int i = 0; i < 60; ++i) {
        CHECK_EQ(log[static_cast<std::size_t>(i)], i);
    }
}

// ---------------------------------------------------------------------------
// CommandBuffer: serial, deferred, immovable, over-aligned, error semantics,
// parallel recording
// ---------------------------------------------------------------------------

TEST(v02_command_buffer_serial_and_deferred_entities) {
    World world;
    world.RegisterComponents<V2Pos, V2Vel, V2Health, V2OverAligned>();
    world.RegisterSparseComponents<V2SparseLabel, V2Immovable>();

    int constructed = 0, updated = 0, destroyed = 0;
    world.OnConstruct<V2Health>([&](Entity) { ++constructed; });
    world.OnUpdate<V2Health>([&](Entity) { ++updated; });
    world.OnDestroy<V2Health>([&](Entity) { ++destroyed; });

    CommandBuffer commands(world);
    CHECK(commands.Empty());

    DeferredEntity d1 = commands.Create("player");
    commands.Add<V2Pos>(d1, 3.f, 4.f);
    commands.Set<V2Health>(d1, 80); // Set on absent creates it
    commands.Patch<V2Health>(d1, [](V2Health& h) { h.hp += 20; });
    commands.Add<V2OverAligned>(d1, std::uint64_t{101}, std::uint64_t{202});
    commands.Add<V2Immovable>(d1, 777);
    commands.Add<V2SparseLabel>(d1, std::string("alpha"));

    DeferredEntity d2 = commands.Create();
    commands.Add<V2Health>(d2, 10);
    commands.Destroy(d2);
    commands.Destroy(d2); // duplicate destroy ignored safely
    commands.Set<V2Health>(d2, 999); // command on destroyed deferred entity skipped safely

    CHECK_EQ(commands.Size(), 12u);
    CHECK(commands.Resolve(d1) == Entity::Null);
    CHECK_EQ(world.GetAliveEntityCount(), 0u);

    commands.Playback();
    CHECK(commands.Empty());

    Entity real1 = commands.Resolve(d1);
    Entity real2 = commands.Resolve(d2);
    CHECK(world.IsAlive(real1));
    CHECK(!world.IsAlive(real2));
    CHECK(world.Find("player") == real1);
    CHECK(world.Get<V2Pos>(real1).x == 3.f);
    CHECK_EQ(world.Get<V2Health>(real1).hp, 100);
    CHECK_EQ(world.Get<V2OverAligned>(real1).a, 101u);
    CHECK(reinterpret_cast<std::uintptr_t>(&world.Get<V2OverAligned>(real1)) % 64 == 0);
    CHECK_EQ(world.Get<V2Immovable>(real1).id, 777);
    CHECK(world.Get<V2SparseLabel>(real1).text == "alpha");
    CHECK_EQ(constructed, 2);
    CHECK_EQ(updated, 1);
    CHECK_EQ(destroyed, 1);

    // Clear invalidates old DeferredEntity handles.
    commands.Clear();
    CHECK(commands.Resolve(d1) == Entity::Null);
}

TEST(v02_command_buffer_error_and_reentrancy_semantics) {
    World world;
    World other;
    world.RegisterComponents<V2Pos, V2Health>();
    other.RegisterComponents<V2Pos, V2Health>();

    Entity e = world.CreateWith(V2Health{50});

    CommandBuffer commands(world);
    // Reject cross-world playback.
    commands.Set<V2Health>(e, 60);
    CHECK_THROWS_AS(commands.Playback(other), EkitException);
    CHECK_EQ(commands.Size(), 1u); // untouched

    // Reject Playback during query iteration.
    world.Query<V2Health>().ForEach([&](Entity, V2Health&) {
        CHECK_THROWS_AS(commands.Playback(), EkitException);
    });
    CHECK_EQ(commands.Size(), 1u);
    commands.Playback();
    CHECK_EQ(world.Get<V2Health>(e).hp, 60);

    // Reject re-entrant Playback inside lifecycle signal.
    bool saw_reentrant_error = false;
    auto sub = world.OnUpdate<V2Health>([&](Entity) {
        try {
            commands.Playback();
        } catch (const EkitException&) {
            saw_reentrant_error = true;
        }
    });
    commands.Set<V2Health>(e, 70);
    commands.Playback();
    CHECK(saw_reentrant_error);
    sub.Unsubscribe();

    // Exception during Playback stops execution and preserves unattempted subsequent commands.
    commands.Add<V2Health>(e, 999); // duplicate Add -> throws EkitException
    commands.Set<V2Health>(e, 123); // preserved unattempted command
    CHECK_THROWS_AS(commands.Playback(), EkitException);
    CHECK_EQ(world.Get<V2Health>(e).hp, 70);
    CHECK_EQ(commands.Size(), 1u);

    // Resuming Playback executes the remaining preserved command.
    commands.Playback();
    CHECK_EQ(world.Get<V2Health>(e).hp, 123);
    CHECK(commands.Empty());
}

TEST(v02_command_buffer_parallel_writer_and_deterministic_ordering) {
    World world;
    world.RegisterComponents<V2Pos, V2Health>();

    auto entities = world.CreateManyWith<V2Pos, V2Health>(
        512, [](Entity e, V2Pos& p, V2Health& h) {
            p.x = static_cast<float>(e.GetIndex());
            h.hp = (e.GetIndex() % 2 == 0) ? 0 : 100;
        });

    ThreadPool pool(4);
    CommandBuffer commands(world);
    auto writer = commands.AsParallelWriter();

    world.Query<V2Pos, V2Health>().ForEachParallel(pool, [&](Entity e, V2Pos& p, V2Health& h) {
        if (h.hp <= 0) {
            writer.Destroy(e);
        } else {
            // Deterministic keyed spawn per surviving entity.
            auto keyed = writer.At(e.RawValue());
            auto spawned = keyed.Create();
            keyed.Add<V2Pos>(spawned, p.x + 1000.f, 1.f);
            keyed.Add<V2Health>(spawned, 25);
        }
    });

    commands.Playback();
    // 256 destroyed + 256 survivors + 256 spawned = 512 alive entities.
    CHECK_EQ(world.GetAliveEntityCount(), 512u);
    CHECK_EQ((world.Count<V2Pos, V2Health>()), 512u);

    // Verify deterministic spawn order by checking spawned entities' x values are strictly sorted.
    std::vector<float> spawned_xs;
    world.Query<V2Pos, V2Health>()
        .Where([](const V2Pos&, const V2Health& h) { return h.hp == 25; })
        .ForEach([&](const V2Pos& p, const V2Health&) { spawned_xs.push_back(p.x); });
    CHECK_EQ(spawned_xs.size(), 256u);
    CHECK(std::is_sorted(spawned_xs.begin(), spawned_xs.end()));
}

} // namespace
