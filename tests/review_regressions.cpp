#include <ekit/ekit.hpp>
#include "test_framework.hpp"


namespace {
struct Resource {
    explicit Resource(int n) : value(n) {}
    int value;
    EKIT_COMPONENT(Resource);
};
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

} // namespace
