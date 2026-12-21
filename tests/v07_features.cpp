#include <ekit/ekit.hpp>
#include <ekit/reflection.hpp>
#include <ekit/snapshot.hpp>
#include "test_framework.hpp"

#include <any>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace v07_test {

struct V7Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V7Position);
};

struct V7Velocity {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(V7Velocity);
};

struct V7Stats {
    bool active = true;
    std::int32_t level = 1;
    std::int64_t xp = 0;
    std::uint32_t gold = 0;
    std::uint64_t guid = 0;
    float hp = 100.f;
    double speed = 1.0;
    std::string title;
    ekit::Entity owner = ekit::Entity::Null;
    EKIT_COMPONENT(V7Stats);
};

struct V7Health {
    float current = 100.f;
    float max_hp = 100.f;
    EKIT_COMPONENT(V7Health);
    EKIT_ENABLEABLE();
};

struct V7Label {
    std::string text;
    std::vector<std::int32_t> scores;
    EKIT_COMPONENT(V7Label);
};

struct V7StableAnchor {
    std::int32_t slot_id = 0;
    V7StableAnchor() = default;
    V7StableAnchor(const V7StableAnchor&) = delete;
    V7StableAnchor& operator=(const V7StableAnchor&) = delete;
    V7StableAnchor(V7StableAnchor&&) = delete;
    V7StableAnchor& operator=(V7StableAnchor&&) = delete;
    EKIT_STABLE_SPARSE_COMPONENT(V7StableAnchor);
};

struct V7Link {
    ekit::Entity target = ekit::Entity::Null;
    ekit::Entity parent = ekit::Entity::Null;
    EKIT_COMPONENT(V7Link);
};

struct V7HeroTag {
    EKIT_TAG(V7HeroTag);
};

struct V7MarkedTag {
    EKIT_TAG(V7MarkedTag);
};

// Schema migration test types (both share the same StableTypeId in two managers):
struct V7InventoryV1 {
    std::int32_t coins = 0;
    EKIT_COMPONENT(V7InventoryV1);
};

struct V7InventoryV2 {
    std::int32_t coins = 0;
    std::int32_t gems = 0;
    std::string currency_tag = "gold";
    EKIT_COMPONENT(V7InventoryV2);
};

// Duplicate-id collision test types:
struct V7CollisionA {
    int a = 0;
    EKIT_COMPONENT(V7CollisionA);
};

struct V7CollisionB {
    int b = 0;
    EKIT_COMPONENT(V7CollisionB);
};

} // namespace v07_test

namespace ekit {

template<>
struct ComponentSerializer<v07_test::V7Label> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7Label& value) {
        writer.WriteString(value.text);
        writer.WriteUInt32(static_cast<std::uint32_t>(value.scores.size()));
        for (std::int32_t s : value.scores) {
            writer.WriteInt32(s);
        }
    }

    static void Deserialize(BinaryReader& reader, v07_test::V7Label& value, SchemaVersion /*ver*/) {
        value.text = reader.ReadString();
        const std::uint32_t count = reader.ReadUInt32();
        if (static_cast<std::size_t>(count) > reader.Remaining() / 4u) {
            throw EkitException("ekit: V7Label scores count exceeds remaining bytes.");
        }
        value.scores.clear();
        value.scores.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            value.scores.push_back(reader.ReadInt32());
        }
    }
};

template<>
struct ComponentSerializer<v07_test::V7StableAnchor> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7StableAnchor& value) {
        writer.WriteInt32(value.slot_id);
    }

    static void Deserialize(BinaryReader& reader, v07_test::V7StableAnchor& value, SchemaVersion /*ver*/) {
        value.slot_id = reader.ReadInt32();
    }
};

template<>
struct ComponentSerializer<v07_test::V7Link> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7Link& value) {
        writer.WriteUInt64(value.target.RawValue());
        writer.WriteUInt64(value.parent.RawValue());
    }

    static void Deserialize(BinaryReader& reader, v07_test::V7Link& value, SchemaVersion /*ver*/) {
        const std::uint64_t raw_target = reader.ReadUInt64();
        const std::uint64_t raw_parent = reader.ReadUInt64();
        value.target = Entity(static_cast<EntityId>(raw_target & 0xFFFFFFFFull),
                              static_cast<EntityGeneration>(raw_target >> 32));
        value.parent = Entity(static_cast<EntityId>(raw_parent & 0xFFFFFFFFull),
                              static_cast<EntityGeneration>(raw_parent >> 32));
    }

    static void Remap(v07_test::V7Link& value, const SnapshotEntityMap& map) {
        value.target = map.Remap(value.target);
        value.parent = map.Remap(value.parent);
    }
};

template<>
struct ComponentSerializer<v07_test::V7InventoryV1> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7InventoryV1& value) {
        writer.WriteInt32(value.coins);
    }

    static void Deserialize(BinaryReader& reader, v07_test::V7InventoryV1& value, SchemaVersion /*ver*/) {
        value.coins = reader.ReadInt32();
    }
};

template<>
struct ComponentSerializer<v07_test::V7InventoryV2> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7InventoryV2& value) {
        writer.WriteInt32(value.coins);
        writer.WriteInt32(value.gems);
        writer.WriteString(value.currency_tag);
    }

    static void Deserialize(BinaryReader& reader, v07_test::V7InventoryV2& value, SchemaVersion ver) {
        value.coins = reader.ReadInt32();
        if (ver >= 2) {
            value.gems = reader.ReadInt32();
            value.currency_tag = reader.ReadString();
        } else {
            // Migrate v1 -> v2 with deterministic defaults
            value.gems = value.coins / 10;
            value.currency_tag = "migrated_v1";
        }
    }
};

} // namespace ekit

namespace {

using namespace v07_test;
using ekit::BinaryReader;
using ekit::BinaryWriter;
using ekit::ChangeVersion;
using ekit::DeltaSnapshot;
using ekit::Entity;
using ekit::HashStableTypeName;
using ekit::PropertyInfo;
using ekit::PropertyKind;
using ekit::ReflectedTypeInfo;
using ekit::ReflectionRegistry;
using ekit::SchemaVersion;
using ekit::SnapshotEntityMap;
using ekit::SnapshotManager;
using ekit::StableTypeId;
using ekit::World;
using ekit::WorldSnapshot;

// Compile-time FNV-1a verification
static_assert(HashStableTypeName("game.Position") == HashStableTypeName("game.Position"));
static_assert(HashStableTypeName("game.Position") != HashStableTypeName("game.Velocity"));
static_assert(HashStableTypeName("game.Position") != ekit::kInvalidStableTypeId);

// ---------------------------------------------------------------------------
// 1. ReflectionRegistry: metadata, constraints, clamping, read-only, collisions
// ---------------------------------------------------------------------------

TEST(v07_reflection_metadata_and_access) {
    World world;
    const auto stats_runtime_id = world.RegisterSparseComponent<V7Stats>();
    const auto tag_runtime_id = world.RegisterTag<V7HeroTag>();

    ReflectionRegistry registry;
    constexpr StableTypeId kStatsStableId = HashStableTypeName("v07.Stats");

    registry.Reflect<V7Stats>("v07.Stats")
        .StableId(kStatsStableId)
        .SchemaVersion(3)
        .Field("active", &V7Stats::active)
        .Field("level", &V7Stats::level).Range(1.0, 99.0).Tooltip("Character level")
        .Field("xp", &V7Stats::xp).ReadOnly(true)
        .Field("gold", &V7Stats::gold)
        .Field("guid", &V7Stats::guid)
        .Field("hp", &V7Stats::hp).Range(0.0, 100.0).Tooltip("Hit points")
        .Field("speed", &V7Stats::speed)
        .Field("title", &V7Stats::title)
        .Field("owner", &V7Stats::owner);

    registry.Reflect<V7HeroTag>("v07.HeroTag");

    CHECK_EQ(registry.TypeCount(), 2u);
    CHECK_EQ(registry.AllTypes().size(), 2u);

    const ReflectedTypeInfo* by_type = registry.FindByType<V7Stats>();
    const ReflectedTypeInfo* by_runtime = registry.FindByRuntimeId(stats_runtime_id);
    const ReflectedTypeInfo* by_stable = registry.FindByStableId(kStatsStableId);
    CHECK(by_type != nullptr);
    CHECK(by_type == by_runtime);
    CHECK(by_type == by_stable);
    CHECK_EQ(by_type->schema_version, 3u);
    CHECK_EQ(by_type->stable_id, kStatsStableId);
    CHECK(by_type->name == "v07.Stats");
    CHECK_EQ(by_type->size, sizeof(V7Stats));
    CHECK_EQ(by_type->alignment, alignof(V7Stats));
    CHECK(!by_type->is_tag);

    const ReflectedTypeInfo* tag_info = registry.FindByRuntimeId(tag_runtime_id);
    CHECK(tag_info != nullptr);
    CHECK(tag_info->is_tag);
    CHECK_EQ(tag_info->size, 0u);

    // Check deduced PropertyKinds
    CHECK(by_type->FindProperty("active")->kind == PropertyKind::Bool);
    CHECK(by_type->FindProperty("level")->kind == PropertyKind::Int32);
    CHECK(by_type->FindProperty("xp")->kind == PropertyKind::Int64);
    CHECK(by_type->FindProperty("gold")->kind == PropertyKind::UInt32);
    CHECK(by_type->FindProperty("guid")->kind == PropertyKind::UInt64);
    CHECK(by_type->FindProperty("hp")->kind == PropertyKind::Float);
    CHECK(by_type->FindProperty("speed")->kind == PropertyKind::Double);
    CHECK(by_type->FindProperty("title")->kind == PropertyKind::String);
    CHECK(by_type->FindProperty("owner")->kind == PropertyKind::Entity);
    CHECK(by_type->FindProperty("nonexistent") == nullptr);

    // Runtime get/set, clamping, validation, read-only
    V7Stats stats;
    stats.hp = 50.f;
    stats.level = 10;
    stats.xp = 500;
    stats.title = "Knight";

    const PropertyInfo* hp_prop = by_type->FindProperty("hp");
    const PropertyInfo* level_prop = by_type->FindProperty("level");
    const PropertyInfo* xp_prop = by_type->FindProperty("xp");
    const PropertyInfo* title_prop = by_type->FindProperty("title");

    CHECK(hp_prop->constraints.has_range);
    CHECK_EQ(hp_prop->constraints.min_value, 0.0);
    CHECK_EQ(hp_prop->constraints.max_value, 100.0);
    CHECK(hp_prop->constraints.tooltip == "Hit points");
    CHECK(xp_prop->constraints.read_only);

    // Type-erased Get & typed TryGet
    CHECK_EQ(std::any_cast<float>(hp_prop->Get(&stats)), 50.f);
    CHECK_EQ(hp_prop->TryGet<float>(&stats).value(), 50.f);
    CHECK(!hp_prop->TryGet<int>(&stats).has_value());

    // Range validation
    CHECK(hp_prop->IsValueInRange(75.f));
    CHECK(!hp_prop->IsValueInRange(150.f));
    CHECK(hp_prop->Validate(std::any(75.f)));
    CHECK(!hp_prop->Validate(std::any(-5.f)));
    CHECK(!hp_prop->Validate(std::any(std::string("bad"))));

    // Clamping write (default clamp_to_range = true)
    CHECK(hp_prop->TrySet<float>(&stats, 175.f));
    CHECK_EQ(stats.hp, 100.f);
    CHECK(hp_prop->Set(&stats, std::any(-40.f), /*clamp_to_range=*/true));
    CHECK_EQ(stats.hp, 0.f);

    // Strict write (clamp_to_range = false) rejects out-of-range without modifying
    CHECK(!hp_prop->TrySet<float>(&stats, 200.f, /*clamp_to_range=*/false));
    CHECK_EQ(stats.hp, 0.f);
    CHECK(hp_prop->TrySet<float>(&stats, 42.5f, /*clamp_to_range=*/false));
    CHECK_EQ(stats.hp, 42.5f);

    // Integer range clamping
    CHECK(level_prop->TrySet<std::int32_t>(&stats, 250));
    CHECK_EQ(stats.level, 99);
    CHECK(level_prop->TrySet<std::int32_t>(&stats, -10));
    CHECK_EQ(stats.level, 1);

    // ReadOnly prevents writes
    CHECK(!xp_prop->TrySet<std::int64_t>(&stats, 9999));
    CHECK(!xp_prop->Set(&stats, std::any(std::int64_t{9999})));
    CHECK_EQ(stats.xp, 500);

    // String property write & wrong-type rejection
    CHECK(title_prop->TrySet<std::string>(&stats, std::string("Paladin")));
    CHECK(stats.title == "Paladin");
    CHECK(!title_prop->TrySet<float>(&stats, 1.0f));
}

TEST(v07_reflection_collision_and_errors) {
    ReflectionRegistry registry;
    registry.Reflect<V7CollisionA>("v07.SharedName").StableId(0xCAFEBABEull);

    // Explicit StableTypeId collision throws std::logic_error
    CHECK_THROWS_AS(registry.Reflect<V7CollisionB>("v07.Other").StableId(0xCAFEBABEull),
                    std::logic_error);

    // Derived name hash collision throws std::logic_error
    ReflectionRegistry reg2;
    reg2.Reflect<V7CollisionA>("v07.Duplicate");
    CHECK_THROWS_AS(reg2.Reflect<V7CollisionB>("v07.Duplicate"), std::logic_error);
    CHECK(reg2.FindByType<V7CollisionB>() == nullptr);

    // Zero StableTypeId rejected
    CHECK_THROWS_AS(reg2.Reflect<V7CollisionA>().StableId(0), std::logic_error);

    // Modifier before Field throws std::logic_error
    ReflectionRegistry reg3;
    CHECK_THROWS_AS(reg3.Reflect<V7Position>().Range(0.0, 1.0), std::logic_error);
    CHECK_THROWS_AS(reg3.Reflect<V7Position>().ReadOnly(true), std::logic_error);
    CHECK_THROWS_AS(reg3.Reflect<V7Position>().Tooltip("oops"), std::logic_error);

    // Invalid range (min > max) throws std::invalid_argument
    CHECK_THROWS_AS(reg3.Reflect<V7Position>().Field("x", &V7Position::x).Range(10.0, 5.0),
                    std::invalid_argument);
}

TEST(v07_reflection_inspect_entity) {
    World world;
    world.RegisterComponent<V7Position>();
    world.RegisterComponent<V7Velocity>();
    world.RegisterTag<V7HeroTag>();

    ReflectionRegistry registry;
    registry.Reflect<V7Position>()
        .Field("x", &V7Position::x)
        .Field("y", &V7Position::y);
    registry.Reflect<V7Velocity>()
        .Field("vx", &V7Velocity::vx);
    registry.Reflect<V7HeroTag>();

    Entity e = world.Create();
    world.Add<V7Position>(e, 3.0f, 4.0f);
    world.AddTag<V7HeroTag>(e);

    int seen_pos = 0;
    int seen_tag = 0;
    int seen_vel = 0;
    registry.InspectEntity(world, e, [&](const ReflectedTypeInfo& info, const void* data) {
        if (info.name == "V7Position") {
            ++seen_pos;
            CHECK(data != nullptr);
            CHECK_EQ(info.FindProperty("x")->TryGet<float>(data).value(), 3.0f);
            CHECK_EQ(info.FindProperty("y")->TryGet<float>(data).value(), 4.0f);
        } else if (info.name == "V7HeroTag") {
            ++seen_tag;
            CHECK(data == nullptr);
        } else if (info.name == "V7Velocity") {
            ++seen_vel;
        }
    });
    CHECK_EQ(seen_pos, 1);
    CHECK_EQ(seen_tag, 1);
    CHECK_EQ(seen_vel, 0);

    // Mutable inspection edits field in place
    registry.InspectEntityMutable(world, e, [&](const ReflectedTypeInfo& info, void* data) {
        if (info.name == "V7Position" && data) {
            CHECK(info.FindProperty("x")->TrySet<float>(data, 99.5f));
        }
    });
    CHECK_EQ(world.Get<V7Position>(e).x, 99.5f);
}

// ---------------------------------------------------------------------------
// 2. BinaryWriter / BinaryReader round-trip & corruption safety
// ---------------------------------------------------------------------------

TEST(v07_binary_archive_roundtrip_and_bounds) {
    BinaryWriter writer;
    writer.WriteUInt32(0x12345678u);
    writer.WriteUInt64(0x0102030405060708ull);
    writer.WriteInt32(-42);
    writer.WriteInt64(-9000000000ll);
    writer.WriteFloat(3.5f);
    writer.WriteDouble(-12.25);
    writer.WriteBool(true);
    writer.WriteString("hello ekit");
    writer.WriteString("");
    V7Position pod{11.5f, -22.25f};
    writer.WritePod(pod);

    // Explicit little-endian byte order check on first uint32 (0x12345678)
    const auto& raw = writer.Data();
    CHECK_EQ(std::to_integer<std::uint8_t>(raw[0]), 0x78u);
    CHECK_EQ(std::to_integer<std::uint8_t>(raw[1]), 0x56u);
    CHECK_EQ(std::to_integer<std::uint8_t>(raw[2]), 0x34u);
    CHECK_EQ(std::to_integer<std::uint8_t>(raw[3]), 0x12u);

    BinaryReader reader(raw);
    CHECK_EQ(reader.ReadUInt32(), 0x12345678u);
    CHECK_EQ(reader.ReadUInt64(), 0x0102030405060708ull);
    CHECK_EQ(reader.ReadInt32(), -42);
    CHECK_EQ(reader.ReadInt64(), -9000000000ll);
    CHECK_EQ(reader.ReadFloat(), 3.5f);
    CHECK_EQ(reader.ReadDouble(), -12.25);
    CHECK(reader.ReadBool());
    CHECK(reader.ReadString() == "hello ekit");
    CHECK(reader.ReadString().empty());
    const V7Position read_pod = reader.ReadPod<V7Position>();
    CHECK_EQ(read_pod.x, 11.5f);
    CHECK_EQ(read_pod.y, -22.25f);
    CHECK(reader.AtEnd());
    CHECK_EQ(reader.Remaining(), 0u);

    // Truncated buffer throws std::runtime_error safely
    std::vector<std::byte> truncated(raw.begin(), raw.begin() + 3);
    BinaryReader bad_reader(truncated);
    CHECK_THROWS_AS(bad_reader.ReadUInt32(), std::runtime_error);

    // Adversarial huge string length throws before allocating
    BinaryWriter evil;
    evil.WriteUInt32(0xFFFFFFFFu);
    BinaryReader evil_reader(evil.Data());
    CHECK_THROWS_AS(evil_reader.ReadString(), std::runtime_error);
}

// ---------------------------------------------------------------------------
// 3. Full WorldSnapshot: Dense, Sparse, StableSparse, Tags, Enableable,
//    Custom serializer, Cross-entity handle remapping, Checksum validation
// ---------------------------------------------------------------------------

TEST(v07_world_snapshot_full_roundtrip) {
    World src;
    src.RegisterComponent<V7Position>();
    src.RegisterSparseComponent<V7Label>();
    src.RegisterSparseComponent<V7StableAnchor>();
    src.RegisterComponent<V7Health>();
    src.RegisterComponent<V7Link>();
    src.RegisterTag<V7HeroTag>();
    src.RegisterSparseTag<V7MarkedTag>();

    ReflectionRegistry refl;
    refl.Reflect<V7Position>("v07.Position");
    refl.Reflect<V7Label>("v07.Label");
    refl.Reflect<V7StableAnchor>("v07.StableAnchor");
    refl.Reflect<V7Health>("v07.Health");
    refl.Reflect<V7Link>("v07.Link");
    refl.Reflect<V7HeroTag>("v07.HeroTag");
    refl.Reflect<V7MarkedTag>("v07.MarkedTag");

    SnapshotManager mgr;
    mgr.RegisterSerializable<V7Position>(refl);
    mgr.RegisterSerializable<V7Label>(refl);
    mgr.RegisterSerializable<V7StableAnchor>(refl);
    mgr.RegisterSerializable<V7Health>(refl);
    mgr.RegisterSerializable<V7Link>(refl);
    mgr.RegisterSerializable<V7HeroTag>(refl);
    mgr.RegisterSerializable<V7MarkedTag>(refl);

    // Collision check on SnapshotManager
    CHECK_THROWS_AS(
        mgr.RegisterSerializable<V7CollisionA>(HashStableTypeName("v07.Position")),
        std::logic_error);

    // Create entities (burn a slot first so generations/indices are non-trivial)
    Entity temp = src.Create();
    src.Destroy(temp);

    Entity hero = src.Create("hero");
    Entity ally = src.Create("ally");
    Entity ghost = src.Create("ghost");

    src.Add<V7Position>(hero, 10.f, 20.f);
    src.Add<V7Label>(hero, V7Label{"Commander", {10, 20, 30}});
    src.Add<V7StableAnchor>(hero).slot_id = 777;
    src.Add<V7Health>(hero, 85.f, 100.f);
    src.Add<V7Link>(hero, ally, Entity::Null);
    src.AddTag<V7HeroTag>(hero);

    src.Add<V7Position>(ally, -5.f, 12.5f);
    src.Add<V7Health>(ally, 40.f, 100.f);
    src.Disable<V7Health>(ally); // Disabled enableable state must be preserved!
    src.Add<V7Link>(ally, hero, hero); // Cyclic link back to hero!
    src.AddTag<V7MarkedTag>(ally);

    src.Add<V7Position>(ghost, 0.f, 0.f);

    const WorldSnapshot snapshot = mgr.CaptureSnapshot(src);
    CHECK(snapshot.Validate());
    CHECK_EQ(snapshot.header.entity_count, 3u);

    // Verify ToBytes / FromBytes framing round-trip
    const std::vector<std::byte> wire = snapshot.ToBytes();
    const WorldSnapshot decoded = WorldSnapshot::FromBytes(wire);
    CHECK(decoded.Validate());

    // Restore into a fresh World that already had different entities (forces remapping!)
    World dst;
    dst.RegisterComponent<V7Position>();
    dst.RegisterSparseComponent<V7Label>();
    dst.RegisterSparseComponent<V7StableAnchor>();
    dst.RegisterComponent<V7Health>();
    dst.RegisterComponent<V7Link>();
    dst.RegisterTag<V7HeroTag>();
    dst.RegisterSparseTag<V7MarkedTag>();

    // Burn 5 slots so dst handles have completely different indices/generations
    for (int i = 0; i < 5; ++i) {
        Entity dummy = dst.Create();
        dst.Add<V7Position>(dummy, 999.f, 999.f);
    }

    const SnapshotEntityMap map = mgr.RestoreSnapshot(dst, decoded);
    CHECK_EQ(dst.GetAliveEntityCount(), 3u);
    CHECK_EQ(map.Size(), 3u);

    const Entity dst_hero = dst.Find("hero");
    const Entity dst_ally = dst.Find("ally");
    const Entity dst_ghost = dst.Find("ghost");
    CHECK(dst.IsAlive(dst_hero));
    CHECK(dst.IsAlive(dst_ally));
    CHECK(dst.IsAlive(dst_ghost));
    CHECK(map.Remap(hero) == dst_hero);
    CHECK(map.Remap(ally) == dst_ally);
    CHECK(map.Remap(ghost) == dst_ghost);

    // Verify Dense, Sparse, StableSparse, Tags
    CHECK_EQ(dst.Get<V7Position>(dst_hero).x, 10.f);
    CHECK_EQ(dst.Get<V7Position>(dst_hero).y, 20.f);
    CHECK(dst.Get<V7Label>(dst_hero).text == "Commander");
    CHECK_EQ(dst.Get<V7Label>(dst_hero).scores.size(), 3u);
    CHECK_EQ(dst.Get<V7Label>(dst_hero).scores[2], 30);
    CHECK_EQ(dst.Get<V7StableAnchor>(dst_hero).slot_id, 777);
    CHECK(dst.HasTag<V7HeroTag>(dst_hero));
    CHECK(!dst.HasTag<V7MarkedTag>(dst_hero));

    CHECK_EQ(dst.Get<V7Position>(dst_ally).x, -5.f);
    CHECK(dst.HasTag<V7MarkedTag>(dst_ally));
    CHECK(!dst.HasTag<V7HeroTag>(dst_ally));

    // Verify Enableable enabled & disabled states
    CHECK(dst.Has<V7Health>(dst_hero));
    CHECK(dst.IsEnabled<V7Health>(dst_hero));
    CHECK_EQ(dst.Get<V7Health>(dst_hero).current, 85.f);

    CHECK(dst.Has<V7Health>(dst_ally));
    CHECK(!dst.IsEnabled<V7Health>(dst_ally)); // still disabled!
    CHECK_EQ(dst.Get<V7Health>(dst_ally).current, 40.f);

    // Verify cyclic cross-entity handle remapping!
    CHECK(dst.Get<V7Link>(dst_hero).target == dst_ally);
    CHECK(!dst.Get<V7Link>(dst_hero).parent.IsValid());
    CHECK(dst.Get<V7Link>(dst_ally).target == dst_hero);
    CHECK(dst.Get<V7Link>(dst_ally).parent == dst_hero);
}

TEST(v07_schema_version_migration_v1_to_v2) {
    constexpr StableTypeId kInventoryId = HashStableTypeName("game.Inventory");

    // Source world using schema v1
    World src;
    src.RegisterComponent<V7InventoryV1>();
    Entity player = src.Create("player");
    src.Add<V7InventoryV1>(player, 250);

    SnapshotManager v1_mgr;
    v1_mgr.RegisterSerializable<V7InventoryV1>(kInventoryId, /*version=*/1);
    const WorldSnapshot v1_snap = v1_mgr.CaptureSnapshot(src);
    CHECK(v1_snap.Validate());

    // Target world using schema v2 under the SAME StableTypeId
    World dst;
    dst.RegisterSparseComponent<V7InventoryV2>();

    SnapshotManager v2_mgr;
    v2_mgr.RegisterSerializable<V7InventoryV2>(kInventoryId, /*version=*/2);
    (void)v2_mgr.RestoreSnapshot(dst, v1_snap);

    Entity dst_player = dst.Find("player");
    CHECK(dst.IsAlive(dst_player));
    const auto& inv = dst.Get<V7InventoryV2>(dst_player);
    CHECK_EQ(inv.coins, 250);
    CHECK_EQ(inv.gems, 25); // migrated from coins / 10
    CHECK(inv.currency_tag == "migrated_v1");

    // Capturing from v2 and restoring into another v2 preserves full v2 schema
    dst.Get<V7InventoryV2>(dst_player).gems = 999;
    dst.Get<V7InventoryV2>(dst_player).currency_tag = "platinum";
    const WorldSnapshot v2_snap = v2_mgr.CaptureSnapshot(dst);

    World dst2;
    dst2.RegisterSparseComponent<V7InventoryV2>();
    (void)v2_mgr.RestoreSnapshot(dst2, v2_snap);
    const auto& inv2 = dst2.Get<V7InventoryV2>(dst2.Find("player"));
    CHECK_EQ(inv2.coins, 250);
    CHECK_EQ(inv2.gems, 999);
    CHECK(inv2.currency_tag == "platinum");
}

TEST(v07_corrupt_snapshot_rejected_without_mutating_world) {
    World src;
    src.RegisterComponent<V7Position>();
    Entity e = src.Create("alpha");
    src.Add<V7Position>(e, 1.f, 2.f);

    SnapshotManager mgr;
    mgr.RegisterSerializable<V7Position>("v07.Position");
    WorldSnapshot snap = mgr.CaptureSnapshot(src);
    CHECK(snap.Validate());

    // Prepare a target World with existing state that MUST remain untouched
    World dst;
    dst.RegisterComponent<V7Position>();
    Entity sentinel = dst.Create("sentinel");
    dst.Add<V7Position>(sentinel, 42.f, 84.f);

    // 1. Corrupt a payload byte
    WorldSnapshot bad_payload = snap;
    bad_payload.payload.back() ^= std::byte{0xFF};
    CHECK(!bad_payload.Validate());
    CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, bad_payload), std::runtime_error);
    CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    CHECK(dst.IsAlive(sentinel));
    CHECK_EQ(dst.Get<V7Position>(sentinel).x, 42.f);

    // 2. Corrupt magic header
    WorldSnapshot bad_magic = snap;
    bad_magic.header.magic[0] = 'X';
    CHECK(!bad_magic.Validate());
    CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, bad_magic), std::runtime_error);
    CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    CHECK_EQ(dst.Get<V7Position>(sentinel).y, 84.f);

    // 3. Corrupt format version
    WorldSnapshot bad_ver = snap;
    bad_ver.header.format_version = 999;
    CHECK(!bad_ver.Validate());
    CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, bad_ver), std::runtime_error);
    CHECK_EQ(dst.GetAliveEntityCount(), 1u);
}

// ---------------------------------------------------------------------------
// 4. DeltaSnapshot: incremental sync of mutations, removals, creations,
//    destructions, enableable toggles, and cross-entity links
// ---------------------------------------------------------------------------

TEST(v07_delta_snapshot_incremental_sync) {
    auto setup_world = [](World& w) {
        w.RegisterComponent<V7Position>();
        w.RegisterComponent<V7Velocity>();
        w.RegisterComponent<V7Health>();
        w.RegisterSparseComponent<V7Label>();
        w.RegisterComponent<V7Link>();
        w.RegisterTag<V7HeroTag>();

        w.EnableChangeTracking<V7Position>();
        w.EnableChangeTracking<V7Velocity>();
        w.EnableChangeTracking<V7Health>();
        w.EnableChangeTracking<V7Label>();
        w.EnableChangeTracking<V7Link>();
        w.EnableChangeTracking<V7HeroTag>();
    };

    World src;
    World dst;
    setup_world(src);
    setup_world(dst);

    SnapshotManager mgr;
    mgr.RegisterSerializable<V7Position>("v07.Position");
    mgr.RegisterSerializable<V7Velocity>("v07.Velocity");
    mgr.RegisterSerializable<V7Health>("v07.Health");
    mgr.RegisterSerializable<V7Label>("v07.Label");
    mgr.RegisterSerializable<V7Link>("v07.Link");
    mgr.RegisterSerializable<V7HeroTag>("v07.HeroTag");

    // Populate initial state with 20 untouched entities + 3 active entities
    for (int i = 0; i < 20; ++i) {
        Entity bg = src.Create("bg_" + std::to_string(i));
        src.Add<V7Position>(bg, static_cast<float>(i), static_cast<float>(i * 2));
        src.Add<V7Label>(bg, V7Label{"BackgroundEntity_" + std::to_string(i), {1, 2, 3, 4}});
    }

    Entity e1 = src.Create("e1");
    Entity e2 = src.Create("e2");
    Entity e3 = src.Create("e3");

    src.Add<V7Position>(e1, 1.f, 1.f);
    src.Add<V7Velocity>(e1, 5.f, 0.f);
    src.Add<V7Health>(e1, 100.f, 100.f);
    src.Add<V7Link>(e1, e2, Entity::Null);
    src.AddTag<V7HeroTag>(e1);

    src.Add<V7Position>(e2, 2.f, 2.f);
    src.Add<V7Health>(e2, 80.f, 100.f);
    src.Disable<V7Health>(e2);

    src.Add<V7Position>(e3, 3.f, 3.f);
    src.Add<V7Label>(e3, V7Label{"doomed", {9}});

    // Initial full snapshot sync
    const WorldSnapshot base = mgr.CaptureSnapshot(src);
    const ChangeVersion v0 = src.GetChangeVersion();
    SnapshotEntityMap entity_map = mgr.RestoreSnapshot(dst, base);
    CHECK_EQ(dst.GetAliveEntityCount(), 23u);

    // Apply partial mutations to src since v0:
    // 1) Mutate Position on e1
    src.Set<V7Position>(e1, 101.f, 202.f);
    // 2) Remove Velocity & HeroTag from e1
    src.Remove<V7Velocity>(e1);
    src.RemoveTag<V7HeroTag>(e1);
    // 3) Toggle enableable Health: disable e1, enable e2
    src.Disable<V7Health>(e1);
    src.Enable<V7Health>(e2);
    // 4) Destroy e3
    src.Destroy(e3);
    // 5) Create new entity e4 referencing e2, and point e1 -> e4
    Entity e4 = src.Create("e4");
    src.Add<V7Position>(e4, 44.f, 55.f);
    src.Add<V7Label>(e4, V7Label{"newcomer", {7, 8}});
    src.Add<V7Link>(e4, e2, e1);
    src.AddTag<V7HeroTag>(e4);
    src.Set<V7Link>(e1, e4, Entity::Null);

    // Capture incremental delta
    const DeltaSnapshot delta1 = mgr.CaptureDelta(src, v0);
    CHECK(delta1.Validate());
    CHECK_EQ(delta1.base_version, v0);
    CHECK(delta1.target_version > v0);
    // Delta should be notably smaller than full snapshot (20 untouched V7Label payloads skipped)
    CHECK(delta1.payload.size() < base.payload.size());

    // Corrupted delta rejected without mutating dst
    DeltaSnapshot bad_delta = delta1;
    bad_delta.payload[0] ^= std::byte{0x55};
    CHECK(!bad_delta.Validate());
    CHECK_THROWS_AS(mgr.ApplyDelta(dst, bad_delta, entity_map), std::runtime_error);
    CHECK(dst.IsAlive(dst.Find("e3"))); // still alive because corrupt delta was rejected

    // Apply valid delta1
    mgr.ApplyDelta(dst, delta1, entity_map);

    CHECK_EQ(dst.GetAliveEntityCount(), 23u);
    CHECK(!dst.Find("e3").IsValid());

    const Entity dst_e1 = dst.Find("e1");
    const Entity dst_e2 = dst.Find("e2");
    const Entity dst_e4 = dst.Find("e4");
    CHECK(dst.IsAlive(dst_e1));
    CHECK(dst.IsAlive(dst_e2));
    CHECK(dst.IsAlive(dst_e4));

    // Verify exact parity on mutated, removed, created, toggled, and untouched entities
    CHECK_EQ(dst.Get<V7Position>(dst_e1).x, 101.f);
    CHECK_EQ(dst.Get<V7Position>(dst_e1).y, 202.f);
    CHECK(!dst.Has<V7Velocity>(dst_e1));
    CHECK(!dst.HasTag<V7HeroTag>(dst_e1));
    CHECK(!dst.IsEnabled<V7Health>(dst_e1));

    CHECK(dst.IsEnabled<V7Health>(dst_e2));
    CHECK_EQ(dst.Get<V7Position>(dst_e2).x, 2.f);

    CHECK_EQ(dst.Get<V7Position>(dst_e4).x, 44.f);
    CHECK_EQ(dst.Get<V7Position>(dst_e4).y, 55.f);
    CHECK(dst.Get<V7Label>(dst_e4).text == "newcomer");
    CHECK_EQ(dst.Get<V7Label>(dst_e4).scores.size(), 2u);
    CHECK(dst.HasTag<V7HeroTag>(dst_e4));

    // Verify remapped cross-entity links in delta!
    CHECK(dst.Get<V7Link>(dst_e4).target == dst_e2);
    CHECK(dst.Get<V7Link>(dst_e4).parent == dst_e1);
    CHECK(dst.Get<V7Link>(dst_e1).target == dst_e4);

    // Verify untouched background entities stayed intact
    const Entity dst_bg15 = dst.Find("bg_15");
    CHECK(dst.IsAlive(dst_bg15));
    CHECK_EQ(dst.Get<V7Position>(dst_bg15).x, 15.f);
    CHECK(dst.Get<V7Label>(dst_bg15).text == "BackgroundEntity_15");

    // Second chained delta: remove-then-readd same component within one delta window
    const ChangeVersion v1 = src.GetChangeVersion();
    src.Remove<V7Position>(e2);
    src.Add<V7Position>(e2, 777.f, 888.f);

    const DeltaSnapshot delta2 = mgr.CaptureDelta(src, v1);
    CHECK(delta2.Validate());
    mgr.ApplyDelta(dst, delta2, entity_map);

    CHECK(dst.Has<V7Position>(dst_e2));
    CHECK_EQ(dst.Get<V7Position>(dst_e2).x, 777.f);
    CHECK_EQ(dst.Get<V7Position>(dst_e2).y, 888.f);
}

// ---------------------------------------------------------------------------
// 5. Adversarial & Hardening Regression Tests
// ---------------------------------------------------------------------------

} // namespace

namespace v07_test {

struct V7ConstFieldComp {
    const int immutable_id = 7;
    std::int64_t big_signed = 0;
    std::uint64_t big_unsigned = 0;
    float bounded_float = 0.f;
    EKIT_STABLE_SPARSE_COMPONENT(V7ConstFieldComp);
};

struct V7LateRegisteredComp {
    int value = 0;
    EKIT_COMPONENT(V7LateRegisteredComp);
};

struct V7ThrowingDeserComp {
    int magic = 0;
    EKIT_COMPONENT(V7ThrowingDeserComp);
};

} // namespace v07_test

namespace ekit {

template<>
struct ComponentSerializer<v07_test::V7ThrowingDeserComp> {
    static void Serialize(BinaryWriter& writer, const v07_test::V7ThrowingDeserComp& value) {
        writer.WriteInt32(value.magic);
    }
    static void Deserialize(BinaryReader& reader, v07_test::V7ThrowingDeserComp& value, SchemaVersion /*ver*/) {
        value.magic = reader.ReadInt32();
        if (value.magic == -999) {
            throw std::runtime_error("simulated serializer rejection");
        }
    }
};

} // namespace ekit

namespace {

TEST(v07_reflection_nan_and_int64_precision_and_hardening) {
    ReflectionRegistry reg;
    constexpr StableTypeId kExplicitId = 0x1122334455667788ull;

    // Reflect before World::RegisterComponent to verify runtime_id syncing
    reg.Reflect<V7LateRegisteredComp>("v07.Late")
        .StableId(kExplicitId)
        .Field("value", &V7LateRegisteredComp::value);

    // Re-reflecting with a new display name MUST preserve explicit StableId
    reg.Reflect<V7LateRegisteredComp>("v07.LateRenamed");
    CHECK_EQ(reg.FindByType<V7LateRegisteredComp>()->stable_id, kExplicitId);
    CHECK(reg.FindByType<V7LateRegisteredComp>()->name == "v07.LateRenamed");

    World world;
    const auto late_id = world.RegisterComponent<V7LateRegisteredComp>();
    const ReflectedTypeInfo* found_late = reg.FindByRuntimeId(late_id);
    CHECK(found_late != nullptr);
    CHECK_EQ(found_late->runtime_id, late_id);

    // NaN bounds rejected by Range()
    const double d_nan = std::numeric_limits<double>::quiet_NaN();
    const float f_nan = std::numeric_limits<float>::quiet_NaN();
    CHECK_THROWS_AS(reg.Reflect<V7ConstFieldComp>()
                        .Field("bounded_float", &V7ConstFieldComp::bounded_float)
                        .Range(d_nan, 10.0),
                    std::invalid_argument);
    CHECK_THROWS_AS(reg.Reflect<V7ConstFieldComp>()
                        .Field("immutable_id", &V7ConstFieldComp::immutable_id)
                        .Range(0.0, d_nan),
                    std::invalid_argument);

    // Reflect const field, int64 (>2^53), uint64, float with wide range
    ReflectionRegistry reg2;
    reg2.Reflect<V7ConstFieldComp>()
        .Field("immutable_id", &V7ConstFieldComp::immutable_id)
        .Field("big_signed", &V7ConstFieldComp::big_signed).Range(0.0, 9007199254740992.0) // 2^53
        .Field("big_unsigned", &V7ConstFieldComp::big_unsigned).Range(0.0, 18446744073709551616.0) // 2^64
        .Field("bounded_float", &V7ConstFieldComp::bounded_float).Range(-1e300, 1e300);

    const ReflectedTypeInfo* info = reg2.FindByType<V7ConstFieldComp>();
    CHECK(info->FindProperty("immutable_id")->constraints.read_only);

    V7ConstFieldComp obj{};
    obj.bounded_float = 5.0f;

    const PropertyInfo* float_prop = info->FindProperty("bounded_float");
    const PropertyInfo* i64_prop = info->FindProperty("big_signed");
    const PropertyInfo* u64_prop = info->FindProperty("big_unsigned");

    // NaN rejected in IsValueInRange, Validate, TrySet(clamp=false), TrySet(clamp=true)
    CHECK(!float_prop->IsValueInRange(f_nan));
    CHECK(!float_prop->Validate(std::any(f_nan)));
    CHECK(!float_prop->TrySet<float>(&obj, f_nan, false));
    CHECK(!float_prop->TrySet<float>(&obj, f_nan, true));
    CHECK_EQ(obj.bounded_float, 5.0f);

    // Exact 64-bit integer precision above 2^53 (2^53 + 1 must NOT round to 2^53!)
    constexpr std::int64_t kTwoPow53 = 9007199254740992ll;
    constexpr std::int64_t kTwoPow53Plus1 = 9007199254740993ll;
    CHECK(i64_prop->IsValueInRange(kTwoPow53));
    CHECK(!i64_prop->IsValueInRange(kTwoPow53Plus1));
    CHECK(!i64_prop->TrySet<std::int64_t>(&obj, kTwoPow53Plus1, /*clamp=*/false));
    CHECK(i64_prop->TrySet<std::int64_t>(&obj, kTwoPow53Plus1, /*clamp=*/true));
    CHECK_EQ(obj.big_signed, kTwoPow53);

    // INT64_MAX / INT64_MIN / UINT64_MAX clamping without UB
    constexpr std::uint64_t kU64Max = (std::numeric_limits<std::uint64_t>::max)();
    CHECK(u64_prop->IsValueInRange(kU64Max));
    CHECK(u64_prop->TrySet<std::uint64_t>(&obj, kU64Max, true));
    CHECK_EQ(obj.big_unsigned, kU64Max);

    ReflectionRegistry reg3;
    reg3.Reflect<V7ConstFieldComp>()
        .Field("big_signed", &V7ConstFieldComp::big_signed)
        .Range(-9223372036854775808.0, 9223372036854775808.0)
        .Field("big_unsigned", &V7ConstFieldComp::big_unsigned)
        .Range(-10.0, -1.0);
    const ReflectedTypeInfo* info3 = reg3.FindByType<V7ConstFieldComp>();
    CHECK(info3->FindProperty("big_signed")
              ->TrySet<std::int64_t>(&obj, (std::numeric_limits<std::int64_t>::max)(), true));
    CHECK_EQ(obj.big_signed, (std::numeric_limits<std::int64_t>::max)());
    CHECK(info3->FindProperty("big_signed")
              ->TrySet<std::int64_t>(&obj, (std::numeric_limits<std::int64_t>::min)(), true));
    CHECK_EQ(obj.big_signed, (std::numeric_limits<std::int64_t>::min)());
    obj.big_unsigned = 123;
    CHECK(info3->FindProperty("big_unsigned")->TrySet<std::uint64_t>(&obj, 50ull, true));
    CHECK_EQ(obj.big_unsigned, 0ull);

    // InspectEntityMutable returning bool marks component changed for DeltaSnapshot!
    world.EnableChangeTracking<V7LateRegisteredComp>();
    Entity e = world.Create("mut_e");
    world.Add<V7LateRegisteredComp>(e, 1);
    const ChangeVersion before = world.GetChangeVersion();
    reg.InspectEntityMutable(world, e, [](const ReflectedTypeInfo& ri, void* data) -> bool {
        if (ri.name == "v07.LateRenamed" && data) {
            return ri.FindProperty("value")->TrySet<int>(data, 42);
        }
        return false;
    });
    CHECK_EQ(world.Get<V7LateRegisteredComp>(e).value, 42);
    CHECK(world.DidChange<V7LateRegisteredComp>(e, before));
}

TEST(v07_adversarial_valid_checksum_crafted_snapshots_no_mutation) {
    World dst;
    dst.RegisterComponent<V7Position>();
    dst.RegisterComponent<V7Health>();
    dst.RegisterComponent<V7ThrowingDeserComp>();

    Entity sentinel = dst.Create("sentinel");
    dst.Add<V7Position>(sentinel, 12.f, 34.f);

    SnapshotManager mgr;
    constexpr StableTypeId kPosId = HashStableTypeName("v07.Position");
    constexpr StableTypeId kHealthId = HashStableTypeName("v07.Health");
    constexpr StableTypeId kThrowId = HashStableTypeName("v07.Throw");
    mgr.RegisterSerializable<V7Position>(kPosId);
    mgr.RegisterSerializable<V7Health>(kHealthId);
    mgr.RegisterSerializable<V7ThrowingDeserComp>(kThrowId);

    auto make_snap = [](const BinaryWriter& payload, std::uint64_t e_cnt, std::uint32_t b_cnt) {
        WorldSnapshot s;
        s.header.entity_count = e_cnt;
        s.header.component_block_count = b_cnt;
        s.payload = payload.Data();
        s.header.checksum = ekit::ComputeFnv1a64(s.payload);
        return s;
    };

    // 1. Huge block_count with valid checksum (OOM guard before reserve)
    {
        BinaryWriter w;
        w.WriteUInt64(0);          // 0 entities
        w.WriteUInt32(0x7FFFFFFFu); // huge block_count
        WorldSnapshot s = make_snap(w, 0, 0x7FFFFFFFu);
        CHECK(s.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, s), std::runtime_error);
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
        CHECK_EQ(dst.Get<V7Position>(sentinel).x, 12.f);
    }

    // 2. Huge entry_count inside a block (OOM guard before reserve)
    {
        BinaryWriter w;
        w.WriteUInt64(1);
        w.WriteUInt64(100);
        w.WriteString("a");
        w.WriteUInt32(1);          // 1 block
        w.WriteUInt64(kPosId);
        w.WriteUInt32(1);          // schema_ver
        w.WriteUInt8(0);           // flags
        w.WriteUInt32(0x7FFFFFFFu); // huge entry_count
        w.WriteUInt32(0);          // 0 block bytes
        WorldSnapshot s = make_snap(w, 1, 1);
        CHECK(s.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, s), std::runtime_error);
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    }

    // 3. Duplicate StableTypeId blocks rejected before mutating World
    {
        BinaryWriter w;
        w.WriteUInt64(1);
        w.WriteUInt64(100);
        w.WriteString("a");
        w.WriteUInt32(2); // 2 blocks with SAME kPosId
        for (int i = 0; i < 2; ++i) {
            w.WriteUInt64(kPosId);
            w.WriteUInt32(1);
            w.WriteUInt8(0);
            w.WriteUInt32(0);
            w.WriteUInt32(0);
        }
        WorldSnapshot s = make_snap(w, 1, 2);
        CHECK(s.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, s), std::runtime_error);
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    }

    // 4. Duplicate entity entry inside a single block rejected before mutating World
    {
        BinaryWriter block;
        block.WriteUInt64(100);
        block.WritePod(V7Position{1.f, 2.f});
        block.WriteUInt64(100); // duplicate!
        block.WritePod(V7Position{3.f, 4.f});

        BinaryWriter w;
        w.WriteUInt64(1);
        w.WriteUInt64(100);
        w.WriteString("a");
        w.WriteUInt32(1);
        w.WriteUInt64(kPosId);
        w.WriteUInt32(1);
        w.WriteUInt8(0);
        w.WriteUInt32(2);
        w.WriteUInt32(static_cast<std::uint32_t>(block.Size()));
        w.WriteBytes(block.Data());

        WorldSnapshot s = make_snap(w, 1, 1);
        CHECK(s.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, s), std::runtime_error);
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    }

    // 5. Invalid enableable bool byte (2) rejected before mutating World
    {
        BinaryWriter block;
        block.WriteUInt64(100);
        block.WriteUInt8(2); // invalid bool byte!
        block.WritePod(V7Health{50.f, 100.f});

        BinaryWriter w;
        w.WriteUInt64(1);
        w.WriteUInt64(100);
        w.WriteString("a");
        w.WriteUInt32(1);
        w.WriteUInt64(kHealthId);
        w.WriteUInt32(1);
        w.WriteUInt8(2); // kBlockFlagEnableable
        w.WriteUInt32(1);
        w.WriteUInt32(static_cast<std::uint32_t>(block.Size()));
        w.WriteBytes(block.Data());

        WorldSnapshot s = make_snap(w, 1, 1);
        CHECK(s.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, s), std::runtime_error);
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
    }

    // 6. Throwing custom ComponentSerializer::Deserialize leaves World untouched!
    {
        World src;
        src.RegisterComponent<V7Position>();
        src.RegisterComponent<V7ThrowingDeserComp>();
        Entity e = src.Create("bad");
        src.Add<V7Position>(e, 9.f, 9.f);
        src.Add<V7ThrowingDeserComp>(e, -999); // triggers throw in Deserialize

        WorldSnapshot bad_ser_snap = mgr.CaptureSnapshot(src);
        CHECK(bad_ser_snap.Validate());
        CHECK_THROWS_AS(mgr.RestoreSnapshot(dst, bad_ser_snap), std::runtime_error);
        // Target world MUST remain completely unmodified!
        CHECK_EQ(dst.GetAliveEntityCount(), 1u);
        CHECK(dst.IsAlive(sentinel));
        CHECK_EQ(dst.Get<V7Position>(sentinel).x, 12.f);
        CHECK_EQ(dst.Get<V7Position>(sentinel).y, 34.f);
    }
}

TEST(v07_delta_stable_sparse_pointer_stability_and_edge_cases) {
    World src;
    World dst;
    auto reg_world = [](World& w) {
        w.RegisterComponent<V7Position>();
        w.RegisterSparseComponent<V7StableAnchor>();
        w.RegisterComponent<V7Link>();
        w.EnableChangeTracking<V7Position>();
        w.EnableChangeTracking<V7StableAnchor>();
        w.EnableChangeTracking<V7Link>();
    };
    reg_world(src);
    reg_world(dst);

    SnapshotManager mgr;
    mgr.RegisterSerializable<V7Position>("v07.Position");
    mgr.RegisterSerializable<V7StableAnchor>("v07.StableAnchor");
    mgr.RegisterSerializable<V7Link>("v07.Link");

    // 1. 0-entity snapshot round-trip
    {
        WorldSnapshot empty_snap = mgr.CaptureSnapshot(src);
        CHECK(empty_snap.Validate());
        CHECK_EQ(empty_snap.header.entity_count, 0u);
        SnapshotEntityMap empty_map = mgr.RestoreSnapshot(dst, empty_snap);
        CHECK_EQ(dst.GetAliveEntityCount(), 0u);
        CHECK_EQ(empty_map.Size(), 0u);
    }

    // 2. StableSparse pointer stability across ApplyDelta
    Entity anchored = src.Create("anchored");
    src.Add<V7StableAnchor>(anchored).slot_id = 10;
    Entity recycled = src.Create("recycled");
    src.Add<V7Position>(recycled, 1.f, 1.f);

    WorldSnapshot base = mgr.CaptureSnapshot(src);
    const ChangeVersion v0 = src.GetChangeVersion();
    SnapshotEntityMap map = mgr.RestoreSnapshot(dst, base);

    const Entity dst_anchored = dst.Find("anchored");
    const V7StableAnchor* ptr_before = &dst.Get<V7StableAnchor>(dst_anchored);
    CHECK_EQ(ptr_before->slot_id, 10);

    // Mutate StableSparse in src using Patch
    src.Patch<V7StableAnchor>(anchored, [](V7StableAnchor& a) { a.slot_id = 999; });

    // Create + destroy ephemeral entity in same delta window
    Entity ephemeral = src.Create("ephemeral");
    src.Add<V7Position>(ephemeral, 5.f, 5.f);
    src.Destroy(ephemeral);

    // Destroy & recycle slot (bumped generation!)
    src.Destroy(recycled);
    Entity recycled_v2 = src.Create("recycled");
    src.Add<V7Position>(recycled_v2, 88.f, 99.f);

    // Two newly created entities referencing EACH OTHER in the same delta!
    Entity fresh_a = src.Create("fresh_a");
    Entity fresh_b = src.Create("fresh_b");
    src.Add<V7Link>(fresh_a, fresh_b, Entity::Null);
    src.Add<V7Link>(fresh_b, fresh_a, fresh_a);

    DeltaSnapshot delta = mgr.CaptureDelta(src, v0);
    CHECK(delta.Validate());

    // DeltaSnapshot::ToBytes / FromBytes round-trip
    const std::vector<std::byte> delta_wire = delta.ToBytes();
    const DeltaSnapshot decoded_delta = DeltaSnapshot::FromBytes(delta_wire);
    CHECK(decoded_delta.Validate());

    mgr.ApplyDelta(dst, decoded_delta, map);

    // StableSparse address MUST remain identical!
    const V7StableAnchor* ptr_after = &dst.Get<V7StableAnchor>(dst_anchored);
    CHECK(ptr_before == ptr_after);
    CHECK_EQ(ptr_after->slot_id, 999);

    // Ephemeral entity must not exist
    CHECK(!dst.Find("ephemeral").IsValid());

    // Recycled slot synced cleanly
    const Entity dst_recycled = dst.Find("recycled");
    CHECK(dst.IsAlive(dst_recycled));
    CHECK_EQ(dst.Get<V7Position>(dst_recycled).x, 88.f);
    CHECK_EQ(dst.Get<V7Position>(dst_recycled).y, 99.f);

    // Mutual references between two brand-new entities in the same delta
    const Entity dst_a = dst.Find("fresh_a");
    const Entity dst_b = dst.Find("fresh_b");
    CHECK(dst.IsAlive(dst_a));
    CHECK(dst.IsAlive(dst_b));
    CHECK(dst.Get<V7Link>(dst_a).target == dst_b);
    CHECK(dst.Get<V7Link>(dst_b).target == dst_a);
    CHECK(dst.Get<V7Link>(dst_b).parent == dst_a);
}

} // namespace
