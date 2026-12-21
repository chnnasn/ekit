// v0.9.0-v1.0.0 End-to-End Engine Integration & Stress Verification Suite
// Exercises realistic TomCat-style engine workflows combining ALL v0.1-v0.8
// features together: WorldConfig, SystemGroups, UpdateBefore/UpdateAfter,
// RequireForUpdate, Lifecycle Hooks, Resources, CommandBuffer::AsParallelWriter,
// Change Tracking, Enableable, Dense/Sparse Tags, DynamicBuffer, Profiling,
// Query::Explain, World::Validate, MemoryStatistics, Prefab Hierarchy,
// ReflectionRegistry, WorldSnapshot/DeltaSnapshot, Chunk Storage + PMR,
// Shared ThreadPool + Nested Parallel Queries + Deferred Events + ReactiveSystem.

#include <ekit/ekit.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace v09_test {

using ekit::Entity;

// ---------------------------------------------------------------------------
// Case 1 Components, Tags, Resources
// ---------------------------------------------------------------------------

struct V9Transform {
    float x = 0.f;
    float y = 0.f;
    float z = 0.f;
    EKIT_COMPONENT(V9Transform);
};

struct V9Velocity {
    float vx = 0.f;
    float vy = 0.f;
    float vz = 0.f;
    EKIT_COMPONENT(V9Velocity);
};

struct V9Health {
    float hp = 100.f;
    float max_hp = 100.f;
    EKIT_COMPONENT(V9Health);
    EKIT_ENABLEABLE();
};

struct V9AgentName {
    std::string label;
    EKIT_COMPONENT(V9AgentName);
};

struct V9Waypoint {
    float x = 0.f;
    float y = 0.f;
};

struct V9ActiveUnitTag {
    EKIT_TAG(V9ActiveUnitTag);
};

struct V9SelectedTag {
    EKIT_TAG(V9SelectedTag);
};

struct V9ProjectileTag {
    EKIT_TAG(V9ProjectileTag);
};

struct V9FrameClock {
    float dt = 0.016f;
    std::uint32_t frame = 0;
    EKIT_RESOURCE(V9FrameClock);
};

struct V9CombatMetrics {
    std::uint32_t spawned_projectiles = 0;
    std::uint32_t killed_units = 0;
    std::uint32_t changed_rendered = 0;
    std::uint32_t selected_ticks = 0;
    EKIT_RESOURCE(V9CombatMetrics);
};

// ---------------------------------------------------------------------------
// Case 2 Components (Prefab Hierarchy + Reflection + Snapshot/Delta)
// ---------------------------------------------------------------------------

struct V9ShipTransform {
    float x = 0.f;
    float y = 0.f;
    float yaw = 0.f;
    EKIT_COMPONENT(V9ShipTransform);
};

struct V9NodeLinks {
    Entity primary = Entity::Null;
    Entity secondary = Entity::Null;
    std::vector<Entity> peers;
    EKIT_COMPONENT(V9NodeLinks);
};

struct V9StableTelemetry {
    std::int32_t channel = 0;
    float signal_strength = 1.0f;
    V9StableTelemetry() = default;
    V9StableTelemetry(std::int32_t ch, float sig) : channel(ch), signal_strength(sig) {}
    V9StableTelemetry(const V9StableTelemetry&) = delete;
    V9StableTelemetry& operator=(const V9StableTelemetry&) = delete;
    V9StableTelemetry(V9StableTelemetry&&) = delete;
    V9StableTelemetry& operator=(V9StableTelemetry&&) = delete;
    EKIT_STABLE_SPARSE_COMPONENT(V9StableTelemetry);
};

struct V9WeaponState {
    float cooldown = 0.5f;
    std::int32_t ammo = 30;
    EKIT_COMPONENT(V9WeaponState);
    EKIT_ENABLEABLE();
};

struct V9EmitWaypoint {
    float ox = 0.f;
    float oy = 0.f;
    std::uint32_t burst_count = 1;
};

// ---------------------------------------------------------------------------
// Case 3 Components (Chunk Storage + PMR Stress)
// ---------------------------------------------------------------------------

struct alignas(128) V9Aligned128 {
    std::uint64_t lanes[16]{};
    EKIT_COMPONENT(V9Aligned128);
};
static_assert(alignof(V9Aligned128) == 128 && sizeof(V9Aligned128) == 128);

struct alignas(64) V9OversizedPayload {
    std::uint64_t id = 0;
    std::byte blob[20032 - sizeof(std::uint64_t)]{};
    EKIT_COMPONENT(V9OversizedPayload);
};
static_assert(sizeof(V9OversizedPayload) > 16384 && alignof(V9OversizedPayload) == 64);

// ---------------------------------------------------------------------------
// Case 4 Components & Events (MT Scheduler + Nested Parallel + Reactive)
// ---------------------------------------------------------------------------

struct V9Energy {
    float current = 10.f;
    EKIT_COMPONENT(V9Energy);
};

struct V9Score {
    std::int64_t points = 0;
    EKIT_COMPONENT(V9Score);
};

struct V9HitEvent {
    Entity target = Entity::Null;
    std::int32_t delta = 0;
};

} // namespace v09_test

// ---------------------------------------------------------------------------
// Traits & Serializers in namespace ekit
// ---------------------------------------------------------------------------

namespace ekit {

template<>
struct ComponentTraits<v09_test::V9NodeLinks> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::RemapEntity;
    static void RemapEntities(v09_test::V9NodeLinks& value, const EntityRemap& remap) {
        value.primary = remap.Map(value.primary);
        value.secondary = remap.Map(value.secondary);
        for (Entity& peer : value.peers) {
            peer = remap.Map(peer);
        }
    }
};

template<>
struct ComponentTraits<v09_test::V9StableTelemetry> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::DeepCopy;
    static v09_test::V9StableTelemetry Clone(const v09_test::V9StableTelemetry& src) {
        return v09_test::V9StableTelemetry(src.channel, src.signal_strength);
    }
};

template<>
struct ComponentSerializer<Parent> {
    static void Serialize(BinaryWriter& writer, const Parent& value) {
        writer.WriteUInt64(value.entity.RawValue());
    }
    static void Deserialize(BinaryReader& reader, Parent& value, SchemaVersion /*ver*/) {
        const std::uint64_t raw = reader.ReadUInt64();
        value.entity = Entity(static_cast<EntityId>(raw & 0xFFFFFFFFull),
                              static_cast<EntityGeneration>(raw >> 32));
    }
    static void Remap(Parent& value, const SnapshotEntityMap& map) {
        value.entity = map.Remap(value.entity);
    }
};

template<>
struct ComponentSerializer<Children> {
    static void Serialize(BinaryWriter& writer, const Children& value) {
        writer.WriteUInt32(static_cast<std::uint32_t>(value.entities.size()));
        for (Entity e : value.entities) {
            writer.WriteUInt64(e.RawValue());
        }
    }
    static void Deserialize(BinaryReader& reader, Children& value, SchemaVersion /*ver*/) {
        const std::uint32_t count = reader.ReadUInt32();
        if (static_cast<std::size_t>(count) > reader.Remaining() / 8u) {
            throw EkitException("ekit: Children count exceeds remaining bytes.");
        }
        value.entities.clear();
        value.entities.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t raw = reader.ReadUInt64();
            value.entities.emplace_back(static_cast<EntityId>(raw & 0xFFFFFFFFull),
                                        static_cast<EntityGeneration>(raw >> 32));
        }
    }
    static void Remap(Children& value, const SnapshotEntityMap& map) {
        for (Entity& e : value.entities) {
            e = map.Remap(e);
        }
    }
};

template<>
struct ComponentSerializer<v09_test::V9NodeLinks> {
    static void Serialize(BinaryWriter& writer, const v09_test::V9NodeLinks& value) {
        writer.WriteUInt64(value.primary.RawValue());
        writer.WriteUInt64(value.secondary.RawValue());
        writer.WriteUInt32(static_cast<std::uint32_t>(value.peers.size()));
        for (Entity e : value.peers) {
            writer.WriteUInt64(e.RawValue());
        }
    }
    static void Deserialize(BinaryReader& reader, v09_test::V9NodeLinks& value, SchemaVersion /*ver*/) {
        const std::uint64_t r1 = reader.ReadUInt64();
        const std::uint64_t r2 = reader.ReadUInt64();
        value.primary = Entity(static_cast<EntityId>(r1 & 0xFFFFFFFFull),
                               static_cast<EntityGeneration>(r1 >> 32));
        value.secondary = Entity(static_cast<EntityId>(r2 & 0xFFFFFFFFull),
                                 static_cast<EntityGeneration>(r2 >> 32));
        const std::uint32_t count = reader.ReadUInt32();
        if (static_cast<std::size_t>(count) > reader.Remaining() / 8u) {
            throw EkitException("ekit: V9NodeLinks peers count exceeds remaining bytes.");
        }
        value.peers.clear();
        value.peers.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t rp = reader.ReadUInt64();
            value.peers.emplace_back(static_cast<EntityId>(rp & 0xFFFFFFFFull),
                                     static_cast<EntityGeneration>(rp >> 32));
        }
    }
    static void Remap(v09_test::V9NodeLinks& value, const SnapshotEntityMap& map) {
        value.primary = map.Remap(value.primary);
        value.secondary = map.Remap(value.secondary);
        for (Entity& e : value.peers) {
            e = map.Remap(e);
        }
    }
};

template<>
struct ComponentSerializer<v09_test::V9StableTelemetry> {
    static void Serialize(BinaryWriter& writer, const v09_test::V9StableTelemetry& value) {
        writer.WriteInt32(value.channel);
        writer.WriteFloat(value.signal_strength);
    }
    static void Deserialize(BinaryReader& reader, v09_test::V9StableTelemetry& value, SchemaVersion /*ver*/) {
        value.channel = reader.ReadInt32();
        value.signal_strength = reader.ReadFloat();
    }
};

template<>
struct ComponentSerializer<DynamicBuffer<v09_test::V9EmitWaypoint, 4>> {
    static void Serialize(BinaryWriter& writer, const DynamicBuffer<v09_test::V9EmitWaypoint, 4>& buf) {
        writer.WriteUInt32(static_cast<std::uint32_t>(buf.Size()));
        for (std::size_t i = 0; i < buf.Size(); ++i) {
            writer.WriteFloat(buf[i].ox);
            writer.WriteFloat(buf[i].oy);
            writer.WriteUInt32(buf[i].burst_count);
        }
    }
    static void Deserialize(BinaryReader& reader, DynamicBuffer<v09_test::V9EmitWaypoint, 4>& buf,
                            SchemaVersion /*ver*/) {
        const std::uint32_t count = reader.ReadUInt32();
        if (static_cast<std::size_t>(count) > reader.Remaining() / 12u) {
            throw EkitException("ekit: DynamicBuffer<V9EmitWaypoint,4> count exceeds remaining bytes.");
        }
        buf.Clear();
        buf.Reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            v09_test::V9EmitWaypoint wp{};
            wp.ox = reader.ReadFloat();
            wp.oy = reader.ReadFloat();
            wp.burst_count = reader.ReadUInt32();
            buf.Add(wp);
        }
    }
};

} // namespace ekit

namespace {

using namespace v09_test;
using ekit::AddBuffer;
using ekit::ChangeVersion;
using ekit::Children;
using ekit::ChunkArchetype;
using ekit::ChunkColumnDesc;
using ekit::ChunkLocation;
using ekit::ChunkPool;
using ekit::ChunkView;
using ekit::CleanupGroup;
using ekit::CloneRegistry;
using ekit::CommandBuffer;
using ekit::CreatePrefab;
using ekit::DeferredEntity;
using ekit::DeltaSnapshot;
using ekit::DenseStorageBackend;
using ekit::DestroyHierarchyPolicy;
using ekit::DynamicBuffer;
using ekit::Entity;
using ekit::GetBuffer;
using ekit::HasBuffer;
using ekit::Hierarchy;
using ekit::InitializationGroup;
using ekit::LateUpdateGroup;
using ekit::LinearScratchResource;
using ekit::MemoryStatistics;
using ekit::ParallelOptions;
using ekit::ParallelScheduleMode;
using ekit::Parent;
using ekit::PrefabTag;
using ekit::PresentationGroup;
using ekit::QueryExplainPlan;
using ekit::ReflectionRegistry;
using ekit::RegisterBuffer;
using ekit::Scheduler;
using ekit::SchedulerProfile;
using ekit::SimulationGroup;
using ekit::SnapshotEntityMap;
using ekit::SnapshotManager;
using ekit::ThreadPool;
using ekit::TrackingMemoryResource;
using ekit::TypeList;
using ekit::ValidationReport;
using ekit::World;
using ekit::WorldConfig;
using ekit::WorldSnapshot;

inline bool IsAlignedPtr(const void* ptr, std::size_t align) noexcept {
    return (reinterpret_cast<std::uintptr_t>(ptr) % align) == 0;
}

// ===========================================================================
// Case 1: Full Game Loop Pipeline End-to-End
// ===========================================================================

struct V9CombatResolveSystem;

struct V9InitClockSystem {
    using WriteResources = TypeList<V9FrameClock>;
    using UpdateInGroup = InitializationGroup;
    std::vector<std::string>* lifecycle_log = nullptr;

    void OnCreate(World&) { lifecycle_log->push_back("Init:OnCreate"); }
    void OnStart(World&) { lifecycle_log->push_back("Init:OnStart"); }
    void OnStop(World&) { lifecycle_log->push_back("Init:OnStop"); }
    void OnDestroy(World&) { lifecycle_log->push_back("Init:OnDestroy"); }

    void Execute(World& world) {
        auto& clock = world.GetResource<V9FrameClock>();
        clock.frame += 1;
    }
};

struct V9MovementSystem {
    using Reads = TypeList<V9Velocity>;
    using Writes = TypeList<V9Transform>;
    using ReadResources = TypeList<V9FrameClock>;
    using UpdateInGroup = SimulationGroup;
    using UpdateBefore = TypeList<V9CombatResolveSystem>;
    std::vector<std::string>* order_log = nullptr;

    void Execute(World& world) {
        order_log->push_back("Move");
        const float dt = world.GetResource<V9FrameClock>().dt;
        world.Query<V9Transform, V9Velocity>()
            .WithTag<V9ActiveUnitTag>()
            .ForEach([&](Entity e, V9Transform& tr, const V9Velocity& vel) {
                tr.x += vel.vx * dt;
                tr.y += vel.vy * dt;
                tr.z += vel.vz * dt;
                world.MarkChanged<V9Transform>(e);
            });
    }
};

struct V9CombatResolveSystem {
    using Reads = TypeList<V9Transform, V9Health>;
    using WriteResources = TypeList<V9CombatMetrics>;
    using UpdateInGroup = SimulationGroup;

    ThreadPool* pool = nullptr;
    CommandBuffer* cmd = nullptr;
    std::vector<std::string>* order_log = nullptr;

    void Execute(World& world) {
        order_log->push_back("Combat");
        auto writer = cmd->AsParallelWriter();
        std::atomic<std::uint32_t> spawns{0};

        world.Query<V9Transform, V9Health>()
            .WithTag<V9ActiveUnitTag>()
            .ForEachParallel(
                *pool,
                [&](Entity e, const V9Transform& tr, const V9Health& h) {
                    if (h.hp <= 0.f) {
                        writer.Disable<V9Health>(e);
                    } else if (tr.x > 0.f) {
                        const DeferredEntity proj = writer.At(e.RawValue()).Create();
                        writer.Add<V9Transform>(proj, tr.x, tr.y, tr.z);
                        writer.AddTag<V9ProjectileTag>(proj);
                        spawns.fetch_add(1, std::memory_order_relaxed);
                    }
                },
                ParallelOptions{16, 64, ParallelScheduleMode::FixedBatch});

        world.GetResource<V9CombatMetrics>().spawned_projectiles += spawns.load(std::memory_order_relaxed);
    }
};

struct V9CommandPlaybackSystem {
    using Writes = TypeList<V9Transform, V9Health>;
    using UpdateInGroup = SimulationGroup;
    using UpdateAfter = TypeList<V9CombatResolveSystem>;
    CommandBuffer* cmd = nullptr;
    std::vector<std::string>* order_log = nullptr;

    void Execute(World& world) {
        order_log->push_back("Playback");
        cmd->Playback(world);
    }
};

struct V9SelectionOverlaySystem {
    using Reads = TypeList<V9Transform>;
    using WriteResources = TypeList<V9CombatMetrics>;
    using UpdateInGroup = PresentationGroup;
    using RequireForUpdate = TypeList<V9SelectedTag>;

    void Execute(World& world) {
        world.GetResource<V9CombatMetrics>().selected_ticks += 1;
    }
};

struct V9RenderSyncSystem {
    using Reads = TypeList<V9Transform, DynamicBuffer<V9Waypoint, 4>>;
    using WriteResources = TypeList<V9CombatMetrics>;
    using UpdateInGroup = PresentationGroup;

    ChangeVersion* cursor = nullptr;
    std::vector<std::string>* order_log = nullptr;

    void Execute(World& world) {
        order_log->push_back("Render");
        const ChangeVersion current = world.GetChangeVersion();
        std::uint32_t rendered = 0;
        world.Query<V9Transform>()
            .WithTag<V9ActiveUnitTag>()
            .Changed<V9Transform>(*cursor)
            .ForEach([&](Entity e, const V9Transform&) {
                if (HasBuffer<V9Waypoint, 4>(world, e)) {
                    const auto& buf = GetBuffer<V9Waypoint, 4>(world, e);
                    if (!buf.Empty()) {
                        ++rendered;
                    }
                }
            });
        *cursor = current;
        world.GetResource<V9CombatMetrics>().changed_rendered += rendered;
    }
};

struct V9CorpseCleanupSystem {
    using Writes = TypeList<V9Health, V9Transform>;
    using WriteResources = TypeList<V9CombatMetrics>;
    using UpdateInGroup = CleanupGroup;

    std::vector<std::string>* lifecycle_log = nullptr;
    std::vector<std::string>* order_log = nullptr;

    void OnCreate(World&) { lifecycle_log->push_back("Cleanup:OnCreate"); }
    void OnStart(World&) { lifecycle_log->push_back("Cleanup:OnStart"); }
    void OnStop(World&) { lifecycle_log->push_back("Cleanup:OnStop"); }
    void OnDestroy(World&) { lifecycle_log->push_back("Cleanup:OnDestroy"); }

    void Execute(World& world) {
        order_log->push_back("Cleanup");
        std::vector<Entity> dead_units =
            world.Query<V9Health>().Disabled<V9Health>().ToEntities();
        for (Entity e : dead_units) {
            world.Destroy(e);
        }
        world.GetResource<V9CombatMetrics>().killed_units +=
            static_cast<std::uint32_t>(dead_units.size());
    }
};

TEST(v09_full_game_loop_pipeline_end_to_end) {
    TrackingMemoryResource tracker;
    WorldConfig cfg{};
    cfg.memory_resource = &tracker;
    cfg.dense_backend = DenseStorageBackend::Chunked;
    cfg.chunk_size_bytes = 16384;
    cfg.chunk_alignment = 64;

    World world(cfg);
    CHECK(world.Config().memory_resource == &tracker);
    CHECK(world.Config().dense_backend == DenseStorageBackend::Chunked);

    world.RegisterComponents<V9Transform, V9Velocity, V9Health>();
    world.RegisterSparseComponent<V9AgentName>();
    world.RegisterTags<V9ActiveUnitTag, V9ProjectileTag>();
    world.RegisterSparseTag<V9SelectedTag>();
    RegisterBuffer<V9Waypoint, 4>(world);
    world.RegisterResource<V9FrameClock>();
    world.RegisterResource<V9CombatMetrics>();

    world.EnableChangeTracking<V9Transform>();
    world.EnableChangeTracking<V9Health>();

    // Populate 64 active units (10 with hp <= 0 to be disabled & cleaned up on frame 1)
    std::vector<Entity> units;
    units.reserve(64);
    for (int i = 0; i < 64; ++i) {
        Entity e = world.Create("unit_" + std::to_string(i));
        world.Add<V9Transform>(e, static_cast<float>(i + 1), 0.f, 0.f);
        world.Add<V9Velocity>(e, 10.f, 0.5f, 0.f);
        world.Add<V9Health>(e, (i < 10) ? 0.f : 100.f, 100.f);
        world.Add<V9AgentName>(e, "Agent_" + std::to_string(i));
        world.AddTag<V9ActiveUnitTag>(e);
        auto& wp = AddBuffer<V9Waypoint, 4>(world, e);
        wp.Add(V9Waypoint{static_cast<float>(i), 1.f});
        wp.Add(V9Waypoint{static_cast<float>(i), 2.f});
        units.push_back(e);
    }

    // Verify Query::Explain() does NOT invoke predicate side-effects.
    int pred_evals = 0;
    const auto inspect_q = world.Query<V9Transform, V9Health>()
                               .WithTag<V9ActiveUnitTag>()
                               .WithoutTag<V9ProjectileTag>()
                               .Where([&](const V9Transform& t, const V9Health& h) {
                                   ++pred_evals;
                                   return t.x > 0.f && h.hp > 0.f;
                               });
    const QueryExplainPlan plan = inspect_q.Explain();
    CHECK_EQ(pred_evals, 0);
    CHECK(plan.has_predicate);
    CHECK(plan.has_enable_filter);
    CHECK_EQ(plan.candidate_entities, 64u);
    CHECK(plan.Format().find("Dense Archetypes") != std::string::npos);

    ThreadPool pool(4);
    CommandBuffer cmd(world);
    ChangeVersion render_cursor = 0;
    std::vector<std::string> lifecycle_log;
    std::vector<std::string> order_log;

    Scheduler sched(pool, ekit::ScheduleOrder::Registration);
    sched.EnableProfiling(true);
    sched.AddGroup<InitializationGroup>()
         .AddGroup<SimulationGroup>()
         .AddGroup<PresentationGroup>()
         .AddGroup<CleanupGroup>();

    // Intentionally register out of order to verify SystemGroup + UpdateBefore/After.
    sched.AddSystem(V9CorpseCleanupSystem{&lifecycle_log, &order_log})
         .AddSystem(V9RenderSyncSystem{&render_cursor, &order_log})
         .AddSystem(V9SelectionOverlaySystem{})
         .AddSystem(V9CommandPlaybackSystem{&cmd, &order_log})
         .AddSystem(V9CombatResolveSystem{&pool, &cmd, &order_log})
         .AddSystem(V9MovementSystem{&order_log})
         .AddSystem(V9InitClockSystem{&lifecycle_log});

    sched.Initialize(world);
    CHECK(lifecycle_log == std::vector<std::string>({
        "Init:OnCreate", "Cleanup:OnCreate", "Init:OnStart", "Cleanup:OnStart"
    }));

    // Frame 1: V9SelectedTag absent -> V9SelectionOverlaySystem skipped; 10 dead units cleaned up, 54 projectiles spawned.
    sched.Run(world);
    CHECK(order_log == std::vector<std::string>({"Move", "Combat", "Playback", "Render", "Cleanup"}));
    CHECK_EQ(world.GetResource<V9FrameClock>().frame, 1u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().killed_units, 10u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().spawned_projectiles, 54u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().changed_rendered, 64u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().selected_ticks, 0u);
    CHECK_EQ(world.Query<V9Transform>().WithTag<V9ProjectileTag>().Count(), 54u);
    CHECK(world.Validate().ok);

    // Frame 2: Add sparse tag V9SelectedTag to a living unit -> gated system runs!
    world.AddTag<V9SelectedTag>(units[20]);
    order_log.clear();
    sched.Run(world);
    CHECK(order_log == std::vector<std::string>({"Move", "Combat", "Playback", "Render", "Cleanup"}));
    CHECK_EQ(world.GetResource<V9FrameClock>().frame, 2u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().selected_ticks, 1u);
    CHECK_EQ(world.GetResource<V9CombatMetrics>().changed_rendered, 64u + 54u);
    CHECK_EQ(world.Query<V9Transform>().WithTag<V9ProjectileTag>().Count(), 108u);
    CHECK(world.Validate().ok);

    // Verify profiling report & memory statistics.
    const SchedulerProfile prof = sched.GetProfile();
    CHECK_EQ(prof.frames, 2u);
    CHECK_EQ(prof.systems.size(), 7u);
    bool found_gated = false;
    for (const auto& s : prof.systems) {
        if (s.name.find("V9SelectionOverlaySystem") != std::string::npos) {
            found_gated = true;
            CHECK_EQ(s.run_count, 1u);
            CHECK_EQ(s.skip_count, 1u);
        }
    }
    CHECK(found_gated);
    CHECK(prof.FormatTable().find("frames=2") != std::string::npos);

    const MemoryStatistics mem = world.GetMemoryStatistics();
    CHECK(mem.entity_memory > 0u);
    CHECK(mem.dense_component_memory > 0u);
    CHECK(mem.sparse_component_memory > 0u);
    CHECK(mem.reserved_memory == mem.TotalCategoryBytes());
    CHECK(mem.used_memory <= mem.reserved_memory);
    CHECK(tracker.CurrentBytes() > 0u);
    CHECK(mem.active_allocations > 0u);
    CHECK_EQ(ekit::GetVersion().Number(), 10000);

    // Verify Stop / Restart / Shutdown lifecycle ordering.
    lifecycle_log.clear();
    sched.Stop(world);
    CHECK(lifecycle_log == std::vector<std::string>({"Cleanup:OnStop", "Init:OnStop"}));

    lifecycle_log.clear();
    sched.Run(world);
    CHECK(lifecycle_log == std::vector<std::string>({"Init:OnStart", "Cleanup:OnStart"}));
    CHECK_EQ(world.GetResource<V9FrameClock>().frame, 3u);
    CHECK(world.Validate().ok);

    lifecycle_log.clear();
    sched.Shutdown(world);
    CHECK(lifecycle_log == std::vector<std::string>({
        "Cleanup:OnStop", "Init:OnStop", "Cleanup:OnDestroy", "Init:OnDestroy"
    }));
}

// ===========================================================================
// Case 2: Prefab Hierarchy + Reflection + Snapshot / Delta Save-Load-Sync
// ===========================================================================

TEST(v09_prefab_hierarchy_reflection_snapshot_delta_sync) {
    auto register_all = [](World& w) {
        Hierarchy::RegisterHierarchy(w);
        w.RegisterComponents<V9ShipTransform, V9WeaponState>();
        w.RegisterSparseComponents<V9NodeLinks, V9StableTelemetry>();
        w.RegisterTags<V9ActiveUnitTag, PrefabTag>();
        RegisterBuffer<V9EmitWaypoint, 4>(w);

        // Enable change tracking on gameplay components (Parent/Children stay full-sync in delta).
        w.EnableChangeTracking<V9ShipTransform>();
        w.EnableChangeTracking<V9WeaponState>();
        w.EnableChangeTracking<V9NodeLinks>();
        w.EnableChangeTracking<V9StableTelemetry>();
        w.EnableChangeTracking<DynamicBuffer<V9EmitWaypoint, 4>>();
    };

    World src;
    register_all(src);

    // Build ReflectionRegistry
    ReflectionRegistry refl;
    refl.Reflect<V9ShipTransform>("v09.ShipTransform")
        .Field("x", &V9ShipTransform::x).Range(-1000.0, 1000.0)
        .Field("y", &V9ShipTransform::y).Range(-1000.0, 1000.0)
        .Field("yaw", &V9ShipTransform::yaw).Range(-360.0, 360.0);
    refl.Reflect<V9WeaponState>("v09.WeaponState")
        .Field("cooldown", &V9WeaponState::cooldown).Range(0.0, 10.0)
        .Field("ammo", &V9WeaponState::ammo).Range(0.0, 999.0);
    refl.Reflect<V9NodeLinks>("v09.NodeLinks");
    refl.Reflect<V9StableTelemetry>("v09.StableTelemetry")
        .Field("channel", &V9StableTelemetry::channel)
        .Field("signal_strength", &V9StableTelemetry::signal_strength);
    refl.Reflect<DynamicBuffer<V9EmitWaypoint, 4>>("v09.EmitWaypoints");
    refl.Reflect<Parent>("v09.Parent");
    refl.Reflect<Children>("v09.Children");
    refl.Reflect<V9ActiveUnitTag>("v09.ActiveUnitTag");
    refl.Reflect<PrefabTag>("v09.PrefabTag");

    // Build CloneRegistry
    CloneRegistry cloner;
    cloner.RegisterCloneables<V9ShipTransform, V9WeaponState, V9NodeLinks, V9StableTelemetry,
                              DynamicBuffer<V9EmitWaypoint, 4>, V9ActiveUnitTag, PrefabTag>();

    // Build SnapshotManager
    SnapshotManager snap_mgr;
    snap_mgr.RegisterSerializable<V9ShipTransform>(refl);
    snap_mgr.RegisterSerializable<V9WeaponState>(refl);
    snap_mgr.RegisterSerializable<V9NodeLinks>(refl);
    snap_mgr.RegisterSerializable<V9StableTelemetry>(refl);
    snap_mgr.RegisterSerializable<DynamicBuffer<V9EmitWaypoint, 4>>(refl);
    snap_mgr.RegisterSerializable<Parent>(refl);
    snap_mgr.RegisterSerializable<Children>(refl);
    snap_mgr.RegisterSerializable<V9ActiveUnitTag>(refl);
    snap_mgr.RegisterSerializable<PrefabTag>(refl);

    // External world entity referenced by prefabs (must NOT be remapped during InstantiateMany,
    // MUST be remapped during Snapshot Restore/Delta!)
    const Entity sun = src.Create("global_sun");
    src.Add<V9ShipTransform>(sun, 0.f, 0.f, 0.f);

    // 3-level Prefab Hierarchy: Root -> Turret -> Emitter
    const Entity prefab_root = CreatePrefab(src);
    src.SetName(prefab_root, "prefab_cruiser");
    src.Add<V9ShipTransform>(prefab_root, 10.f, 20.f, 45.f);
    src.Add<V9StableTelemetry>(prefab_root, 7, 0.95f);
    src.AddTag<V9ActiveUnitTag>(prefab_root);

    const Entity prefab_turret = CreatePrefab(src);
    src.Add<V9ShipTransform>(prefab_turret, 0.f, 2.f, 0.f);
    src.Add<V9WeaponState>(prefab_turret, 0.25f, 120);

    const Entity prefab_emitter = CreatePrefab(src);
    src.Add<V9ShipTransform>(prefab_emitter, 0.f, 0.f, 1.5f);
    auto& emitter_buf = AddBuffer<V9EmitWaypoint, 4>(src, prefab_emitter);
    emitter_buf.Add(V9EmitWaypoint{1.f, 0.f, 3u});
    emitter_buf.Add(V9EmitWaypoint{2.f, 0.5f, 5u});
    emitter_buf.Add(V9EmitWaypoint{3.f, -0.5f, 2u});

    Hierarchy::SetParent(src, prefab_turret, prefab_root);
    Hierarchy::SetParent(src, prefab_emitter, prefab_turret);

    src.Add<V9NodeLinks>(prefab_root, V9NodeLinks{prefab_turret, sun, {prefab_emitter, sun}});
    src.Add<V9NodeLinks>(prefab_turret, V9NodeLinks{prefab_emitter, prefab_root, {}});
    src.Add<V9NodeLinks>(prefab_emitter, V9NodeLinks{prefab_turret, sun, {prefab_root}});

    CHECK(Hierarchy::ValidateHierarchy(src));

    // InstantiateMany(50)
    constexpr std::size_t kInstances = 50;
    const std::vector<Entity> ships = cloner.InstantiateMany(src, prefab_root, kInstances);
    CHECK_EQ(ships.size(), kInstances);
    CHECK_EQ(src.GetAliveEntityCount(), 1u + 3u + kInstances * 3u); // sun + 3 prefab + 150 instances

    // Name a few roots and verify remapping on all 50 instances
    for (std::size_t i = 0; i < kInstances; ++i) {
        const Entity r = ships[i];
        src.SetName(r, "ship_" + std::to_string(i));
        CHECK(!src.HasTag<PrefabTag>(r));
        CHECK(src.HasTag<V9ActiveUnitTag>(r));
        const auto r_kids = Hierarchy::GetChildren(src, r);
        CHECK_EQ(r_kids.size(), 1u);
        const Entity t = r_kids[0];
        CHECK(!src.HasTag<PrefabTag>(t));
        const auto t_kids = Hierarchy::GetChildren(src, t);
        CHECK_EQ(t_kids.size(), 1u);
        const Entity em = t_kids[0];
        CHECK(!src.HasTag<PrefabTag>(em));

        const auto& r_links = src.Get<V9NodeLinks>(r);
        CHECK(r_links.primary == t);
        CHECK(r_links.secondary == sun);
        CHECK_EQ(r_links.peers.size(), 2u);
        CHECK(r_links.peers[0] == em);
        CHECK(r_links.peers[1] == sun);

        const auto& em_buf = GetBuffer<V9EmitWaypoint, 4>(src, em);
        CHECK_EQ(em_buf.Size(), 3u);
        CHECK_EQ(em_buf[1].burst_count, 5u);
    }
    CHECK(Hierarchy::ValidateHierarchy(src));
    CHECK(src.Validate().ok);

    // Edit fields via ReflectionRegistry::InspectEntityMutable -> returning true triggers change tracking!
    const ChangeVersion before_edit = src.GetChangeVersion();
    const Entity edited_ship = ships[5];
    const Entity edited_turret = Hierarchy::GetChildren(src, edited_ship)[0];
    refl.InspectEntityMutable(src, edited_ship, [&](const ekit::ReflectedTypeInfo& info, void* data) -> bool {
        if (info.name == "v09.ShipTransform" && data) {
            CHECK(info.FindProperty("x")->TrySet<float>(data, 250.f));
            CHECK(info.FindProperty("yaw")->TrySet<float>(data, 180.f));
            return true;
        }
        return false; // untouched components must NOT be marked changed
    });
    refl.InspectEntityMutable(src, edited_turret, [&](const ekit::ReflectedTypeInfo& info, void* data) -> bool {
        if (info.name == "v09.WeaponState" && data) {
            // Clamped from 5000 -> 999
            CHECK(info.FindProperty("ammo")->TrySet<std::int32_t>(data, 5000));
            return true;
        }
        return false;
    });
    CHECK(src.DidChange<V9ShipTransform>(edited_ship, before_edit));
    CHECK(!src.DidChange<V9StableTelemetry>(edited_ship, before_edit));
    CHECK(src.DidChange<V9WeaponState>(edited_turret, before_edit));
    CHECK_EQ(src.Get<V9ShipTransform>(edited_ship).x, 250.f);
    CHECK_EQ(src.Get<V9WeaponState>(edited_turret).ammo, 999);

    // Disable weapon on ship[7]'s turret to verify enableable state round-trip
    const Entity disabled_turret = Hierarchy::GetChildren(src, ships[7])[0];
    src.Disable<V9WeaponState>(disabled_turret);

    // Full Snapshot -> Wire Bytes -> Restore into brand-new World dst (with offset slots!)
    const WorldSnapshot full_snap = snap_mgr.CaptureSnapshot(src);
    const ChangeVersion v_snap = src.GetChangeVersion();
    CHECK(full_snap.Validate());
    const std::vector<std::byte> wire = full_snap.ToBytes();
    const WorldSnapshot decoded = WorldSnapshot::FromBytes(wire);
    CHECK(decoded.Validate());

    World dst;
    register_all(dst);
    // Burn 13 dummy slots to guarantee every restored entity handle differs from src!
    for (int i = 0; i < 13; ++i) {
        Entity dummy = dst.Create();
        dst.Add<V9ShipTransform>(dummy, -1.f, -1.f, 0.f);
    }

    SnapshotEntityMap entity_map = snap_mgr.RestoreSnapshot(dst, decoded);
    CHECK_EQ(dst.GetAliveEntityCount(), src.GetAliveEntityCount());
    CHECK(Hierarchy::ValidateHierarchy(dst));
    CHECK(dst.Validate().ok);

    // Verify restored hierarchy, references, DynamicBuffer, StableSparse, Enableable
    const Entity dst_sun = dst.Find("global_sun");
    CHECK(dst.IsAlive(dst_sun));
    CHECK(entity_map.Remap(sun) == dst_sun);

    const Entity dst_ship5 = dst.Find("ship_5");
    CHECK(dst.IsAlive(dst_ship5));
    CHECK_EQ(dst.Get<V9ShipTransform>(dst_ship5).x, 250.f);
    CHECK_EQ(dst.Get<V9ShipTransform>(dst_ship5).yaw, 180.f);
    const Entity dst_turret5 = Hierarchy::GetChildren(dst, dst_ship5)[0];
    const Entity dst_emitter5 = Hierarchy::GetChildren(dst, dst_turret5)[0];
    CHECK_EQ(dst.Get<V9WeaponState>(dst_turret5).ammo, 999);
    CHECK(dst.Get<V9NodeLinks>(dst_ship5).primary == dst_turret5);
    CHECK(dst.Get<V9NodeLinks>(dst_ship5).secondary == dst_sun);
    CHECK(dst.Get<V9NodeLinks>(dst_ship5).peers[0] == dst_emitter5);
    CHECK(dst.Get<V9NodeLinks>(dst_ship5).peers[1] == dst_sun);
    CHECK_EQ((GetBuffer<V9EmitWaypoint, 4>(dst, dst_emitter5).Size()), 3u);
    CHECK_EQ((GetBuffer<V9EmitWaypoint, 4>(dst, dst_emitter5)[2].burst_count), 2u);

    const Entity dst_turret7 = Hierarchy::GetChildren(dst, dst.Find("ship_7"))[0];
    CHECK(!dst.IsEnabled<V9WeaponState>(dst_turret7));

    // Record pointer to StableSparse component in dst BEFORE delta mutations!
    const Entity dst_ship10 = dst.Find("ship_10");
    CHECK(dst.IsAlive(dst_ship10));
    const V9StableTelemetry* stable_ptr_before = &dst.Get<V9StableTelemetry>(dst_ship10);
    CHECK_EQ(stable_ptr_before->channel, 7);

    // Now mutate src for DeltaSnapshot:
    // 1. Update StableSparse on ship_10 in-place via Patch
    src.Patch<V9StableTelemetry>(ships[10], [](V9StableTelemetry& tel) {
        tel.channel = 42;
        tel.signal_strength = 0.25f;
    });
    // 2. Edit ship_10 Transform via ReflectionRegistry
    refl.InspectEntityMutable(src, ships[10], [&](const ekit::ReflectedTypeInfo& info, void* data) -> bool {
        if (info.name == "v09.ShipTransform" && data) {
            CHECK(info.FindProperty("y")->TrySet<float>(data, -333.f));
            return true;
        }
        return false;
    });
    // 3. Clear name on ship_12
    CHECK(src.ClearName(ships[12]));
    // 4. Mutate DynamicBuffer on ship_10's emitter (spill past inline capacity 4!)
    const Entity src_em10 = Hierarchy::GetChildren(src, Hierarchy::GetChildren(src, ships[10])[0])[0];
    src.Patch<DynamicBuffer<V9EmitWaypoint, 4>>(src_em10, [](DynamicBuffer<V9EmitWaypoint, 4>& buf) {
        buf.Add(V9EmitWaypoint{4.f, 4.f, 9u});
        buf.Add(V9EmitWaypoint{5.f, 5.f, 11u});
        buf.Add(V9EmitWaypoint{6.f, 6.f, 13u});
    });
    // 5. Re-enable ship_7 turret weapon
    src.Enable<V9WeaponState>(disabled_turret);
    // 6. Destroy entire 3-node hierarchy of ship_20 and ship_21 (6 entities destroyed)
    Hierarchy::DestroyHierarchy(src, ships[20], DestroyHierarchyPolicy::DestroySubtree);
    Hierarchy::DestroyHierarchy(src, ships[21], DestroyHierarchyPolicy::DestroySubtree);
    // 7. Create a brand-new named scout entity pointing to sun & ship_10
    const Entity scout = src.Create("scout_alpha");
    src.Add<V9ShipTransform>(scout, 77.f, 88.f, 90.f);
    src.Add<V9NodeLinks>(scout, V9NodeLinks{ships[10], sun, {ships[5]}});
    src.AddTag<V9ActiveUnitTag>(scout);

    CHECK(Hierarchy::ValidateHierarchy(src));
    CHECK(src.Validate().ok);

    // CaptureDelta -> ToBytes -> FromBytes -> ApplyDelta
    const DeltaSnapshot delta = snap_mgr.CaptureDelta(src, v_snap);
    CHECK(delta.Validate());
    const std::vector<std::byte> delta_wire = delta.ToBytes();
    const DeltaSnapshot decoded_delta = DeltaSnapshot::FromBytes(delta_wire);
    CHECK(decoded_delta.Validate());

    snap_mgr.ApplyDelta(dst, decoded_delta, entity_map);

    // Verify exact parity & StableSparse pointer stability!
    CHECK_EQ(dst.GetAliveEntityCount(), src.GetAliveEntityCount());
    CHECK(Hierarchy::ValidateHierarchy(dst));
    CHECK(dst.Validate().ok);

    // Pointer stability on EKIT_STABLE_SPARSE_COMPONENT MUST hold across ApplyDelta!
    const V9StableTelemetry* stable_ptr_after = &dst.Get<V9StableTelemetry>(dst_ship10);
    CHECK(stable_ptr_after == stable_ptr_before);
    CHECK_EQ(stable_ptr_after->channel, 42);
    CHECK_EQ(stable_ptr_after->signal_strength, 0.25f);
    CHECK_EQ(dst.Get<V9ShipTransform>(dst_ship10).y, -333.f);

    // Cleared name on ship_12 must be cleared in dst
    CHECK(!dst.Find("ship_12").IsValid());
    const Entity dst_ship12 = entity_map.Remap(ships[12]);
    CHECK(dst.IsAlive(dst_ship12));
    CHECK(dst.GetName(dst_ship12).empty());

    // Destroyed subtrees gone in dst
    CHECK(!dst.Find("ship_20").IsValid());
    CHECK(!dst.Find("ship_21").IsValid());

    // Re-enabled weapon state synced
    CHECK(dst.IsEnabled<V9WeaponState>(dst_turret7));

    // Spilled DynamicBuffer synced on ship_10's emitter
    const Entity dst_em10 = Hierarchy::GetChildren(dst, Hierarchy::GetChildren(dst, dst_ship10)[0])[0];
    const auto& dst_em10_buf = GetBuffer<V9EmitWaypoint, 4>(dst, dst_em10);
    CHECK_EQ(dst_em10_buf.Size(), 6u);
    CHECK(!dst_em10_buf.IsInline());
    CHECK_EQ(dst_em10_buf[5].burst_count, 13u);

    // Newly created scout entity & its remapped cross-entity links synced
    const Entity dst_scout = dst.Find("scout_alpha");
    CHECK(dst.IsAlive(dst_scout));
    CHECK_EQ(dst.Get<V9ShipTransform>(dst_scout).x, 77.f);
    CHECK(dst.Get<V9NodeLinks>(dst_scout).primary == dst_ship10);
    CHECK(dst.Get<V9NodeLinks>(dst_scout).secondary == dst_sun);
    CHECK(dst.Get<V9NodeLinks>(dst_scout).peers[0] == dst_ship5);
}

// ===========================================================================
// Case 3: Chunk Storage + Custom PMR Allocator Stress (20,000 Entities)
// ===========================================================================

TEST(v09_chunk_storage_custom_pmr_allocator_stress) {
    TrackingMemoryResource tracker;
    alignas(64) std::byte scratch_stack[4096]{};

    {
        LinearScratchResource scratch(scratch_stack, sizeof(scratch_stack), &tracker);
        ChunkPool pool(&tracker);

        // 3a. 20,000 entities with regular + over-aligned (128B) + zero-size tag columns
        ChunkArchetype main_arch(
            {ChunkColumnDesc{1, sizeof(V9Transform), alignof(V9Transform)},
             ChunkColumnDesc{2, sizeof(V9Aligned128), alignof(V9Aligned128)},
             ChunkColumnDesc{3, 0, alignof(V9ActiveUnitTag)}},
            16384, &pool);

        constexpr std::uint32_t kTotalEntities = 20000;
        std::unordered_map<Entity, ChunkLocation> locations;
        locations.reserve(kTotalEntities);

        for (std::uint32_t i = 0; i < kTotalEntities; ++i) {
            const Entity e(i + 1, 1);
            const ChunkLocation loc = main_arch.AllocateRow(e);
            V9Transform& tr = main_arch.Get<V9Transform>(loc, 0);
            tr = V9Transform{static_cast<float>(i), static_cast<float>(i) * 0.5f, -1.f};

            V9Aligned128& al = main_arch.Get<V9Aligned128>(loc, 1);
            CHECK(IsAlignedPtr(&al, 128));
            al.lanes[0] = i;
            al.lanes[15] = static_cast<std::uint64_t>(i) * 3ull + 7ull;

            CHECK(main_arch.GetRaw(loc, 2) == nullptr);
            locations.emplace(e, loc);
        }

        CHECK_EQ(main_arch.EntityCount(), std::size_t{kTotalEntities});
        CHECK(main_arch.ChunkCount() > 100u);

        // Verify alignment across every chunk and touch every 10th chunk's Transform column at version 50
        std::size_t touched_chunks = 0;
        main_arch.ForEachChunk([&](ChunkView view) {
            CHECK(IsAlignedPtr(view.Column<V9Aligned128>(1), 128));
            CHECK(view.RawColumn(2) == nullptr);
            if ((view.ChunkIndex() % 10u) == 0u) {
                main_arch.TouchColumnVersion(view.ChunkIndex(), 0, 50);
                ++touched_chunks;
            }
        });

        // Use LinearScratchResource to collect changed chunk indices across 3 simulated frames (reuse after Reset)
        std::size_t steady_allocs_after_frame0 = 0;
        for (int frame = 0; frame < 3; ++frame) {
            scratch.Reset();
            std::pmr::vector<std::uint32_t> changed_chunks(&scratch);
            changed_chunks.reserve(touched_chunks);
            main_arch.ForEachChunkChangedSince(0, 49, [&](ChunkView view) {
                changed_chunks.push_back(view.ChunkIndex());
            });
            CHECK_EQ(changed_chunks.size(), touched_chunks);
            if (frame == 0) {
                steady_allocs_after_frame0 = tracker.TotalAllocations();
            } else {
                // Zero new upstream allocations on steady-state frame reuse!
                CHECK_EQ(tracker.TotalAllocations(), steady_allocs_after_frame0);
            }
        }

        // Cross-chunk SwapRemove 5,000 entities and verify packed invariant + data integrity
        for (std::uint32_t i = 0; i < 5000; ++i) {
            const Entity e(i * 4 + 1, 1); // stride 4 across chunks
            const auto it = locations.find(e);
            CHECK(it != locations.end());
            const ChunkLocation loc = it->second;
            const auto moved = main_arch.SwapRemove(loc);
            locations.erase(it);
            if (moved.has_value()) {
                locations[*moved] = loc;
            }
        }

        CHECK_EQ(main_arch.EntityCount(), std::size_t{15000});
        CHECK_EQ(locations.size(), std::size_t{15000});
        CHECK(pool.PooledCount() > 0u); // freed tail chunks returned to ChunkPool

        for (std::uint32_t c = 0; c + 1 < main_arch.ChunkCount(); ++c) {
            CHECK_EQ(main_arch.ChunkAt(c).Count(), main_arch.EntitiesPerChunk());
        }

        // Spot-check all 15,000 surviving entities
        for (const auto& [e, loc] : locations) {
            CHECK(main_arch.EntityAt(loc) == e);
            const std::uint32_t idx = e.GetIndex() - 1;
            const auto& tr = main_arch.Get<V9Transform>(loc, 0);
            const auto& al = main_arch.Get<V9Aligned128>(loc, 1);
            CHECK_EQ(tr.x, static_cast<float>(idx));
            CHECK_EQ(al.lanes[0], static_cast<std::uint64_t>(idx));
            CHECK_EQ(al.lanes[15], static_cast<std::uint64_t>(idx) * 3ull + 7ull);
        }

        // 3b. Oversized (> 16 KiB) + over-aligned (128B) + tag archetype
        ChunkArchetype oversized_arch(
            {ChunkColumnDesc{10, sizeof(V9OversizedPayload), alignof(V9OversizedPayload)},
             ChunkColumnDesc{11, sizeof(V9Aligned128), alignof(V9Aligned128)},
             ChunkColumnDesc{12, 0, alignof(V9ActiveUnitTag)}},
            16384, &pool);

        CHECK_EQ(oversized_arch.EntitiesPerChunk(), std::uint32_t{1});
        std::vector<ChunkLocation> big_locs;
        for (std::uint32_t i = 0; i < 16; ++i) {
            const ChunkLocation loc = oversized_arch.AllocateRow(Entity(100000 + i, 1));
            auto& payload = oversized_arch.Get<V9OversizedPayload>(loc, 0);
            auto& al = oversized_arch.Get<V9Aligned128>(loc, 1);
            CHECK(IsAlignedPtr(&payload, 64));
            CHECK(IsAlignedPtr(&al, 128));
            payload.id = 5000ull + i;
            al.lanes[0] = 9000ull + i;
            big_locs.push_back(loc);
        }
        oversized_arch.TouchColumnVersion(3, 0, 100);
        oversized_arch.TouchColumnVersion(11, 0, 100);
        std::size_t big_changed = 0;
        oversized_arch.ForEachChunkChangedSince(0, 99, [&](ChunkView view) {
            ++big_changed;
            CHECK(view.ChunkIndex() == 3u || view.ChunkIndex() == 11u);
        });
        CHECK_EQ(big_changed, std::size_t{2});

        // SwapRemove chunk 0 moves chunk 15 into chunk 0; version propagation & payload preserved.
        oversized_arch.TouchColumnVersion(15, 0, 200);
        const auto moved_big = oversized_arch.SwapRemove(ChunkLocation{0, 0});
        CHECK(moved_big.has_value());
        CHECK(*moved_big == Entity(100015, 1));
        CHECK(oversized_arch.ChunkChangedSince(0, 0, 199));
        CHECK_EQ(oversized_arch.Get<V9OversizedPayload>(ChunkLocation{0, 0}, 0).id, 5015ull);

        scratch.Release();
    }

    // Zero memory leaks across TrackingMemoryResource!
    CHECK_EQ(tracker.CurrentBytes(), std::size_t{0});
    CHECK_EQ(tracker.ActiveAllocations(), std::size_t{0});
    CHECK(tracker.PeakBytes() > 2u * 1024u * 1024u);
}

// ===========================================================================
// Case 4: Multi-Threaded Scheduler + Nested Parallel Query + Reactive Stress
// ===========================================================================

struct V9ParallelPosSystem {
    using Writes = TypeList<V9Transform>;
    using UpdateInGroup = SimulationGroup;
    ThreadPool* pool = nullptr;

    void Execute(World& world) {
        world.Query<V9Transform>().ForEachParallel(
            *pool,
            [&](Entity e, V9Transform& tr) {
                tr.x += 1.f;
                world.Enqueue<V9HitEvent>(V9HitEvent{e, 1});
            },
            ParallelOptions{32, 128, ParallelScheduleMode::Auto});
    }
};

struct V9ParallelVelSystem {
    using Writes = TypeList<V9Velocity>;
    using UpdateInGroup = SimulationGroup;
    ThreadPool* pool = nullptr;

    void Execute(World& world) {
        world.Query<V9Velocity>().ForEachParallel(
            *pool,
            [&](Entity e, V9Velocity& vel) {
                vel.vx += 2.f;
                world.Enqueue<V9HitEvent>(V9HitEvent{e, 2});
            },
            ParallelOptions{64, 64, ParallelScheduleMode::FixedBatch});
    }
};

struct V9ParallelEnergySystem {
    using Writes = TypeList<V9Energy>;
    using UpdateInGroup = SimulationGroup;
    ThreadPool* pool = nullptr;

    void Execute(World& world) {
        world.Query<V9Energy>().ForEachParallel(
            *pool,
            [&](Entity e, V9Energy& en) {
                en.current += 0.5f;
                world.Enqueue<V9HitEvent>(V9HitEvent{e, 3});
            },
            ParallelOptions{0, 0, ParallelScheduleMode::Deterministic});
    }
};

struct V9FlushHitEventsSystem {
    using Writes = TypeList<V9Score>;
    using UpdateInGroup = LateUpdateGroup;

    void Execute(World& world) {
        world.FlushEvents<V9HitEvent>();
    }
};

struct V9ScoreReactiveSystem {
    using Observe = TypeList<V9Score>;
    using Reads = TypeList<V9Score>;
    using UpdateInGroup = PresentationGroup;

    std::size_t* changed_total = nullptr;
    std::size_t* last_frame_changed = nullptr;

    void OnChanged(World&, Entity) {
        ++(*changed_total);
        ++(*last_frame_changed);
    }
};

TEST(v09_mt_scheduler_nested_parallel_query_reactive_stress) {
    World world;
    world.RegisterComponents<V9Transform, V9Velocity, V9Energy>();
    world.RegisterSparseComponent<V9Score>();
    world.RegisterTag<V9ActiveUnitTag>();

    constexpr std::size_t kEntities = 2048;
    std::vector<Entity> ents;
    ents.reserve(kEntities);
    for (std::size_t i = 0; i < kEntities; ++i) {
        Entity e = world.Create();
        world.Add<V9Transform>(e, 0.f, 0.f, 0.f);
        world.Add<V9Velocity>(e, 0.f, 0.f, 0.f);
        world.Add<V9Energy>(e, 0.f);
        world.Add<V9Score>(e, std::int64_t{0});
        // Split across 2 archetypes so multi-archetype nested ForEachParallel is exercised.
        if ((i % 2u) == 0u) {
            world.AddTag<V9ActiveUnitTag>(e);
        }
        ents.push_back(e);
    }

    std::size_t events_received_total = 0;
    auto sub = world.SubscribeScoped<V9HitEvent>([&](const V9HitEvent& ev) {
        ++events_received_total;
        world.Patch<V9Score>(ev.target, [&](V9Score& sc) {
            sc.points += ev.delta;
        });
    });

    ThreadPool shared_pool(4);
    Scheduler sched(shared_pool);
    sched.AddGroup<SimulationGroup>()
         .AddGroup<LateUpdateGroup>()
         .AddGroup<PresentationGroup>();

    std::size_t reactive_changed_total = 0;
    std::size_t reactive_last_frame = 0;

    sched.AddSystem(V9ParallelPosSystem{&shared_pool})
         .AddSystem(V9ParallelVelSystem{&shared_pool})
         .AddSystem(V9ParallelEnergySystem{&shared_pool})
         .AddSystem(V9FlushHitEventsSystem{})
         .AddReactiveSystem(world, V9ScoreReactiveSystem{&reactive_changed_total, &reactive_last_frame});

    constexpr std::size_t kFrames = 20;
    for (std::size_t f = 0; f < kFrames; ++f) {
        reactive_last_frame = 0;
        sched.Run(world);
        CHECK_EQ(world.GetPendingEventCount<V9HitEvent>(), std::size_t{0});
        // Each entity gets 3 Patch<V9Score> calls per frame (delta 1 + 2 + 3 = 6),
        // deduplicated to 1 OnChanged notification per entity per frame!
        CHECK_EQ(reactive_last_frame, kEntities);
        CHECK(world.Validate().ok);
    }

    CHECK_EQ(events_received_total, kFrames * kEntities * 3u);
    CHECK_EQ(reactive_changed_total, kFrames * kEntities);

    // Verify exact deterministic final values on all 2,048 entities!
    std::size_t verified = 0;
    world.Query<V9Transform, V9Velocity, V9Energy, V9Score>().ForEach(
        [&](const V9Transform& tr, const V9Velocity& vel, const V9Energy& en, const V9Score& sc) {
            CHECK_EQ(tr.x, static_cast<float>(kFrames));
            CHECK_EQ(vel.vx, static_cast<float>(kFrames * 2u));
            CHECK_EQ(en.current, static_cast<float>(kFrames) * 0.5f);
            CHECK_EQ(sc.points, static_cast<std::int64_t>(kFrames * 6u));
            ++verified;
        });
    CHECK_EQ(verified, kEntities);
}

} // namespace
