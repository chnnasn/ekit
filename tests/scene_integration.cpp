#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <atomic>
#include <string>
#include <vector>

namespace {
using ekit::Entity;
using ekit::World;
using ekit::EkitException;

struct Transform { int x; EKIT_COMPONENT(Transform); };
struct Name { std::string value; EKIT_COMPONENT(Name); };
struct Hidden { EKIT_COMPONENT(Hidden); };

TEST(picking_ids_reject_stale_entities_and_replaced_worlds) {
    World world, other;
    ekit::PickingMap pixels(world);
    static_assert(sizeof(ekit::PickingMap::Id) == 4);
    pixels.Reserve(2);
    auto e = world.Create();
    auto id = pixels.Add(e);
    CHECK(id == 0 && pixels.Resolve(world, id) == e);
    CHECK(pixels.Add(Entity::Null) == -1);
    CHECK(!pixels.Resolve(world, -1) && !pixels.Resolve(world, 1));
    CHECK(other.Create() == e && !pixels.Resolve(other, id));
    world.Destroy(e);
    auto next = world.Create();
    CHECK(next.GetIndex() == e.GetIndex() && next != e);
    auto next_id = pixels.Add(next);
    CHECK(!pixels.Resolve(world, id) && pixels.Resolve(world, next_id) == next);
    world.ClearAll();
    CHECK(!pixels.Resolve(world, next_id));
}

TEST(lifecycle_distinguishes_insert_replace_and_patch) {
    for (bool sparse : {false, true}) {
        World world;
        CHECK_THROWS_AS(world.OnConstruct<Transform>(), EkitException);
        if (sparse) world.RegisterSparseComponent<Transform>();
        else world.RegisterComponent<Transform>();
        auto e = world.Create();
        std::string calls;
        auto observer = [&](char kind) {
            return [&, kind](World& source, Entity entity) {
                CHECK(&source == &world && entity == e);
                CHECK(source.Has<Transform>(entity));
                calls += kind + std::to_string(source.Get<Transform>(entity).x);
            };
        };
        world.OnConstruct<Transform>().Connect(observer('C'));
        world.OnUpdate<Transform>(observer('U'));
        world.OnDestroy<Transform>(observer('D'));
        world.Add<Transform>(e, 1);
        CHECK_THROWS_AS(world.Add<Transform>(e, 2), EkitException);
        world.Set<Transform>(e, 3);
        world.Get<Transform>(e).x = 4;
        world.Patch<Transform>(e, [](Transform& t) { ++t.x; });
        CHECK_THROWS_AS(world.Patch<Transform>(e, [](Transform&) { throw 1; }), int);
        CHECK(&world.AddOrReplace<Transform>(e, 6) == &world.Get<Transform>(e));
        CHECK(world.Remove<Transform>(e));
        CHECK(!world.Remove<Transform>(e));
        CHECK_THROWS_AS(world.Patch<Transform>(e, [](Transform&) {}), EkitException);
        world.Emplace<Transform>(e, 7);
        world.ClearComponent<Transform>();
        world.AddOrReplace<Transform>(e, 8);
        world.Destroy(e);
        world.Destroy(e);
        CHECK(calls == "C1U3U5U6D6C7D7C8D8");
        CHECK_THROWS_AS(world.Set<Transform>(e, 9), EkitException);
    }
}

TEST(destroy_observers_can_read_the_whole_entity) {
    World world;
    world.RegisterComponents<Transform, Hidden>();
    world.RegisterSparseComponent<Name>();
    int dense = 0, sparse = 0;
    auto inspect = [&](Entity e) {
        CHECK(world.IsAlive(e));
        CHECK((world.HasAll<Transform, Name>(e)));
        CHECK((world.HasAny<Hidden, Name>(e)));
        CHECK(world.Get<Name>(e).value == world.GetName(e));
        CHECK(world.Find(world.GetName(e)) == e);
        CHECK(world.Get<Transform>(e).x == 42);
    };
    world.OnDestroy<Transform>([&](Entity e) { inspect(e); ++dense; });
    world.OnDestroy<Name>([&](Entity e) { inspect(e); ++sparse; });
    auto create = [&](const char* name) {
        auto e = world.Create(name);
        world.Set<Name>(e, name);
        world.Set<Transform>(e, 42);
        world.Add<Hidden>(e);
        world.Remove<Hidden>(e); // archetype transitions are not component removals
        return e;
    };
    auto a = create("a"), b = create("b");
    world.Destroy(a);
    CHECK(dense == 1 && sparse == 1);
    CHECK((!world.HasAny<Name, Transform>(a)));
    create("c");
    world.ClearAll();
    world.ClearAll();
    CHECK(dense == 3 && sparse == 3 && !world.IsAlive(b));
    create("d");
    create("e");
    world.ClearComponent<Name>();
    CHECK(dense == 3 && sparse == 5 && world.Count<Name>() == 0);
}

TEST(signal_disconnect_reentrancy_and_exceptions) {
    ekit::EventSubscription late;
    {
        World world;
        world.RegisterComponent<Transform>();
        world.RegisterSparseComponent<Name>();
        auto e = world.Create();
        int calls = 0;
        ekit::EventSubscription once;
        once = world.OnConstruct<Transform>([&](Entity entity) {
            CHECK_THROWS_AS(world.Destroy(entity), EkitException);
            CHECK_THROWS_AS(world.Add<Name>(entity, "bad"), EkitException);
            once.Unsubscribe();
            late = world.OnConstruct<Transform>([&](Entity) { ++calls; });
            throw 42;
        });
        CHECK_THROWS_AS(world.Add<Transform>(e, 7), int);
        CHECK(world.Get<Transform>(e).x == 7 && calls == 0 && !once.IsValid());
        auto failing = world.OnDestroy<Transform>([](Entity) { throw 42; });
        CHECK_THROWS_AS(world.Destroy(e), int);
        CHECK_THROWS_AS(world.Remove<Transform>(e), int);
        CHECK_THROWS_AS(world.ClearAll(), int);
        CHECK(world.IsAlive(e) && world.Count<Transform>() == 1);
        failing.Unsubscribe();
        CHECK(world.Remove<Transform>(e));
        world.Add<Transform>(e, 1);
        CHECK(calls == 1 && late.IsValid());
        CHECK_THROWS_AS(world.Patch<Transform>(e, [&](Transform&) { world.Destroy(e); }), EkitException);
        CHECK(world.IsAlive(e));
        CHECK_THROWS_AS((world.HasAny<Transform, Hidden>(e)), EkitException);
        CHECK_THROWS_AS((world.HasAll<Name, Hidden>(e)), EkitException);
        auto second = world.OnDestroy<Transform>([&](Entity) { ++calls; });
        failing.Unsubscribe();
        world.Destroy(e);
        CHECK(calls == 2 && second.IsValid());
    }
    CHECK(!late.IsValid());
    late.Unsubscribe();
}

TEST(query_guards_allow_writes_and_snapshot_edits) {
    World world;
    world.RegisterComponents<Transform, Hidden>();
    world.RegisterSparseComponent<Name>();
    for (int i = 0; i < 8; ++i) world.Add<Transform>(world.Create(), i);
    world.ForEach<Transform>([&](Entity e, Transform& t) {
        CHECK(world.Count<Transform>() == 8);
        CHECK_THROWS_AS(world.Create(), EkitException);
        CHECK_THROWS_AS(world.Add<Name>(e, "x"), EkitException);
        CHECK_THROWS_AS(world.Set<Hidden>(e), EkitException);
        CHECK_THROWS_AS(world.Destroy(e), EkitException);
        CHECK_THROWS_AS(world.ClearAll(), EkitException);
        CHECK_THROWS_AS(world.ClearComponent<Transform>(), EkitException);
        CHECK_THROWS_AS(world.ReserveArchetype<Transform>(500), EkitException);
        world.Set<Transform>(e, t.x + 1);
        world.Patch<Transform>(e, [](Transform& v) { ++v.x; });
    });
    CHECK_THROWS_AS(world.ForEachBatch<Transform>([&](Transform*, std::size_t) {
        world.Create();
    }), EkitException);
    CHECK_THROWS_AS(world.ForEachEntity([&](Entity e) { world.Destroy(e); }), EkitException);
    auto selected = std::as_const(world).Query<Transform>().Without<Hidden>()
        .Where([](const Transform& t) { return t.x % 2 == 0; }).ToEntities();
    CHECK(selected.size() == 4);
    for (auto e : selected) world.Destroy(e);
    CHECK(world.Count<Transform>() == 4);
    auto replacement = world.Create();
    CHECK(!world.IsAlive(selected.back()) && replacement != selected.back());
    CHECK_THROWS_AS(world.Patch<Transform>(selected.back(), [](Transform&) {}), EkitException);
}

TEST(parallel_iteration_rejects_structural_changes) {
    World world;
    world.RegisterSparseComponent<Transform>();
    ekit::ThreadPool pool(3);
    for (int i = 0; i < 2048; ++i) world.Add<Transform>(world.Create(), i);
    std::atomic<int> blocked = 0, updates = 0;
    world.OnUpdate<Transform>([&](Entity) { ++updates; });
    world.ForEachParallel<Transform>(pool, [&](Entity e, Transform&) {
        try { world.Remove<Transform>(e); }
        catch (const EkitException&) { ++blocked; }
        world.Patch<Transform>(e, [](Transform& t) { ++t.x; });
    });
    CHECK(blocked == 2048 && updates == 2048);
    world.ClearAll();
    CHECK(world.Count<Transform>() == 0);
    world.RegisterComponent<Hidden>();
    world.Add<Hidden>(world.Create());
    CHECK_THROWS_AS(world.ForEachBatchParallel<Hidden>(pool, [&](Hidden*, std::size_t) {
        world.ClearAll();
    }), EkitException);
    world.ClearAll();
}

struct Body {
    EKIT_STABLE_SPARSE_COMPONENT(Body);
    static inline int live = 0;
    int id;
    explicit Body(int value) : id(value) {
        if (value < 0) throw 42;
        ++live;
    }
    Body(const Body&) = delete;
    Body& operator=(const Body&) = delete;
    ~Body() { --live; }
};

TEST(stable_sparse_recycles_slots_without_moving_survivors) {
    World world;
    world.RegisterSparseComponents<Body, Transform>();
    std::vector<Body*> addresses;
    std::vector<Entity> entities;
    for (int i = 0; i < 2048; ++i) {
        auto e = world.Create();
        entities.push_back(e);
        addresses.push_back(&world.Add<Body>(e, i));
        world.Add<Transform>(e, i);
    }
    world.ReserveSparseComponent<Body>(8192);
    for (int i = 0; i < 2048; i += 2) world.Remove<Body>(entities[i]);
    CHECK(Body::live == 1024);
    CHECK_THROWS_AS(world.Add<Body>(entities[0], -1), int);
    CHECK(!world.Has<Body>(entities[0]));
    for (int i = 0; i < 2048; i += 2) world.Add<Body>(entities[i], i);
    int visited = 0;
    world.ForEach<Body, Transform>([&](Entity e, Body& body, Transform& t) {
        CHECK(body.id == t.x && e == entities[t.x]);
        if (t.x % 2) CHECK(&body == addresses[t.x]);
        ++visited;
    });
    CHECK(visited == 2048);
    world.Destroy(entities[0]);
    CHECK(Body::live == 2047 && &world.Get<Body>(entities.back()) == addresses.back());
    world.ClearAll();
    CHECK(Body::live == 0);
}
} // namespace
