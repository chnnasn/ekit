// Multi-TU ODR verification - Translation Unit B.
// Includes all public ekit headers independently from Translation Unit A.

#include "multi_tu_common.hpp"

#include <cstddef>

namespace ekit_multi_tu {

namespace {

struct TuBMoveSystem {
    using Reads = ekit::TypeList<SharedVelocity>;
    using Writes = ekit::TypeList<SharedPosition>;
    using ReadResources = ekit::TypeList<SharedConfig>;

    std::size_t* moved_out = nullptr;

    void Execute(ekit::World& world) {
        const float dt = world.GetResource<SharedConfig>().dt;
        world.Query<SharedPosition, SharedVelocity>()
            .WithTag<SharedActiveTag>()
            .ForEach([&](SharedPosition& p, const SharedVelocity& v) {
                p.x += v.vx * dt;
                p.y += v.vy * dt;
                if (moved_out) {
                    ++(*moved_out);
                }
            });
    }
};

static_assert(ekit::Component<SharedPosition>);
static_assert(ekit::DenseComponent<SharedPosition>);
static_assert(ekit::SparseComponent<SharedLabel>);
static_assert(ekit::TagComponent<SharedActiveTag>);
static_assert(ekit::ResourceType<SharedConfig>);
static_assert(ekit::SystemType<TuBMoveSystem>);

} // namespace

TuBResult RunFromTuB(ekit::World& world) {
    TuBResult res;
    res.pos_id = ekit::ComponentTypeIdOf<SharedPosition>();
    res.vel_id = ekit::ComponentTypeIdOf<SharedVelocity>();
    res.label_id = ekit::ComponentTypeIdOf<SharedLabel>();
    res.config_id = ekit::ResourceTypeIdOf<SharedConfig>();
    res.version = ekit::GetVersion();
    res.assert_fail_fn = &ekit::detail::AssertFail;

    ekit::Scheduler scheduler(1);
    scheduler.AddSystem(TuBMoveSystem{&res.moved_count});
    scheduler.RunSingleThreaded(world);

    ekit::CommandBuffer cmd(world);
    cmd.Playback();

    const auto report = ekit::WorldValidator::Validate(world);
    res.validator_ok = report.ok;

    ekit::SchedulerProfile profile;
    profile.frames = 1;
    profile.total_frame_ms = 0.25;
    profile.systems.push_back(ekit::SystemProfileEntry{"TuBMoveSystem", 0.25, 0.25, 0.25, 1, 0});
    res.profile_len = profile.FormatTable().size();

    ekit::QueryExplainPlan plan;
    plan.required = {"SharedPosition", "SharedVelocity"};
    plan.driver = "ArchetypeScan";
    (void)plan.Format();

    return res;
}

} // namespace ekit_multi_tu
