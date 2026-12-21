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

struct Producer {
    using Writes = ekit::TypeList<Value>;
    bool& inject;
    void Execute(ekit::World&) {
        if (inject) allocations_before_failure = 0;
    }
};
struct Consumer {
    using Reads = ekit::TypeList<Value>;
    std::atomic<int>& visits;
    void Execute(ekit::World&) { ++visits; }
};

TEST(scheduler_drains_successful_submissions_before_returning) {
    ekit::World world;
    world.RegisterComponent<Value>();
    bool inject = false;
    std::atomic<int> visits{0};
    ekit::Scheduler scheduler(2);
    scheduler.AddSystem(Producer{inject});
    // Queue growth during successor dispatch will allocate even on libraries
    // that can store a submitted lambda inline.
    for (int i = 0; i < 256; ++i) scheduler.AddSystem(Consumer{visits});
    scheduler.Run(world);
    inject = true;
    CHECK_THROWS_AS(scheduler.Run(world), std::bad_alloc);
    inject = false;
    visits.store(0);
    scheduler.Run(world);
    CHECK(visits == 256);
}

TEST(scheduler_recovers_from_caller_allocation_failure) {
    ekit::World world;
    world.RegisterComponent<Value>();
    ekit::Scheduler scheduler(2);
    std::atomic<int> visits{0};
    for (int i = 0; i < 32; ++i) scheduler.AddSystem(Consumer{visits});
    scheduler.Run(world); // warm the graph and pool
    int failures = 0;
    for (int i = 0; i < 16; ++i) {
        allocations_before_failure = i;
        try {
            scheduler.Run(world);
        } catch (const std::bad_alloc&) {
            ++failures;
        }
        allocations_before_failure = -1;
        visits.store(0);
        scheduler.Run(world);
        CHECK(visits == 32);
    }
    CHECK(failures > 0);
}

TEST(create_many_rolls_back_on_allocation_failure) {
    bool reached_success = false;
    for (int fail_after = 0; fail_after < 64; ++fail_after) {
        ekit::World world;
        world.RegisterSparseComponent<Value>();
        allocations_before_failure = fail_after;
        try {
            auto batch = world.CreateMany(256);
            allocations_before_failure = -1;
            CHECK(batch.size() == 256);
            CHECK(world.GetAliveEntityCount() == 256);
            reached_success = true;
            break;
        } catch (const std::bad_alloc&) {
            allocations_before_failure = -1;
        }
        CHECK(world.GetAliveEntityCount() == 0);
        for (const auto& a : world.Archetypes()) {
            CHECK(a->RowCount() == 0);
        }
        auto recovered = world.CreateMany(4);
        CHECK(recovered.size() == 4);
        CHECK(world.GetAliveEntityCount() == 4);
    }
    CHECK(reached_success);
}
} // namespace

int main() { return testfw::RunAll(); }
