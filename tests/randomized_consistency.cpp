#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace {

using ekit::CommandBuffer;
using ekit::Entity;
using ekit::World;

struct RPos {
    int x = 0;
    int y = 0;
    EKIT_COMPONENT(RPos);
};

struct RVel {
    int vx = 1;
    int vy = 2;
    EKIT_COMPONENT(RVel);
};

struct RTag {
    std::uint8_t flag = 1;
    EKIT_COMPONENT(RTag);
};

struct RLabel {
    std::string text;
    EKIT_COMPONENT(RLabel);
};

struct RScore {
    int points = 0;
    EKIT_COMPONENT(RScore);
};

struct RAnchor {
    EKIT_STABLE_SPARSE_COMPONENT(RAnchor);
    int id = 0;
    explicit RAnchor(int v = 0) : id(v) {}
    RAnchor(const RAnchor&) = delete;
    RAnchor& operator=(const RAnchor&) = delete;
};

struct RefEntity {
    std::optional<RPos> pos;
    std::optional<RVel> vel;
    std::optional<RTag> tag;
    std::optional<std::string> label;
    std::optional<int> score;
    std::optional<int> anchor;
    std::string name;
};

void VerifyEquivalence(const World& world, const std::map<Entity, RefEntity>& ref,
                       const std::vector<Entity>& dead_samples) {
    CHECK_EQ(world.GetAliveEntityCount(), ref.size());

    for (Entity dead : dead_samples) {
        CHECK(!world.IsAlive(dead));
        CHECK(!world.Has<RPos>(dead));
        CHECK(!world.Has<RLabel>(dead));
    }

    std::size_t expected_pos_vel = 0;
    std::size_t expected_pos_not_tag = 0;
    std::size_t expected_any_vel_score = 0;
    std::size_t expected_anchor = 0;
    std::int64_t expected_pos_sum = 0;

    for (const auto& [e, r] : ref) {
        CHECK(world.IsAlive(e));
        CHECK(world.GetEntity(e.GetIndex()) == e);
        CHECK(world.GetName(e) == r.name);
        if (!r.name.empty()) {
            CHECK(world.Find(r.name) == e);
        }

        CHECK_EQ(world.Has<RPos>(e), r.pos.has_value());
        CHECK_EQ(world.Has<RVel>(e), r.vel.has_value());
        CHECK_EQ(world.Has<RTag>(e), r.tag.has_value());
        CHECK_EQ(world.Has<RLabel>(e), r.label.has_value());
        CHECK_EQ(world.Has<RScore>(e), r.score.has_value());
        CHECK_EQ(world.Has<RAnchor>(e), r.anchor.has_value());

        if (r.pos) {
            CHECK_EQ(world.Get<RPos>(e).x, r.pos->x);
            CHECK_EQ(world.Get<RPos>(e).y, r.pos->y);
            expected_pos_sum += r.pos->x;
            if (r.vel) ++expected_pos_vel;
            if (!r.tag) ++expected_pos_not_tag;
            if (r.vel || r.score) ++expected_any_vel_score;
        }
        if (r.vel) CHECK_EQ(world.Get<RVel>(e).vx, r.vel->vx);
        if (r.label) CHECK(world.Get<RLabel>(e).text == *r.label);
        if (r.score) CHECK_EQ(world.Get<RScore>(e).points, *r.score);
        if (r.anchor) {
            CHECK_EQ(world.Get<RAnchor>(e).id, *r.anchor);
            ++expected_anchor;
        }
    }

    CHECK_EQ((world.Query<RPos, RVel>().Count()), expected_pos_vel);
    CHECK_EQ((world.Query<RPos, RVel>().Any()), expected_pos_vel > 0);
    CHECK_EQ((world.Query<RPos>().Without<RTag>().Count()), expected_pos_not_tag);
    CHECK_EQ((world.Query<RPos>().WithAny<RVel, RScore>().Count()), expected_any_vel_score);
    CHECK_EQ(world.Query<RAnchor>().Count(), expected_anchor);

    const std::int64_t actual_sum =
        world.Query<RPos>().Sum([](const RPos& p) { return static_cast<std::int64_t>(p.x); });
    CHECK_EQ(actual_sum, expected_pos_sum);

    // Check ToEntities + CopyEntitiesTo + Skip/Take consistency.
    auto snap = world.Query<RPos>().WithAny<RVel, RScore>().ToEntities();
    CHECK_EQ(snap.size(), expected_any_vel_score);
    std::vector<Entity> reused;
    world.Query<RPos>().WithAny<RVel, RScore>().CopyEntitiesTo(reused);
    CHECK(reused == snap);

    if (expected_pos_vel >= 3) {
        CHECK_EQ((world.Query<RPos, RVel>().Skip(1).Take(2).Count()), 2u);
        CHECK((world.Query<RPos, RVel>().FirstOrNull() != Entity::Null));
    }
}

void RunRandomizedSeed(std::uint32_t seed, std::size_t operations) {
    World world;
    world.RegisterComponents<RPos, RVel, RTag>();
    world.RegisterSparseComponents<RLabel, RScore, RAnchor>();

    std::map<Entity, RefEntity> ref;
    std::vector<Entity> live;
    std::vector<Entity> dead_samples;
    std::map<Entity, const RAnchor*> anchor_ptrs;

    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> op_dist(0, 17);
    std::uniform_int_distribution<int> val_dist(-1000, 1000);

    auto pick_live = [&]() -> Entity {
        std::uniform_int_distribution<std::size_t> d(0, live.size() - 1);
        return live[d(rng)];
    };

    auto remove_from_live = [&](Entity e) {
        auto it = std::find(live.begin(), live.end(), e);
        if (it != live.end()) {
            *it = live.back();
            live.pop_back();
        }
        anchor_ptrs.erase(e);
        if (dead_samples.size() < 64) dead_samples.push_back(e);
    };

    for (std::size_t step = 0; step < operations; ++step) {
        const int op = live.empty() ? 0 : op_dist(rng);

        if (op == 0) {
            // Create scalar
            if (live.size() < 400) {
                Entity e = world.Create();
                live.push_back(e);
                ref[e] = RefEntity{};
            }
        } else if (op == 1) {
            // CreateMany
            if (live.size() < 380) {
                auto created = world.CreateMany(5);
                for (Entity e : created) {
                    live.push_back(e);
                    ref[e] = RefEntity{};
                }
            }
        } else if (op == 2) {
            // CreateWith mixed dense + sparse
            if (live.size() < 400) {
                const int x = val_dist(rng);
                const int sc = val_dist(rng);
                Entity e = world.CreateWith(RPos{x, x + 1}, RScore{sc});
                live.push_back(e);
                RefEntity r;
                r.pos = RPos{x, x + 1};
                r.score = sc;
                ref[e] = std::move(r);
            }
        } else if (op == 3) {
            // Destroy scalar
            Entity e = pick_live();
            world.Destroy(e);
            ref.erase(e);
            remove_from_live(e);
        } else if (op == 4) {
            // DestroyMany
            const std::size_t k = (std::min)(live.size(), std::size_t{4});
            std::vector<Entity> batch;
            batch.reserve(k);
            for (std::size_t i = 0; i < k; ++i) {
                Entity e = pick_live();
                batch.push_back(e);
                ref.erase(e);
                remove_from_live(e);
            }
            world.DestroyMany(batch);
        } else if (op == 5) {
            // Set dense Pos
            Entity e = pick_live();
            const int x = val_dist(rng);
            const int y = val_dist(rng);
            world.Set<RPos>(e, x, y);
            ref[e].pos = RPos{x, y};
        } else if (op == 6) {
            // Add or Remove dense Vel
            Entity e = pick_live();
            if (ref[e].vel) {
                CHECK(world.Remove<RVel>(e));
                ref[e].vel.reset();
            } else {
                const int vx = val_dist(rng);
                world.Add<RVel>(e, vx, vx * 2);
                ref[e].vel = RVel{vx, vx * 2};
            }
        } else if (op == 7) {
            // Toggle dense Tag
            Entity e = pick_live();
            if (ref[e].tag) {
                world.Remove<RTag>(e);
                ref[e].tag.reset();
            } else {
                world.Add<RTag>(e);
                ref[e].tag = RTag{};
            }
        } else if (op == 8) {
            // Set / Remove sparse Label
            Entity e = pick_live();
            if (ref[e].label && (step % 2 == 0)) {
                world.Remove<RLabel>(e);
                ref[e].label.reset();
            } else {
                std::string s = "lbl_" + std::to_string(step);
                world.Set<RLabel>(e, s);
                ref[e].label = s;
            }
        } else if (op == 9) {
            // Add / Patch / Remove sparse Score
            Entity e = pick_live();
            if (!ref[e].score) {
                const int s = val_dist(rng);
                world.Add<RScore>(e, s);
                ref[e].score = s;
            } else if (step % 3 == 0) {
                world.Remove<RScore>(e);
                ref[e].score.reset();
            } else {
                world.Patch<RScore>(e, [](RScore& sc) { sc.points += 5; });
                *ref[e].score += 5;
            }
        } else if (op == 10) {
            // Add / Remove StableSparse Anchor & check pointer stability!
            Entity e = pick_live();
            if (ref[e].anchor) {
                CHECK(&world.Get<RAnchor>(e) == anchor_ptrs[e]);
                world.Remove<RAnchor>(e);
                ref[e].anchor.reset();
                anchor_ptrs.erase(e);
            } else {
                const int id = val_dist(rng);
                auto& a = world.Add<RAnchor>(e, id);
                ref[e].anchor = id;
                anchor_ptrs[e] = &a;
            }
        } else if (op == 11) {
            // AddRange (when neither Pos nor Vel nor Label exists)
            Entity e = pick_live();
            if (!ref[e].pos && !ref[e].vel && !ref[e].label) {
                const int x = val_dist(rng);
                world.AddRange(e, RPos{x, 0}, RVel{1, 1}, RLabel{"rng"});
                ref[e].pos = RPos{x, 0};
                ref[e].vel = RVel{1, 1};
                ref[e].label = "rng";
            }
        } else if (op == 12) {
            // RemoveRange
            Entity e = pick_live();
            std::size_t expected =
                (ref[e].vel.has_value() ? 1u : 0u) + (ref[e].score.has_value() ? 1u : 0u);
            const std::size_t actual = world.RemoveRange<RVel, RScore>(e);
            CHECK_EQ(actual, expected);
            ref[e].vel.reset();
            ref[e].score.reset();
        } else if (op == 13) {
            // CommandBuffer batch (deferred create + set + patch + destroy)
            CommandBuffer cmd(world);
            auto d = cmd.Create();
            const int x = val_dist(rng);
            cmd.Add<RPos>(d, x, 9);
            cmd.Set<RScore>(d, 42);
            Entity victim = pick_live();
            cmd.Patch<RPos>(victim, [](RPos& p) { p.x += 3; });
            cmd.Playback();

            Entity real = cmd.Resolve(d);
            CHECK(world.IsAlive(real));
            live.push_back(real);
            RefEntity r;
            r.pos = RPos{x, 9};
            r.score = 42;
            ref[real] = std::move(r);
            if (ref[victim].pos) {
                ref[victim].pos->x += 3;
            }
        } else if (op == 14) {
            // ClearComponent on sparse Score occasionally
            if (step % 97 == 0) {
                world.ClearComponent<RScore>();
                for (auto& [e, r] : ref) r.score.reset();
            }
        } else if (op == 15) {
            // ClearComponent on dense Tag occasionally
            if (step % 113 == 0) {
                world.ClearComponent<RTag>();
                for (auto& [e, r] : ref) r.tag.reset();
            }
        } else if (op == 16) {
            // SetName
            Entity e = pick_live();
            std::string nm = "ent_" + std::to_string(step % 30);
            for (auto& [oe, r] : ref) {
                if (r.name == nm) r.name.clear();
            }
            world.SetName(e, nm);
            ref[e].name = nm;
        } else if (op == 17) {
            // Verify every live StableSparse anchor address never moved!
            for (const auto& [e, ptr] : anchor_ptrs) {
                CHECK(&world.Get<RAnchor>(e) == ptr);
            }
        }

        if (step % 2500 == 0) {
            VerifyEquivalence(world, ref, dead_samples);
        }
    }

    VerifyEquivalence(world, ref, dead_samples);
}

TEST(v02_randomized_ecs_consistency_multi_seed) {
    // 3 independent seeds x 35,000 operations = 105,000 randomized operations.
    RunRandomizedSeed(20260101u, 35000);
    RunRandomizedSeed(20260202u, 35000);
    RunRandomizedSeed(20260303u, 35000);
}

} // namespace
