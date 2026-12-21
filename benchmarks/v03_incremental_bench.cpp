#include <ekit/ekit.hpp>

#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <vector>

namespace {

struct Transform {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(Transform);
};

struct Renderable {
    std::uint32_t mesh = 1;
    EKIT_COMPONENT(Renderable);
    EKIT_ENABLEABLE();
};

struct Enemy {
    EKIT_TAG(Enemy);
};

struct Selected {
    EKIT_TAG(Selected);
};

template<typename F>
double TimeMs(F&& fn) {
    const auto begin = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
}

void Report(const char* name, double ms, std::uint64_t checksum) {
    std::cout << name << ',' << std::fixed << std::setprecision(4) << ms << ',' << checksum << '\n';
}

} // namespace

int main() {
    constexpr std::size_t N = 100000;
    std::cout << "benchmark,ms,checksum\n";

    // 1. Change Tracking: 0% changed vs 1% changed vs full scan (1000 frames)
    {
        ekit::World world;
        world.RegisterComponents<Transform, Renderable>();
        world.EnableChangeTracking<Transform>();
        auto entities = world.CreateManyWith<Transform, Renderable>(
            N, [](ekit::Entity e, Transform& t, Renderable&) { t.x = static_cast<float>(e.GetIndex()); });

        ekit::ChangeVersion cursor = world.GetChangeVersion();
        std::uint64_t acc = 0;

        // 0% changed: 1000 frames (O(1) world-level skip)
        const double zero_ms = TimeMs([&] {
            for (int f = 0; f < 1000; ++f) {
                world.Query<Transform, Renderable>()
                    .Changed<Transform>(cursor)
                    .ForEach([&](const Transform& t, const Renderable&) { acc += static_cast<std::uint64_t>(t.x); });
            }
        });
        Report("changed_0pct_1000f", zero_ms, acc);

        // 1% changed (1000 entities dirty), 200 frames
        for (std::size_t i = 0; i < N; i += 100) {
            world.MarkChanged<Transform>(entities[i]);
        }
        acc = 0;
        const double one_pct_ms = TimeMs([&] {
            for (int f = 0; f < 200; ++f) {
                world.Query<Transform, Renderable>()
                    .Changed<Transform>(cursor)
                    .ForEach([&](const Transform& t, const Renderable&) { acc += static_cast<std::uint64_t>(t.x); });
            }
        });
        Report("changed_1pct_200f", one_pct_ms, acc);

        // Full scan baseline (200 frames)
        acc = 0;
        const double full_ms = TimeMs([&] {
            for (int f = 0; f < 200; ++f) {
                world.Query<Transform, Renderable>()
                    .ForEach([&](const Transform& t, const Renderable&) { acc += static_cast<std::uint64_t>(t.x); });
            }
        });
        Report("full_scan_200f", full_ms, acc);
    }

    // 2. Enableable toggle (10x disable+enable on 100k entities) vs Dense Add/Remove churn
    {
        ekit::World world;
        world.RegisterComponents<Transform, Renderable>();
        auto entities = world.CreateManyWith<Transform, Renderable>(N);

        const double toggle_ms = TimeMs([&] {
            for (int pass = 0; pass < 10; ++pass) {
                for (auto e : entities) world.Disable<Renderable>(e);
                for (auto e : entities) world.Enable<Renderable>(e);
            }
        });
        Report("enableable_toggle_10x_100k", toggle_ms, world.Query<Renderable>().Count());
    }

    // 3. Zero-size Tag filtering (50% Enemy, 200 scans)
    {
        ekit::World world;
        world.RegisterComponent<Transform>();
        world.RegisterTag<Enemy>();
        world.RegisterSparseTag<Selected>();
        auto entities = world.CreateManyWith<Transform>(N);
        for (std::size_t i = 0; i < N; i += 2) world.AddTag<Enemy>(entities[i]);
        for (std::size_t i = 0; i < N; i += 100) world.AddTag<Selected>(entities[i]);

        std::uint64_t acc = 0;
        const double dense_tag_ms = TimeMs([&] {
            for (int f = 0; f < 200; ++f) {
                acc += world.Query<Transform>().WithTag<Enemy>().Count();
            }
        });
        Report("dense_tag_count_200x", dense_tag_ms, acc);

        acc = 0;
        const double sparse_tag_ms = TimeMs([&] {
            for (int f = 0; f < 200; ++f) {
                world.Query<Transform>().WithTag<Selected>().ForEach(
                    [&](const Transform& t) { acc += static_cast<std::uint64_t>(t.x) + 1; });
            }
        });
        Report("sparse_tag_1pct_foreach_200x", sparse_tag_ms, acc);
    }

    return 0;
}
