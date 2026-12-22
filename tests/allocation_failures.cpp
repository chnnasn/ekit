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
    int& fail_after;
    void Execute(ekit::World&) {
        if (fail_after >= 0) {
            allocations_before_failure = fail_after;
        }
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
    // Use a cold Scheduler (graph initialized, RunState/ready/ThreadPool fresh)
    // so successor dispatch deterministically forces allocations even with
    // steady-state RunState reuse and small-buffer std::function.
    for (int target_fail : {0, 2}) {
        int fail_after = target_fail;
        std::atomic<int> visits{0};
        ekit::Scheduler scheduler(2);
        scheduler.AddSystem(Producer{fail_after});
        for (int i = 0; i < 256; ++i) scheduler.AddSystem(Consumer{visits});
        scheduler.Initialize(world);
        CHECK_THROWS_AS(scheduler.Run(world), std::bad_alloc);
        fail_after = -1;
        visits.store(0);
        scheduler.Run(world);
        CHECK(visits == 256);
    }
}

TEST(scheduler_recovers_from_caller_allocation_failure) {
    ekit::World world;
    world.RegisterComponent<Value>();
    ekit::ThreadPool pool(2);
    int failures = 0;
    bool reached_success = false;
    // Steady-state Scheduler::Run reuses RunState, ready, and scratch buffers
    // with zero allocations after warmup. Use a fresh Scheduler per fault point
    // (graph initialized, RunState/ready/indegree buffers cold) to test every
    // caller-side allocation failure, rollback, draining, and recovery path.
    for (int fail_after = 0; fail_after < 128; ++fail_after) {
        ekit::Scheduler scheduler(pool);
        std::atomic<int> visits{0};
        for (int i = 0; i < 32; ++i) scheduler.AddSystem(Consumer{visits});
        scheduler.Initialize(world);
        allocations_before_failure = fail_after;
        bool failed = false;
        try {
            scheduler.Run(world);
        } catch (const std::bad_alloc&) {
            ++failures;
            failed = true;
        }
        allocations_before_failure = -1;
        visits.store(0);
        scheduler.Run(world);
        CHECK(visits == 32);
        if (!failed) {
            reached_success = true;
            break;
        }
    }
    CHECK(failures > 0);
    CHECK(reached_success);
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
