#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <vector>

namespace {
using ekit::Entity;
using ekit::World;
using ekit::EkitException;

struct Transform { int x; EKIT_COMPONENT(Transform); };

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
