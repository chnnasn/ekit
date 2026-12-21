#include <ekit/ekit.hpp>

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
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
    const int runs = argc > 1 ? std::stoi(argv[1]) : 6;
    constexpr std::size_t N = 100000;

    std::cout << "run,category,benchmark,ms,checksum\n";

    for (int run = 0; run < runs; ++run) {
        // 1. Bulk entity creation & destruction vs scalar
        {
            ekit::World world;
            std::vector<ekit::Entity> entities(N);
            const double create_many_ms = TimeMs([&] {
                world.CreateMany(entities);
            });
            Report(run, "bulk", "create_many_100k", create_many_ms, world.GetAliveEntityCount());

            const double destroy_many_ms = TimeMs([&] {
                world.DestroyMany(entities);
            });
            Report(run, "bulk", "destroy_many_100k", destroy_many_ms, world.GetAliveEntityCount());

            const double recycle_many_ms = TimeMs([&] {
                world.CreateMany(entities);
            });
            Report(run, "bulk", "recycle_many_100k", recycle_many_ms, world.GetAliveEntityCount());
        }

        // 2. CreateManyWith (direct target archetype placement) vs 3-step Add
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity, Health>();
            std::vector<ekit::Entity> entities(N);
            const double ms = TimeMs([&] {
                world.CreateManyWith<Position, Velocity, Health>(
                    entities, [](ekit::Entity e, Position& p, Velocity& v, Health& h) {
                        p.x = static_cast<float>(e.GetIndex());
                        p.y = 1.f;
                        v.vx = 1.f;
                        v.vy = 0.5f;
                        h.hp = 100;
                    });
            });
            Report(run, "bulk", "create_many_with_3_100k", ms, world.Count<Position, Velocity, Health>());
        }

        // 3. AddRange (single dense transition for 3 components)
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity, Health>();
            auto entities = world.CreateMany(N);
            const double ms = TimeMs([&] {
                for (std::size_t i = 0; i < N; ++i) {
                    world.AddRange(entities[i], Position{static_cast<float>(i), 1.f},
                                   Velocity{1.f, 0.5f}, Health{100});
                }
            });
            Report(run, "bulk", "add_range_3_100k", ms, world.Count<Position, Velocity, Health>());
        }

        // 4. CopyEntitiesTo (warm buffer reuse, 50x)
        {
            ekit::World world;
            world.RegisterComponents<Position, Velocity>();
            world.CreateManyWith<Position, Velocity>(N);
            std::vector<ekit::Entity> scratch;
            scratch.reserve(N);
            std::uint64_t acc = 0;
            const double ms = TimeMs([&] {
                for (int i = 0; i < 50; ++i) {
                    world.Query<Position, Velocity>().CopyEntitiesTo(scratch);
                    acc += scratch.size();
                }
            });
            Report(run, "query", "copy_entities_to_50x", ms, acc);
        }

        // 5. CommandBuffer: deferred create + add 10k entities & parallel destroy 50k
        {
            ekit::World world;
            world.RegisterComponents<Position, Health>();
            ekit::CommandBuffer cmd(world);
            const double create_pb_ms = TimeMs([&] {
                for (std::size_t i = 0; i < 10000; ++i) {
                    auto d = cmd.Create();
                    cmd.Add<Position>(d, static_cast<float>(i), 0.f);
                    cmd.Add<Health>(d, 100);
                }
                cmd.Playback();
            });
            Report(run, "commands", "deferred_create_add2_10k", create_pb_ms, world.Count<Position, Health>());

            world.ClearAll();
            world.CreateManyWith<Health>(N, [](ekit::Entity e, Health& h) {
                h.hp = (e.GetIndex() % 2 == 0) ? 0 : 100;
            });
            ekit::ThreadPool pool(4);
            auto writer = cmd.AsParallelWriter();
            const double par_destroy_ms = TimeMs([&] {
                world.Query<Health>().ForEachParallel(pool, [&](ekit::Entity e, const Health& h) {
                    if (h.hp <= 0) writer.Destroy(e);
                });
                cmd.Playback();
            });
            Report(run, "commands", "parallel_destroy_50k_of_100k", par_destroy_ms, world.GetAliveEntityCount());
        }
    }

    return 0;
}
