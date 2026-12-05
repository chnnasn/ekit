// A separate executable keeps allocation fault injection out of the main suite.
#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <cstdlib>
#include <new>

namespace {
thread_local int allocations_before_failure = -1;
}

void* operator new(std::size_t size) {
    if (allocations_before_failure == 0) {
        allocations_before_failure = -1;
        throw std::bad_alloc();
    }
    if (allocations_before_failure > 0) --allocations_before_failure;
    if (void* data = std::malloc(size ? size : 1)) return data;
    throw std::bad_alloc();
}
void operator delete(void* data) noexcept { std::free(data); }
void operator delete(void* data, std::size_t) noexcept { std::free(data); }

namespace {
struct Value { int value; EKIT_COMPONENT(Value); };

TEST(create_rolls_back_every_failed_allocation) {
    constexpr auto name = "a named entity that requires string allocation";
    for (bool recycled : {false, true}) {
        bool reached_success = false;
        for (int fail_after = 0; fail_after < 128; ++fail_after) {
            ekit::World world;
            world.RegisterSparseComponent<Value>();
            if (recycled) world.Destroy(world.Create());
            allocations_before_failure = fail_after;
            try {
                world.Create(name);
                allocations_before_failure = -1;
                reached_success = true;
                break;
            } catch (const std::bad_alloc&) {
                allocations_before_failure = -1;
            }
            CHECK(world.GetAliveEntityCount() == 0);
            CHECK(world.Find(name) == ekit::Entity::Null);
            for (auto& a : world.Archetypes()) CHECK(a->RowCount() == 0);
            auto fresh = world.Create(name);
            CHECK(fresh.GetIndex() == 1 && fresh.GetGeneration() == (recycled ? 2 : 1));
            CHECK(world.Find(name) == fresh);
            world.Add<Value>(fresh, 42);
            world.Destroy(fresh);
            CHECK(world.Count<Value>() == 0);
        }
        CHECK(reached_success);
    }
}

} // namespace

int main() { return testfw::RunAll(); }
