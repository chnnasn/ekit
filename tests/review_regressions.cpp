#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <atomic>
#include <limits>
#include <memory>

namespace {
struct Position { int x; EKIT_COMPONENT(Position); };
struct Tag { EKIT_COMPONENT(Tag); };
struct Resource {
    explicit Resource(int n) : value(n) {}
    int value;
    EKIT_COMPONENT(Resource);
};
constexpr auto MaxBatch = (std::numeric_limits<std::size_t>::max)();
static_assert(ekit::Entity::Null.RawValue() == 0);

TEST(clear_all_preserves_dead_and_live_generations) {
    ekit::World world;
    world.RegisterSparseComponent<Resource>();
    auto dead = world.Create();
    auto live = world.Create("named");
    world.Add<Resource>(live, 42);
    world.Destroy(dead);
    world.ClearAll();
    world.ClearAll();
    auto a = world.Create();
    auto b = world.Create();
    CHECK(a.GetIndex() == dead.GetIndex());
    CHECK(b.GetIndex() == live.GetIndex());
    CHECK(!world.IsAlive(dead));
    CHECK(!world.IsAlive(live));
    CHECK(!world.Has<Resource>(b));
    CHECK(world.Find("named") == ekit::Entity::Null);
}

TEST(const_queries_sparse_dense_optional_and_move_only_where) {
    ekit::World world;
    world.RegisterComponent<Position>();
    world.RegisterSparseComponent<Resource>();
    world.RegisterComponent<Tag>();
    auto e = world.Create();
    world.Add<Position>(e, 6);
    world.Set<Resource>(e, 1);
    world.Set<Resource>(e, 9);
    const auto& view = std::as_const(world);
    view.Query<Resource>().With<Position>().Optional<Tag>().ForEach(
        [](auto& resource, auto& p, auto* tag) {
            static_assert(std::is_same_v<decltype(resource), const Resource&>);
            static_assert(std::is_same_v<decltype(p), const Position&>);
            static_assert(std::is_same_v<decltype(tag), const Tag*>);
            CHECK(resource.value == 9 && p.x == 6 && !tag);
        });
    CHECK(view.Count<Resource>() == 1);
    view.ForEach<Resource>([](auto& resource) { CHECK(resource.value == 9); });
    CHECK(&world.Get<const Resource>(e) == &view.Get<Resource>(e));
    auto q = world.Query<const Resource>().Where(
        [threshold = std::make_unique<int>(5)](const Resource& r) { return r.value > *threshold; });
    CHECK(std::move(q).Where([](const Resource&) { return true; }).Count() == 1);
}

TEST(batch_boundaries_and_cached_optional_columns) {
    ekit::World world;
    world.RegisterComponents<Position, Tag>();
    ekit::ThreadPool pool(2);
    auto q = std::as_const(world).Query<Position>().Optional<Tag>();
    int visited = 0, tagged = 0;
    auto batch = [&](const ekit::EntityId*, const Position*, const Tag* tags, std::size_t n) {
        visited += static_cast<int>(n);
        if (tags) tagged += static_cast<int>(n);
    };
    CHECK_THROWS_AS(q.ForEachBatch(batch, 0), ekit::EkitException);
    CHECK_THROWS_AS(q.ForEachBatchParallel(pool, batch, 0), ekit::EkitException);
    for (int i = 0; i < 7; ++i) {
        auto e = world.Create();
        world.Add<Position>(e, i);
        if (i % 2) world.Add<Tag>(e);
    }
    q.ForEachBatch(batch, 2);
    q.ForEachBatchParallel(pool, batch, MaxBatch);
    CHECK(visited == 14 && tagged == 6);

    ekit::ScratchSoa<int> stream;
    auto sum = [&](const int* values, std::size_t n) { CHECK(n == 2 && values[1] == 8); };
    std::as_const(stream).ForEachBatch(sum);
    CHECK(stream.Empty());
    CHECK_THROWS_AS(stream.ForEachBatchParallel(pool, sum, 0), ekit::EkitException);
    stream.Append(4);
    stream.Append(8);
    std::as_const(stream).ForEachBatchParallel(pool, sum, MaxBatch);
}

struct Update {
    using Reads = ekit::TypeList<Position>;
    using Writes = ekit::TypeList<Position>;
    ekit::Entity e;
    int digit;
    void Execute(ekit::World& world) {
        auto& x = world.Get<Position>(e).x;
        x = x * 10 + digit;
    }
};

TEST(parallel_ranges_cover_small_archetypes_once) {
    ekit::World world;
    world.RegisterComponents<Position, Tag>();
    world.RegisterSparseComponent<Resource>();
    // Each dense archetype is below the per-job threshold for four workers.
    for (int i = 0; i < 320; ++i) {
        const auto e = world.Create();
        world.Add<Position>(e, 0);
        if (i % 2) world.Add<Tag>(e);
        if (i % 3 == 0) world.Add<Resource>(e, 2);
    }
    ekit::ThreadPool pool(4);
    world.Query<Position>().ForEachParallel(pool, [](Position& p) { ++p.x; });
    world.Query<Position>().Optional<Resource>().ForEachParallel(pool, [](Position& p, Resource* r) {
        p.x += r ? r->value : 0;
    });
    std::size_t seen = 0;
    world.ForEach<Position>([&](ekit::Entity e, const Position& p) {
        CHECK(p.x == (world.Has<Resource>(e) ? 3 : 1));
        ++seen;
    });
    CHECK(seen == 320);
}
struct ReadPosition {
    using Reads = ekit::TypeList<Position>;
    ekit::Entity e;
    int& observed;
    void Execute(ekit::World& world) { observed = world.Get<Position>(e).x; }
};
TEST(scheduler_shared_rmw_and_explicit_read_before_write) {
    ekit::World world;
    world.RegisterComponent<Position>();
    auto e = world.Create();
    world.Add<Position>(e, 0);
    for (auto order : {ekit::ScheduleOrder::Dependency, ekit::ScheduleOrder::Registration}) {
        ekit::Scheduler scheduler(3, order);
        int observed = -1;
        world.Set<Position>(e, 0);
        scheduler.AddSystem(ReadPosition{e, observed}).AddSystem(Update{e, 1}).AddSystem(Update{e, 2});
        scheduler.Run(world);
        CHECK(world.Get<Position>(e).x == 12);
        CHECK(observed == (order == ekit::ScheduleOrder::Dependency ? 12 : 0));
    }
}

TEST(zero_thread_pool_drains_after_rejected_submission) {
    struct RefuseCopy {
        RefuseCopy() = default;
        RefuseCopy(const RefuseCopy&) { throw std::bad_alloc(); }
        void operator()() const {}
    } task;
    ekit::ThreadPool pool(0);
    CHECK_THROWS_AS(pool.Submit(task), std::bad_alloc);
    std::atomic<int> visits = 0;
    pool.Submit([&] { ++visits; });
    pool.WaitAll();
    CHECK(visits == 1);
}
} // namespace
