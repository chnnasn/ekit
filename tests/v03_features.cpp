#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace {

using ekit::ChangeVersion;
using ekit::CommandBuffer;
using ekit::DeferredEntity;
using ekit::EkitException;
using ekit::Entity;
using ekit::ScheduleOrder;
using ekit::Scheduler;
using ekit::ThreadPool;
using ekit::TypeList;
using ekit::World;

// Components & Tags & Enableable & Resources for v0.3.0 tests
struct V3Transform {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V3Transform);
};

struct V3Velocity {
    float vx = 1.f;
    float vy = 0.f;
    EKIT_COMPONENT(V3Velocity);
};

struct V3Name {
    std::string value;
    EKIT_COMPONENT(V3Name);
};

struct V3Enemy {
    EKIT_TAG(V3Enemy);
};

struct V3Dead {
    EKIT_TAG(V3Dead);
};

struct V3Selected {
    EKIT_TAG(V3Selected);
};

struct V3Renderable {
    int mesh_id = 1;
    EKIT_COMPONENT(V3Renderable);
    EKIT_ENABLEABLE();
};

struct V3SparseAnimator {
    std::string clip = "idle";
    EKIT_COMPONENT(V3SparseAnimator);
    EKIT_ENABLEABLE();
};

struct V3Time {
    float dt = 0.016f;
    int frame = 0;
    EKIT_RESOURCE(V3Time);
};

struct V3MoveOnlyResource {
    std::unique_ptr<int> token;
    V3MoveOnlyResource() : token(std::make_unique<int>(0)) {}
    explicit V3MoveOnlyResource(int v) : token(std::make_unique<int>(v)) {}
    V3MoveOnlyResource(V3MoveOnlyResource&&) noexcept = default;
    V3MoveOnlyResource& operator=(V3MoveOnlyResource&&) noexcept = default;
    V3MoveOnlyResource(const V3MoveOnlyResource&) = delete;
    V3MoveOnlyResource& operator=(const V3MoveOnlyResource&) = delete;
    EKIT_RESOURCE(V3MoveOnlyResource);
};

struct V3ImmovableResource {
    int id;
    explicit V3ImmovableResource(int v) : id(v) {}
    V3ImmovableResource(const V3ImmovableResource&) = delete;
    V3ImmovableResource& operator=(const V3ImmovableResource&) = delete;
    EKIT_RESOURCE(V3ImmovableResource);
};

struct V3DeferredHit {
    int damage = 0;
};

// ---------------------------------------------------------------------------
// 1. Zero-size Tags (Dense & Sparse)
// ---------------------------------------------------------------------------

TEST(v03_zero_size_tags_dense_and_sparse) {
    World world;
    world.RegisterComponents<V3Transform, V3Velocity>();
    world.RegisterSparseComponent<V3Name>();
    world.RegisterTags<V3Enemy, V3Dead>();
    world.RegisterSparseTag<V3Selected>();

    int enemy_added = 0;
    int enemy_removed = 0;
    world.OnConstruct<V3Enemy>([&](Entity) { ++enemy_added; });
    world.OnDestroy<V3Enemy>([&](Entity) { ++enemy_removed; });

    auto e0 = world.CreateWith(V3Transform{1.f, 0.f});
    auto e1 = world.CreateWith(V3Transform{2.f, 0.f}, V3Name{"orc"});
    auto e2 = world.CreateWith(V3Transform{3.f, 0.f}, V3Name{"boss"});

    world.AddTag<V3Enemy>(e1);
    world.AddTag<V3Enemy>(e1); // idempotent: no duplicate construct signal
    world.AddTag<V3Enemy>(e2);
    world.AddTag<V3Dead>(e2);
    world.AddTag<V3Selected>(e1);
    world.AddTag<V3Selected>(e2);

    CHECK_EQ(enemy_added, 2);
    CHECK(!world.HasTag<V3Enemy>(e0));
    CHECK(world.HasTag<V3Enemy>(e1));
    CHECK(world.HasTag<V3Selected>(e1));

    // Zero payload bytes for dense tag!
    auto enemy_stats = world.GetStorageStatistics<V3Enemy>();
    CHECK(enemy_stats.kind == ekit::StorageKind::Tag);
    CHECK_EQ(enemy_stats.count, 2u);
    CHECK_EQ(enemy_stats.memory_bytes, 0u);

    // Zero-size tag rejects data access cleanly.
    CHECK_THROWS_AS(world.Get<V3Enemy>(e1), EkitException);
    CHECK_THROWS_AS(world.Query<V3Enemy>().Count(), EkitException);

    // WithTag / WithoutTag filter without passing phantom tag arguments.
    std::vector<float> living_enemy_xs;
    world.Query<V3Transform>()
        .WithTag<V3Enemy>()
        .WithoutTag<V3Dead>()
        .ForEach([&](V3Transform& t) { living_enemy_xs.push_back(t.x); });
    CHECK_EQ(living_enemy_xs.size(), 1u);
    CHECK(living_enemy_xs[0] == 2.f);

    // Pure dense WithTag supports ForEachBatch!
    std::size_t batch_count = 0;
    world.Query<V3Transform>()
        .WithTag<V3Enemy>()
        .WithoutTag<V3Dead>()
        .ForEachBatch([&](V3Transform*, std::size_t n) { batch_count += n; });
    CHECK_EQ(batch_count, 1u);

    // Sparse tag WithTag & WithoutTag work on dense & sparse queries!
    CHECK_EQ((world.Query<V3Transform>().WithTag<V3Selected>().Count()), 2u);
    CHECK_EQ((world.Query<V3Name>().WithTag<V3Selected>().WithoutTag<V3Dead>().Count()), 1u);
    CHECK_EQ((world.Query<V3Transform>().WithoutTag<V3Selected>().Count()), 1u);
    CHECK_THROWS_AS(
        (world.Query<V3Transform>().WithTag<V3Selected>().ForEachBatch([](V3Transform*, std::size_t) {})),
        EkitException);

    // RemoveTag and ClearTag
    CHECK(world.RemoveTag<V3Enemy>(e1));
    CHECK(!world.RemoveTag<V3Enemy>(e1));
    CHECK_EQ(enemy_removed, 1);
    world.ClearTag<V3Selected>();
    CHECK_EQ((world.Query<V3Transform>().WithTag<V3Selected>().Count()), 0u);
    CHECK(!world.HasTag<V3Selected>(e2));

    // CommandBuffer AddTag / RemoveTag
    CommandBuffer cmd(world);
    auto d = cmd.Create();
    cmd.Add<V3Transform>(d, 9.f, 0.f);
    cmd.AddTag<V3Enemy>(d);
    cmd.AddTag<V3Selected>(d);
    cmd.RemoveTag<V3Dead>(e2);
    cmd.Playback();
    Entity real = cmd.Resolve(d);
    CHECK(world.HasTag<V3Enemy>(real));
    CHECK(world.HasTag<V3Selected>(real));
    CHECK(!world.HasTag<V3Dead>(e2));
}

// ---------------------------------------------------------------------------
// 2. Change Tracking & Removal Tracking
// ---------------------------------------------------------------------------

TEST(v03_change_tracking_and_removal_tracking) {
    World world;
    world.RegisterComponents<V3Transform, V3Velocity>();
    world.RegisterSparseComponent<V3Name>();
    world.RegisterTag<V3Enemy>();

    auto e0 = world.CreateWith(V3Transform{1.f, 0.f}, V3Velocity{1.f, 0.f});
    auto e1 = world.CreateWith(V3Transform{2.f, 0.f}, V3Velocity{1.f, 0.f});
    world.Add<V3Name>(e0, "a");

    // Explicit opt-in required before Changed / MarkChanged / DidChange / Removed.
    CHECK_THROWS_AS(world.MarkChanged<V3Transform>(e0), EkitException);
    CHECK_THROWS_AS(world.DidChange<V3Transform>(e0, 0), EkitException);
    CHECK_THROWS_AS(world.Query<V3Transform>().Changed<V3Transform>(0).Count(), EkitException);
    CHECK_THROWS_AS(world.Removed<V3Transform>(0), EkitException);

    world.EnableChangeTracking<V3Transform>();
    world.EnableChangeTracking<V3Name>();
    CHECK(world.IsChangeTrackingEnabled<V3Transform>());

    // Consumer cursor starting at 0 sees all existing entities once.
    ChangeVersion cursor = 0;
    {
        const ChangeVersion current = world.GetChangeVersion();
        CHECK_EQ(world.Query<V3Transform>().Changed<V3Transform>(cursor).Count(), 2u);
        CHECK(world.DidChange<V3Transform>(e0, cursor));
        cursor = current;
    }

    // No changes since cursor -> 0 matches (O(1) world-level skip).
    CHECK_EQ(world.Query<V3Transform>().Changed<V3Transform>(cursor).Count(), 0u);
    CHECK(world.Query<V3Transform>().Changed<V3Transform>(cursor).Empty());

    // Patch marks changed automatically.
    world.Patch<V3Transform>(e0, [](V3Transform& t) { t.x = 10.f; });
    {
        const ChangeVersion current = world.GetChangeVersion();
        auto changed = world.Query<V3Transform>().Changed<V3Transform>(cursor).ToEntities();
        CHECK_EQ(changed.size(), 1u);
        CHECK(changed[0] == e0);
        // Move e0 to a new archetype by adding a tag: archetype version must be carried!
        world.AddTag<V3Enemy>(e0);
        auto changed_after_move = world.Query<V3Transform>().Changed<V3Transform>(cursor).ToEntities();
        CHECK_EQ(changed_after_move.size(), 1u);
        CHECK(changed_after_move[0] == e0);
        cursor = current;
    }

    // Scoped Edit<T> marks changed + emits OnUpdate on scope exit; Cancel() suppresses both.
    int updates = 0;
    world.OnUpdate<V3Transform>([&](Entity) { ++updates; });
    {
        auto guard = world.Edit<V3Transform>(e1);
        guard->x = 99.f;
        guard.Cancel();
    }
    CHECK_EQ(updates, 0);
    CHECK(!world.DidChange<V3Transform>(e1, cursor));

    {
        auto guard = world.Edit<V3Transform>(e1);
        guard->y = 55.f;
    }
    CHECK_EQ(updates, 1);
    CHECK(world.DidChange<V3Transform>(e1, cursor));
    cursor = world.GetChangeVersion();

    // Direct Get + MarkChanged on sparse component.
    world.Get<V3Name>(e0).value = "updated";
    world.MarkChanged<V3Name>(e0);
    CHECK_EQ((world.Query<V3Transform, V3Name>().Changed<V3Name>(cursor).Count()), 1u);

    // Parallel Changed query.
    ThreadPool pool(2);
    std::atomic<int> par_hits{0};
    world.Query<V3Transform, V3Name>().Changed<V3Name>(cursor).ForEachParallel(
        pool, [&](const V3Transform&, const V3Name&) { ++par_hits; });
    CHECK_EQ(par_hits.load(), 1);

    // Removal tracking on Remove and Destroy.
    const ChangeVersion before_remove = world.GetChangeVersion();
    world.Remove<V3Transform>(e1);
    world.Destroy(e0);
    auto removed = world.Removed<V3Transform>(before_remove);
    CHECK_EQ(removed.size(), 2u);
    CHECK(removed[0] == e1 && removed[1] == e0);

    world.PruneRemovalLog(world.GetChangeVersion());
    CHECK_EQ(world.Removed<V3Transform>(before_remove).size(), 0u);
}

// ---------------------------------------------------------------------------
// 3. Enableable Components
// ---------------------------------------------------------------------------

TEST(v03_enableable_components_dense_and_sparse) {
    World world;
    world.RegisterComponents<V3Transform, V3Renderable>();
    world.RegisterSparseComponent<V3SparseAnimator>();

    auto e0 = world.CreateWith(V3Transform{0.f, 0.f}, V3Renderable{10}, V3SparseAnimator{"run"});
    auto e1 = world.CreateWith(V3Transform{1.f, 0.f}, V3Renderable{20}, V3SparseAnimator{"walk"});
    auto e2 = world.CreateWith(V3Transform{2.f, 0.f}, V3Renderable{30});

    CHECK(world.IsEnabled<V3Renderable>(e0));
    CHECK(world.IsEnabled<V3SparseAnimator>(e0));
    CHECK_EQ(world.Query<V3Renderable>().Count(), 3u);

    // Disable e1's dense Renderable and e0's sparse Animator.
    world.Disable<V3Renderable>(e1);
    world.Disable<V3SparseAnimator>(e0);

    // Direct access semantics (Section 8.3): Has/Get/TryGet still see disabled components.
    CHECK(world.Has<V3Renderable>(e1));
    CHECK_EQ(world.Get<V3Renderable>(e1).mesh_id, 20);
    CHECK(world.TryGet<V3Renderable>(e1) != nullptr);
    CHECK(!world.IsEnabled<V3Renderable>(e1));

    // Default query excludes disabled.
    CHECK_EQ(world.Query<V3Renderable>().Count(), 2u);
    CHECK_EQ(world.Query<V3SparseAnimator>().Count(), 1u);
    CHECK(world.Query<V3SparseAnimator>().FirstOrNull() == e1);

    // IncludeDisabled() includes both enabled and disabled.
    CHECK_EQ(world.Query<V3Renderable>().IncludeDisabled().Count(), 3u);
    CHECK_EQ(world.Query<V3SparseAnimator>().IncludeDisabled().Count(), 2u);

    // Explicit Disabled<T>() and Enabled<T>() filters.
    auto disabled_rend = world.Query<V3Renderable>().Disabled<V3Renderable>().ToEntities();
    CHECK_EQ(disabled_rend.size(), 1u);
    CHECK(disabled_rend[0] == e1);

    auto disabled_via_transform = world.Query<V3Transform>().Disabled<V3Renderable>().ToEntities();
    CHECK_EQ(disabled_via_transform.size(), 1u);
    CHECK(disabled_via_transform[0] == e1);

    auto enabled_anim = world.Query<V3Transform>().Enabled<V3SparseAnimator>().ToEntities();
    CHECK_EQ(enabled_anim.size(), 1u);
    CHECK(enabled_anim[0] == e1);

    // Optional<Enableable> passes nullptr for disabled unless IncludeDisabled().
    int non_null_default = 0;
    int non_null_all = 0;
    world.Query<V3Transform>().Optional<V3Renderable>().ForEach(
        [&](const V3Transform&, const V3Renderable* r) { if (r) ++non_null_default; });
    world.Query<V3Transform>().Optional<V3Renderable>().IncludeDisabled().ForEach(
        [&](const V3Transform&, const V3Renderable* r) { if (r) ++non_null_all; });
    CHECK_EQ(non_null_default, 2);
    CHECK_EQ(non_null_all, 3);

    // ForEachBatch rejects active disabled components unless IncludeDisabled(),
    // and succeeds once all components are re-enabled.
    CHECK_THROWS_AS(world.Query<V3Renderable>().ForEachBatch([](V3Renderable*, std::size_t) {}), EkitException);
    std::size_t batch_inc = 0;
    world.Query<V3Renderable>().IncludeDisabled().ForEachBatch(
        [&](V3Renderable*, std::size_t n) { batch_inc += n; });
    CHECK_EQ(batch_inc, 3u);

    // CommandBuffer Enable / Disable
    CommandBuffer cmd(world);
    cmd.Enable<V3Renderable>(e1);
    cmd.Disable<V3Renderable>(e2);
    cmd.Playback();
    CHECK(world.IsEnabled<V3Renderable>(e1));
    CHECK(!world.IsEnabled<V3Renderable>(e2));

    // Destroying a disabled entity decrements disabled_count cleanly -> batch fast path restored!
    world.Destroy(e2);
    CHECK_EQ(world.Query<V3Renderable>().Count(), 2u);
    std::size_t batch_after = 0;
    world.Query<V3Renderable>().ForEachBatch([&](V3Renderable*, std::size_t n) { batch_after += n; });
    CHECK_EQ(batch_after, 2u);
}

// ---------------------------------------------------------------------------
// 4. Resource System & Scheduler Integration
// ---------------------------------------------------------------------------

struct V3TickTimeSystem {
    using WriteResources = TypeList<V3Time>;
    std::vector<std::string>* trace;
    void Execute(World& world) {
        auto& time = world.GetResource<V3Time>();
        time.dt = 0.5f;
        ++time.frame;
        trace->push_back("tick");
    }
};

struct V3MoveWithResourceSystem {
    using Reads = TypeList<V3Velocity>;
    using Writes = TypeList<V3Transform>;
    using ReadResources = TypeList<V3Time>;
    std::vector<std::string>* trace;
    void Execute(World& world) {
        const float dt = world.GetResource<V3Time>().dt;
        world.Query<V3Transform, const V3Velocity>().ForEach(
            [dt](V3Transform& t, const V3Velocity& v) { t.x += v.vx * dt; });
        trace->push_back("move");
    }
};

struct V3CycleA {
    using Writes = TypeList<V3Transform>;
    using ReadResources = TypeList<V3Time>;
    void Execute(World&) {}
};

struct V3CycleB {
    using Reads = TypeList<V3Transform>;
    using WriteResources = TypeList<V3Time>;
    void Execute(World&) {}
};

TEST(v03_resources_and_scheduler_integration) {
    World world;
    world.RegisterComponents<V3Transform, V3Velocity>();

    CHECK(!world.IsResourceRegistered<V3Time>());
    CHECK(!world.HasResource<V3Time>());
    CHECK(world.TryGetResource<V3Time>() == nullptr);
    CHECK_THROWS_AS(world.GetResource<V3Time>(), EkitException);

    auto& time = world.RegisterResource<V3Time>();
    CHECK(world.IsResourceRegistered<V3Time>());
    CHECK(world.HasResource<V3Time>());
    CHECK(time.dt == 0.016f);

    // Move-only and immovable resources.
    auto& mo = world.RegisterResource<V3MoveOnlyResource>(42);
    CHECK_EQ(*mo.token, 42);
    world.SetResource<V3MoveOnlyResource>(99);
    CHECK_EQ(*world.GetResource<V3MoveOnlyResource>().token, 99);

    auto& imm = world.RegisterResource<V3ImmovableResource>(7);
    CHECK_EQ(imm.id, 7);
    CHECK(world.RemoveResource<V3ImmovableResource>());
    CHECK(!world.HasResource<V3ImmovableResource>());
    CHECK(world.TryGetResource<V3ImmovableResource>() == nullptr);
    CHECK_THROWS_AS(world.GetResource<V3ImmovableResource>(), EkitException);
    world.SetResource<V3ImmovableResource>(8);
    CHECK_EQ(std::as_const(world).GetResource<V3ImmovableResource>().id, 8);

    // ClearAll preserves registered resources.
    auto e = world.CreateWith(V3Transform{0.f, 0.f}, V3Velocity{10.f, 0.f});
    world.ClearAll();
    CHECK(world.HasResource<V3Time>());
    CHECK(!world.IsAlive(e));

    // Scheduler orders WriteResources<V3Time> before ReadResources<V3Time> even if registered second!
    auto mover = world.CreateWith(V3Transform{1.f, 0.f}, V3Velocity{4.f, 0.f});
    std::vector<std::string> trace;
    Scheduler sched(2, ScheduleOrder::Dependency);
    sched.AddSystem(V3MoveWithResourceSystem{&trace}) // registered first, reads V3Time
         .AddSystem(V3TickTimeSystem{&trace});        // registered second, writes V3Time
    sched.Run(world);
    CHECK_EQ(trace.size(), 2u);
    CHECK(trace[0] == "tick" && trace[1] == "move");
    CHECK(world.Get<V3Transform>(mover).x == 3.f); // 1 + 4 * 0.5
    CHECK_EQ(world.GetResource<V3Time>().frame, 1);

    // Mixed component + resource cycle must be detected!
    Scheduler cyclic(2, ScheduleOrder::Dependency);
    cyclic.AddSystem(V3CycleA{}).AddSystem(V3CycleB{});
    CHECK_THROWS_AS(cyclic.Run(world), EkitException);
}

// ---------------------------------------------------------------------------
// 5. Deferred Events, Reactive Observer, ReactiveSystem & WorldStatistics
// ---------------------------------------------------------------------------

struct V3RenderCacheReactive {
    using Observe = TypeList<V3Transform, V3Renderable>;
    using Reads = TypeList<V3Transform, V3Renderable>;

    std::vector<Entity>* added;
    std::vector<Entity>* changed;
    std::vector<Entity>* removed;

    void OnAdded(World&, Entity e) { added->push_back(e); }
    void OnChanged(World&, Entity e) { changed->push_back(e); }
    void OnRemoved(World&, Entity e) { removed->push_back(e); }
};

TEST(v03_deferred_events_reactive_observer_and_statistics) {
    World world;
    world.RegisterComponents<V3Transform, V3Renderable>();
    world.RegisterSparseComponent<V3Name>();
    world.RegisterTag<V3Enemy>();
    world.RegisterResource<V3Time>();

    // Thread-safe deferred events + flush re-enqueue safety.
    int total_damage = 0;
    int bonus_damage = 0;
    auto sub = world.SubscribeScoped<V3DeferredHit>([&](const V3DeferredHit& hit) {
        total_damage += hit.damage;
        if (hit.damage == 10) {
            world.Enqueue<V3DeferredHit>(1); // enqueued during flush -> processed on NEXT flush
            bonus_damage += 1;
        }
    });

    ThreadPool pool(4);
    auto ents = world.CreateMany(256);
    world.Query<V3Transform>(); // warm query cache
    for (int i = 0; i < 4; ++i) {
        pool.Submit([&world] {
            for (int k = 0; k < 25; ++k) {
                world.Enqueue<V3DeferredHit>(2);
            }
        });
    }
    pool.WaitAll();
    world.Enqueue<V3DeferredHit>(10);
    CHECK_EQ(world.GetPendingEventCount<V3DeferredHit>(), 101u);
    world.FlushEvents<V3DeferredHit>();
    CHECK_EQ(total_damage, 210);
    CHECK_EQ(bonus_damage, 1);
    CHECK_EQ(world.GetPendingEventCount<V3DeferredHit>(), 1u);
    world.FlushAllEvents();
    CHECK_EQ(total_damage, 211);
    CHECK_EQ(world.GetPendingEventCount<V3DeferredHit>(), 0u);

    // Reactive Observer deduplicates multiple updates.
    auto observer = world.Observe<V3Transform>().OnAdd().OnUpdate();
    world.Add<V3Transform>(ents[0], 1.f, 0.f);
    world.Patch<V3Transform>(ents[0], [](V3Transform& t) { t.x += 1.f; });
    world.Patch<V3Transform>(ents[0], [](V3Transform& t) { t.x += 1.f; });
    world.Add<V3Transform>(ents[1], 2.f, 0.f);

    std::vector<Entity> collected;
    observer.Collect(collected);
    CHECK_EQ(collected.size(), 2u);
    CHECK(observer.Empty());

    // ReactiveSystem scheduled via Scheduler::AddReactiveSystem.
    std::vector<Entity> r_added, r_changed, r_removed;
    Scheduler sched(1);
    sched.AddReactiveSystem(world, V3RenderCacheReactive{&r_added, &r_changed, &r_removed});

    world.Add<V3Renderable>(ents[0], 5);
    world.Patch<V3Transform>(ents[0], [](V3Transform& t) { t.y = 9.f; });
    world.Patch<V3Transform>(ents[0], [](V3Transform& t) { t.y = 10.f; }); // deduplicated
    world.Remove<V3Renderable>(ents[0]);

    sched.RunSingleThreaded(world);
    CHECK_EQ(r_added.size(), 1u);
    CHECK(r_added[0] == ents[0]);
    CHECK_EQ(r_changed.size(), 1u);
    CHECK(r_changed[0] == ents[0]);
    CHECK_EQ(r_removed.size(), 1u);
    CHECK(r_removed[0] == ents[0]);

    // Second run with no new events is a no-op.
    r_added.clear();
    r_changed.clear();
    r_removed.clear();
    sched.RunSingleThreaded(world);
    CHECK(r_added.empty() && r_changed.empty() && r_removed.empty());

    // WorldStatistics
    auto stats = world.GetStatistics();
    CHECK_EQ(stats.alive_entities, 256u);
    CHECK_EQ(stats.registered_components, 3u); // Transform, Renderable, Name
    CHECK_EQ(stats.registered_tags, 1u);       // Enemy
    CHECK_EQ(stats.registered_resources, 1u);  // Time
    CHECK(stats.archetypes >= 2u);
    CHECK_EQ(stats.sparse_pools, 1u);
    CHECK(stats.structural_changes > 0u);
}

} // namespace
