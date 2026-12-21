// Multi-TU ODR verification - Translation Unit A.
// Includes all public ekit headers and exercises World, Query, Scheduler,
// CommandBuffer, Version, Config, Concepts, and Diagnostics together with
// Translation Unit B to catch missing `inline` ODR violations or cross-TU
// type-id mismatches.

#include "multi_tu_common.hpp"
#include "test_framework.hpp"

#include <cstddef>
#include <string>

namespace {

struct TuASpawnSystem {
    using Writes = ekit::TypeList<ekit_multi_tu::SharedPosition>;
    void Execute(ekit::World& world) {
        ekit::CommandBuffer cmd(world);
        for (int i = 0; i < 4; ++i) {
            auto d = cmd.Create();
            cmd.Add<ekit_multi_tu::SharedPosition>(d, static_cast<float>(i), 0.f);
            cmd.Add<ekit_multi_tu::SharedVelocity>(d, 2.f, 3.f);
            cmd.Add<ekit_multi_tu::SharedLabel>(d, "tu_a_" + std::to_string(i));
            cmd.AddTag<ekit_multi_tu::SharedActiveTag>(d);
        }
        cmd.Playback();
    }
};

TEST(multi_tu_odr_and_shared_type_ids) {
    ekit::World world;
    const auto pos_id = world.RegisterComponent<ekit_multi_tu::SharedPosition>();
    const auto vel_id = world.RegisterComponent<ekit_multi_tu::SharedVelocity>();
    const auto label_id = world.RegisterSparseComponent<ekit_multi_tu::SharedLabel>();
    world.RegisterTag<ekit_multi_tu::SharedActiveTag>();
    world.RegisterResource<ekit_multi_tu::SharedConfig>(2.0f);
    const auto config_id = world.GetResourceTypeId<ekit_multi_tu::SharedConfig>();

    ekit::Scheduler scheduler(1);
    scheduler.AddSystem(TuASpawnSystem{});
    scheduler.RunSingleThreaded(world);

    CHECK_EQ(world.GetAliveEntityCount(), 4u);

    const auto b_res = ekit_multi_tu::RunFromTuB(world);
    CHECK_EQ(b_res.pos_id, pos_id);
    CHECK_EQ(b_res.vel_id, vel_id);
    CHECK_EQ(b_res.label_id, label_id);
    CHECK_EQ(b_res.config_id, config_id);
    CHECK_EQ(b_res.moved_count, 4u);
    CHECK(b_res.validator_ok);
    CHECK(b_res.profile_len > 0u);
    CHECK(b_res.version == ekit::GetVersion());
    CHECK(b_res.assert_fail_fn == &ekit::detail::AssertFail);

    // Verify mutations applied in TU B are visible in TU A.
    std::size_t verified = 0;
    world.Query<ekit_multi_tu::SharedPosition, ekit_multi_tu::SharedLabel>()
        .WithTag<ekit_multi_tu::SharedActiveTag>()
        .ForEach([&](const ekit_multi_tu::SharedPosition& p, const ekit_multi_tu::SharedLabel& lbl) {
            CHECK(p.y == 6.f); // vy=3 * dt=2
            CHECK(!lbl.text.empty());
            ++verified;
        });
    CHECK_EQ(verified, 4u);

    const auto report = ekit::WorldValidator::Validate(world);
    CHECK(report.ok);
    CHECK_EQ(ekit::GetVersion().major, EKIT_VERSION_MAJOR);
    CHECK_EQ(ekit::GetVersion().major, 1);
    CHECK_EQ(ekit::GetVersion().minor, 0);
    CHECK_EQ(ekit::GetVersion().patch, 0);
}

} // namespace

#ifndef EKIT_MULTI_TU_NO_MAIN
int main() {
    return testfw::RunAll();
}
#endif
