#include <ekit/ekit.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

struct Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(Position);
};

struct Velocity {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(Velocity);
};

struct Health {
    std::int32_t hp = 100;
    EKIT_COMPONENT(Health);
};

struct Selected {
    std::uint32_t mask = 1;
    EKIT_COMPONENT(Selected);
};

struct TagA {
    std::uint8_t v = 1;
    EKIT_COMPONENT(TagA);
};

struct TagB {
    std::uint8_t v = 2;
    EKIT_COMPONENT(TagB);
};

struct BenchEvent {
    std::uint64_t value = 0;
};

struct ChainSystemPos {
    using Writes = ekit::TypeList<Position>;
    std::uint64_t* counter = nullptr;
    void Execute(ekit::World&) { ++(*counter); }
};

struct ChainSystemVel {
    using Reads = ekit::TypeList<Position>;
    using Writes = ekit::TypeList<Velocity>;
    std::uint64_t* counter = nullptr;
    void Execute(ekit::World&) { ++(*counter); }
};

struct WriterSystem {
    using Writes = ekit::TypeList<Position>;
    std::uint64_t* counter = nullptr;
    void Execute(ekit::World&) { ++(*counter); }
};

struct ReaderSystem {
    using Reads = ekit::TypeList<Position>;
    std::uint64_t* counter = nullptr;
    void Execute(ekit::World&) { ++(*counter); }
};

template<typename F>
double TimeMs(F&& fn) {
    const auto begin = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
}

void Report(int run, const char* category, const char* name, double ms, std::uint64_t checksum) {
    std::cout << run << ',' << category << ',' << name << ','
              << std::fixed << std::setprecision(4) << ms << ',' << checksum << '\n';
}

} // namespace

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::stoi(argv[1]) : 6; // run 0 = warmup, runs 1..5 = measured
    constexpr std::size_t N = 100000;

    std::cout << "run,category,benchmark,ms,checksum\n";

    for (int run = 0; run < runs; ++run) {
        // 1. Entity create / destroy / recycle (scalar baseline)
        {
            ekit::World world;
            std::vector<ekit::Entity> entities;
            entities.reserve(N);
            const double create_ms = TimeMs([&] {
                for (std::size_t i = 0; i < N; ++i) {
                    entities.push_back(world.Create());
                }
            });
            Report(run, "entity", "create_100k_scalar", create_ms, world.GetAliveEntityCount());

            const double destroy_ms = TimeMs([&] {
                for (auto e : entities) world.Destroy(e);
            });
            Report(run, "entity", "destroy_100k_scalar", destroy_ms, world.GetAliveEntityCount());

            entities.clear();
            const double recycle_ms = TimeMs([&] {
                for (std::size_t i = 0; i < N; ++i) {
                    entities.push_back(world.Create());
                }
            });
            Report(run, "entity", "recycle_100k_scalar", recycle_ms, world.GetAliveEntityCount());
        }

        // 2. Dense archetype multi-add (Empty -> Pos -> Vel -> Health)
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity, Health>();
            world.ReserveEntities(N);
            std::vector<ekit::Entity> entities;
            entities.reserve(N);
            const double ms = TimeMs([&] {
                for (std::size_t i = 0; i < N; ++i) {
                    auto e = world.Create();
                    entities.push_back(e);
                    world.Add<Position>(e, static_cast<float>(i), 1.f);
                    world.Add<Velocity>(e, 1.f, 0.5f);
                    world.Add<Health>(e, 100);
                }
            });
            Report(run, "storage", "dense_add_3_steps_100k", ms, world.Count<Position, Velocity, Health>());

            const double remove_ms = TimeMs([&] {
                for (auto e : entities) {
                    world.Remove<Velocity>(e);
                }
            });
            Report(run, "storage", "dense_remove_1_100k", remove_ms, world.Count<Position, Health>());
        }

        // 3. Sparse ClearComponent (1% coverage = 1000 out of 100k entities, repeated 200x)
        {
            ekit::World world;
            world.RegisterSparseComponent<Selected>();
            world.ReserveEntities(N);
            std::vector<ekit::Entity> entities;
            entities.reserve(N);
            for (std::size_t i = 0; i < N; ++i) {
                entities.push_back(world.Create());
            }
            std::uint64_t cleared = 0;
            const double ms = TimeMs([&] {
                for (int iter = 0; iter < 200; ++iter) {
                    for (std::size_t i = 0; i < N; i += 100) {
                        world.Add<Selected>(entities[i], static_cast<std::uint32_t>(iter));
                    }
                    cleared += world.GetSparseStorage<Selected>().Size();
                    world.ClearComponent<Selected>();
                }
            });
            Report(run, "sparse", "clear_1pct_200x", ms, cleared);
        }

        // 4. Query Count, Fresh ForEach, Cached ForEach, ToEntities
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity, TagA, TagB>();
            world.RegisterSparseComponent<Selected>();
            world.ReserveEntities(N);
            for (std::size_t i = 0; i < N; ++i) {
                auto e = world.Create();
                world.Add<Position>(e, static_cast<float>(i), 2.f);
                world.Add<Velocity>(e, 1.f, 0.f);
                if (i % 100 == 0) world.Add<Selected>(e, 1u);
                if (i % 2 == 0) world.Add<TagA>(e);
                if (i % 3 == 0) world.Add<TagB>(e);
            }

            std::uint64_t acc = 0;
            const double count_dense_ms = TimeMs([&] {
                for (int i = 0; i < 1000; ++i) {
                    acc += world.Query<Position, Velocity>().Count();
                }
            });
            Report(run, "query", "count_dense_pair_1000x", count_dense_ms, acc);

            acc = 0;
            const double count_sparse_ms = TimeMs([&] {
                for (int i = 0; i < 10000; ++i) {
                    acc += world.Query<Selected>().Count();
                }
            });
            Report(run, "query", "count_sparse_single_10000x", count_sparse_ms, acc);

            acc = 0;
            const double fresh_ms = TimeMs([&] {
                for (int i = 0; i < 200; ++i) {
                    world.Query<Position, Velocity>().ForEach([](Position& p, Velocity& v) {
                        p.x += v.vx;
                    });
                }
                world.Query<Position>().ForEach([&](const Position& p) { acc += static_cast<std::uint64_t>(p.x); });
            });
            Report(run, "query", "fresh_foreach_dense_200x", fresh_ms, acc);

            acc = 0;
            const double to_entities_ms = TimeMs([&] {
                for (int i = 0; i < 50; ++i) {
                    auto snap = world.Query<Position, Velocity>().ToEntities();
                    acc += snap.size();
                }
            });
            Report(run, "query", "to_entities_dense_50x", to_entities_ms, acc);
        }

        // 5. EventBus subscribe / unsubscribe churn
        {
            ekit::World world;
            std::uint64_t sum = 0;
            const double ms = TimeMs([&] {
                for (std::size_t i = 0; i < 50000; ++i) {
                    auto sub = world.Subscribe<BenchEvent>([&](const BenchEvent& ev) { sum += ev.value; });
                    if ((i & 1023) == 0) world.Emit<BenchEvent>(1ull);
                    sub.Unsubscribe();
                }
            });
            Report(run, "events", "subscribe_unsubscribe_50k", ms, sum);
        }

        // 6. Scheduler graph build (100 shared writers) & cached serial run (100 systems x 5000 runs)
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity>();
            std::uint64_t counter = 0;

            const double build_ms = TimeMs([&] {
                for (int iter = 0; iter < 5; ++iter) {
                    ekit::Scheduler scheduler(1);
                    for (int s = 0; s < 100; ++s) {
                        scheduler.AddSystem(WriterSystem{&counter});
                    }
                    scheduler.AddSystem(ReaderSystem{&counter});
                    scheduler.RunSingleThreaded(world);
                }
            });
            Report(run, "scheduler", "build_100_shared_writers_5x", build_ms, counter);

            ekit::Scheduler cached(1);
            counter = 0;
            for (int s = 0; s < 100; ++s) {
                cached.AddSystem(WriterSystem{&counter});
            }
            cached.RunSingleThreaded(world); // warm graph
            counter = 0;
            const double serial_ms = TimeMs([&] {
                for (int iter = 0; iter < 5000; ++iter) {
                    cached.RunSingleThreaded(world);
                }
            });
            Report(run, "scheduler", "run_serial_100sys_5000x", serial_ms, counter);
        }
    }

    return 0;
}
