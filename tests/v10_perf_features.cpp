// v1.0+ core hot-path optimization & ComponentLookup<T> unit tests.
#include <ekit/ekit.hpp>
#include <ekit/diagnostics.hpp>

#include "test_framework.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using ekit::ComponentLookup;
using ekit::Entity;
using ekit::EkitException;
using ekit::World;

// Various component sizes & alignments to exercise CopyBytesFast (4, 8, 16, fallback)
// and PushRowUninitialized + over-aligned AlignedBytes columns.
struct V10Byte1 {
    std::uint8_t v = 0;
    EKIT_COMPONENT(V10Byte1);
};
static_assert(sizeof(V10Byte1) == 1);

struct V10Bytes2 {
    std::uint16_t v = 0;
    EKIT_COMPONENT(V10Bytes2);
};
static_assert(sizeof(V10Bytes2) == 2);

struct V10Bytes4 {
    std::uint32_t v = 0;
    EKIT_COMPONENT(V10Bytes4);
};
static_assert(sizeof(V10Bytes4) == 4);

struct V10Bytes8 {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V10Bytes8);
};
static_assert(sizeof(V10Bytes8) == 8);

struct V10Bytes16 {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    EKIT_COMPONENT(V10Bytes16);
};
static_assert(sizeof(V10Bytes16) == 16);

struct V10Bytes24 {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t c = 0;
    EKIT_COMPONENT(V10Bytes24);
};
static_assert(sizeof(V10Bytes24) == 24);

struct alignas(64) V10Aligned64 {
    std::array<std::uint64_t, 8> lanes{};
    EKIT_COMPONENT(V10Aligned64);
};
static_assert(sizeof(V10Aligned64) == 64 && alignof(V10Aligned64) == 64);

struct V10SparseData {
    int id = 0;
    std::string label;
    EKIT_COMPONENT(V10SparseData);
};

struct V10StableSparse {
    int token = 0;
    V10StableSparse() = default;
    explicit V10StableSparse(int t) : token(t) {}
    V10StableSparse(const V10StableSparse&) = delete;
    V10StableSparse& operator=(const V10StableSparse&) = delete;
    V10StableSparse(V10StableSparse&&) = delete;
    V10StableSparse& operator=(V10StableSparse&&) = delete;
    EKIT_STABLE_SPARSE_COMPONENT(V10StableSparse);
};

struct V10DenseTag {
    EKIT_TAG(V10DenseTag);
};

struct V10SparseTag {
    EKIT_TAG(V10SparseTag);
};

struct V10Unregistered {
    int unused = 0;
    EKIT_COMPONENT(V10Unregistered);
};

struct V10DensePos {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V10DensePos);
};

struct V10Resource {
    int tick = 0;
    EKIT_RESOURCE(V10Resource);
};

// ---------------------------------------------------------------------------
// 1. ComponentLookup<T> & ComponentLookup<const T>
// ---------------------------------------------------------------------------

TEST(v10_component_lookup_dense_sparse_stable_and_const) {
    World world;
    world.RegisterComponents<V10Bytes8, V10Bytes16>();
    world.RegisterSparseComponents<V10SparseData, V10StableSparse>();
    world.RegisterTag<V10DenseTag>();
    world.RegisterSparseTag<V10SparseTag>();

    // Default-constructed lookup is invalid.
    ComponentLookup<V10Bytes8> empty_lookup;
    CHECK(!empty_lookup.IsValid());
    CHECK(!static_cast<bool>(empty_lookup));

    // Unregistered & tag types are rejected at lookup construction time.
    CHECK_THROWS_AS(world.GetComponentLookup<V10Unregistered>(), EkitException);
    CHECK_THROWS_AS(world.GetComponentLookup<V10DenseTag>(), EkitException);
    CHECK_THROWS_AS(world.GetComponentLookup<V10SparseTag>(), EkitException);

    const World& cw = world;
    CHECK_THROWS_AS(cw.GetComponentLookup<V10Unregistered>(), EkitException);
    CHECK_THROWS_AS(cw.GetComponentLookup<V10DenseTag>(), EkitException);
    CHECK_THROWS_AS(cw.GetComponentLookup<V10SparseTag>(), EkitException);

    auto dense_lookup = world.GetComponentLookup<V10Bytes8>();
    auto dense_ro = world.GetComponentLookup<const V10Bytes8>();
    auto dense_ro_from_const = cw.GetComponentLookup<V10Bytes8>();
    ComponentLookup<const V10Bytes8> dense_ro_converted = dense_lookup;
    static_assert(std::is_same_v<decltype(dense_ro_from_const), ComponentLookup<const V10Bytes8>>);
    static_assert(std::is_trivially_copyable_v<ComponentLookup<V10Bytes8>>);

    auto sparse_lookup = world.GetComponentLookup<V10SparseData>();
    auto sparse_ro = cw.GetComponentLookup<V10SparseData>();
    auto stable_lookup = world.GetComponentLookup<V10StableSparse>();

    CHECK(dense_lookup.IsValid() && !dense_lookup.IsSparse());
    CHECK(dense_ro.IsValid() && !dense_ro.IsSparse());
    CHECK(dense_ro_converted.IsValid() && !dense_ro_converted.IsSparse());
    CHECK(sparse_lookup.IsValid() && sparse_lookup.IsSparse());
    CHECK(sparse_ro.IsValid() && sparse_ro.IsSparse());
    CHECK(stable_lookup.IsValid() && stable_lookup.IsSparse());

    // Null entity checks.
    CHECK(!dense_lookup.Has(Entity::Null));
    CHECK(dense_lookup.TryGet(Entity::Null) == nullptr);
    CHECK_THROWS_AS(dense_lookup.Get(Entity::Null), EkitException);
    CHECK(!sparse_lookup.Has(Entity::Null));
    CHECK(sparse_lookup.TryGet(Entity::Null) == nullptr);
    CHECK_THROWS_AS(sparse_lookup.Get(Entity::Null), EkitException);

    Entity e1 = world.Create();
    Entity e2 = world.Create();
    world.Add<V10Bytes8>(e1, 1.5f, 2.5f);
    world.Add<V10SparseData>(e1, 10, std::string("alpha"));
    auto& stable_ref = world.Add<V10StableSparse>(e1, 77);

    // Present entity checks.
    CHECK(dense_lookup.Has(e1));
    CHECK(dense_ro.Has(e1));
    CHECK(dense_ro_from_const.Has(e1));
    CHECK(dense_ro_converted.Has(e1));
    CHECK(dense_lookup.TryGet(e1) != nullptr);
    CHECK_EQ(dense_lookup.Get(e1).x, 1.5f);
    CHECK_EQ(dense_ro.Get(e1).y, 2.5f);

    dense_lookup.Get(e1).x = 9.0f;
    CHECK_EQ(dense_ro_from_const.Get(e1).x, 9.0f);

    CHECK(sparse_lookup.Has(e1));
    CHECK(sparse_ro.Has(e1));
    CHECK_EQ(sparse_lookup.Get(e1).id, 10);
    CHECK(sparse_ro.Get(e1).label == "alpha");
    sparse_lookup.Get(e1).id = 42;
    CHECK_EQ(world.Get<V10SparseData>(e1).id, 42);

    CHECK(stable_lookup.Has(e1));
    CHECK(stable_lookup.TryGet(e1) == &stable_ref);
    CHECK_EQ(stable_lookup.Get(e1).token, 77);

    // Alive entity without the components.
    CHECK(!dense_lookup.Has(e2));
    CHECK(dense_lookup.TryGet(e2) == nullptr);
    CHECK_THROWS_AS(dense_lookup.Get(e2), EkitException);
    CHECK(!sparse_lookup.Has(e2));
    CHECK(sparse_lookup.TryGet(e2) == nullptr);
    CHECK_THROWS_AS(sparse_lookup.Get(e2), EkitException);
    CHECK(!stable_lookup.Has(e2));
    CHECK(stable_lookup.TryGet(e2) == nullptr);
    CHECK_THROWS_AS(stable_lookup.Get(e2), EkitException);

    // Destroy e1 and recycle slot into e3 -> stale e1 must never match!
    world.Destroy(e1);
    CHECK(!dense_lookup.Has(e1));
    CHECK(dense_lookup.TryGet(e1) == nullptr);
    CHECK_THROWS_AS(dense_lookup.Get(e1), EkitException);
    CHECK(!sparse_lookup.Has(e1));
    CHECK(sparse_lookup.TryGet(e1) == nullptr);
    CHECK_THROWS_AS(sparse_lookup.Get(e1), EkitException);

    Entity e3 = world.Create();
    CHECK_EQ(e3.GetIndex(), e1.GetIndex());
    CHECK(e3.GetGeneration() != e1.GetGeneration());
    world.Add<V10Bytes8>(e3, 100.f, 200.f);
    world.Add<V10SparseData>(e3, 999, std::string("recycled"));
    world.Add<V10StableSparse>(e3, 888);

    // Stale e1 still rejected while recycled e3 succeeds!
    CHECK(!dense_lookup.Has(e1));
    CHECK(dense_lookup.TryGet(e1) == nullptr);
    CHECK_THROWS_AS(dense_lookup.Get(e1), EkitException);
    CHECK(!sparse_lookup.Has(e1));
    CHECK(sparse_lookup.TryGet(e1) == nullptr);
    CHECK_THROWS_AS(sparse_lookup.Get(e1), EkitException);
    CHECK(!stable_lookup.Has(e1));
    CHECK(stable_lookup.TryGet(e1) == nullptr);

    CHECK(dense_lookup.Has(e3));
    CHECK_EQ(dense_lookup.Get(e3).x, 100.f);
    CHECK(sparse_lookup.Has(e3));
    CHECK_EQ(sparse_lookup.Get(e3).id, 999);
    CHECK(stable_lookup.Has(e3));
    CHECK_EQ(stable_lookup.Get(e3).token, 888);

    CHECK(world.Validate().ok);
}

TEST(v10_component_lookup_survives_growth_reallocation_and_trim) {
    World world;
    world.RegisterComponents<V10Bytes8, V10Bytes16>();
    world.RegisterSparseComponent<V10SparseData>();

    // Acquire lookups BEFORE any entities, reserves, or archetypes exist.
    auto dense_lookup = world.GetComponentLookup<V10Bytes8>();
    auto sparse_lookup = world.GetComponentLookup<V10SparseData>();

    world.ReserveEntities(2000);
    world.ReserveArchetype<V10Bytes8>(64);

    std::vector<Entity> ents;
    ents.reserve(1024);
    for (int i = 0; i < 1024; ++i) {
        Entity e = world.Create();
        world.Add<V10Bytes8>(e, static_cast<float>(i), static_cast<float>(i * 2));
        if (i % 3 == 0) {
            // Forces new archetype {V10Bytes8, V10Bytes16} and column reallocations.
            world.Add<V10Bytes16>(e, static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(i + 1));
        }
        if (i % 2 == 0) {
            world.Add<V10SparseData>(e, i, std::string("s"));
        }
        ents.push_back(e);
    }

    // Force records_ reallocation beyond initial ReserveEntities(2000).
    for (int i = 0; i < 2500; ++i) {
        (void)world.Create();
    }

    // Verify lookups still read exact values after records_ + archetype + column reallocations.
    for (int i = 0; i < 1024; ++i) {
        Entity e = ents[static_cast<std::size_t>(i)];
        CHECK(dense_lookup.Has(e));
        CHECK_EQ(dense_lookup.Get(e).x, static_cast<float>(i));
        CHECK_EQ(dense_lookup.Get(e).y, static_cast<float>(i * 2));
        CHECK_EQ(sparse_lookup.Has(e), (i % 2 == 0));
        if (i % 2 == 0) {
            CHECK_EQ(sparse_lookup.Get(e).id, i);
        }
    }

    // Remove half the entities and call TrimExcess() + TrimExcess<V10Bytes8>() to reallocate/shrink columns.
    for (int i = 0; i < 512; ++i) {
        world.Destroy(ents[static_cast<std::size_t>(i)]);
    }
    world.TrimExcess<V10Bytes8>();
    world.TrimExcess();
    CHECK(world.Validate().ok);

    for (int i = 0; i < 1024; ++i) {
        Entity e = ents[static_cast<std::size_t>(i)];
        if (i < 512) {
            CHECK(!dense_lookup.Has(e));
            CHECK(dense_lookup.TryGet(e) == nullptr);
            CHECK(!sparse_lookup.Has(e));
            CHECK(sparse_lookup.TryGet(e) == nullptr);
        } else {
            CHECK(dense_lookup.Has(e));
            CHECK_EQ(dense_lookup.Get(e).x, static_cast<float>(i));
            CHECK_EQ(sparse_lookup.Has(e), (i % 2 == 0));
            if (i % 2 == 0) {
                CHECK_EQ(sparse_lookup.Get(e).id, i);
            }
        }
    }

    world.ClearAll();
    world.TrimExcess();
    CHECK(world.Validate().ok);
    for (Entity e : ents) {
        CHECK(!dense_lookup.Has(e));
        CHECK(!sparse_lookup.Has(e));
    }
}

// ---------------------------------------------------------------------------
// 2. Generation-Packed Sparse Access & Swap-and-Pop Generation Preservation
// ---------------------------------------------------------------------------

TEST(v10_generation_packed_sparse_swap_and_recycle) {
    World world;
    world.RegisterSparseComponents<V10SparseData, V10StableSparse>();

    // Create entities and recycle several so entities have distinct generations (1, 2, 3...).
    std::vector<Entity> stale_handles;
    std::vector<Entity> live_handles;

    for (int i = 0; i < 64; ++i) {
        Entity e = world.Create();
        world.Add<V10SparseData>(e, i, "gen1");
        world.Add<V10StableSparse>(e, i * 10);
        if (i % 2 == 0) {
            stale_handles.push_back(e);
            world.Destroy(e);
            Entity recycled = world.Create();
            CHECK_EQ(recycled.GetIndex(), e.GetIndex());
            CHECK_EQ(recycled.GetGeneration(), e.GetGeneration() + 1u);
            world.Add<V10SparseData>(recycled, i + 1000, "gen2");
            world.Add<V10StableSparse>(recycled, i * 10 + 1);
            live_handles.push_back(recycled);
        } else {
            live_handles.push_back(e);
        }
    }

    // Trigger swap-and-pop inside ComponentStorage<V10SparseData> by removing front/middle entities.
    // The moved-from-back entities MUST preserve their upper 32-bit generation in sparse_!
    for (std::size_t i = 0; i < 20; ++i) {
        CHECK(world.Remove<V10SparseData>(live_handles[i]));
        CHECK(!world.Has<V10SparseData>(live_handles[i]));
        CHECK(world.TryGet<V10SparseData>(live_handles[i]) == nullptr);
    }

    // Verify all remaining live handles still pass generation-verified Has/TryGet/Get!
    for (std::size_t i = 20; i < live_handles.size(); ++i) {
        Entity e = live_handles[i];
        CHECK(world.Has<V10SparseData>(e));
        auto* ptr = world.TryGet<V10SparseData>(e);
        CHECK(ptr != nullptr);
        const int expected = (i % 2 == 0) ? (static_cast<int>(i) + 1000) : static_cast<int>(i);
        CHECK_EQ(ptr->id, expected);
        CHECK_EQ(world.Get<V10SparseData>(e).id, expected);
    }

    // Every stale handle must fail Has/TryGet/Get even though its slot index holds a live component.
    for (Entity stale : stale_handles) {
        CHECK(!world.Has<V10SparseData>(stale));
        CHECK(world.TryGet<V10SparseData>(stale) == nullptr);
        CHECK_THROWS_AS(world.Get<V10SparseData>(stale), EkitException);
        CHECK(!world.Has<V10StableSparse>(stale));
        CHECK(world.TryGet<V10StableSparse>(stale) == nullptr);
        CHECK_THROWS_AS(world.Get<V10StableSparse>(stale), EkitException);
    }

    // Also verify CreateWith, CreateManyWith, and AddRange pack generations into sparse_.
    Entity cw_ent = world.CreateWith(V10SparseData{777, "create_with"});
    CHECK(world.Has<V10SparseData>(cw_ent));
    CHECK_EQ(world.Get<V10SparseData>(cw_ent).id, 777);

    auto batch = world.CreateManyWith<V10SparseData>(8, [](Entity e, V10SparseData& s) {
        s.id = static_cast<int>(e.GetIndex());
        s.label = "batch";
    });
    for (Entity e : batch) {
        CHECK(world.Has<V10SparseData>(e));
        CHECK_EQ(world.Get<V10SparseData>(e).id, static_cast<int>(e.GetIndex()));
    }

    Entity ar_ent = world.Create();
    world.AddRange(ar_ent, V10SparseData{555, "add_range"});
    CHECK(world.Has<V10SparseData>(ar_ent));
    CHECK_EQ(world.Get<V10SparseData>(ar_ent).id, 555);

    CHECK(world.Validate().ok);
    CHECK(world.ValidateStorage<V10SparseData>().ok);
    CHECK(world.ValidateStorage<V10StableSparse>().ok);
}

// ---------------------------------------------------------------------------
// 3. PushRowUninitialized + CopyBytesFast across 1/2/4/8/16/24/64B (over-aligned)
// ---------------------------------------------------------------------------

TEST(v10_push_row_uninitialized_and_copy_bytes_fast_all_sizes) {
    World world;
    world.RegisterComponents<V10Byte1, V10Bytes2, V10Bytes4, V10Bytes8, V10Bytes16, V10Bytes24, V10Aligned64>();
    world.RegisterTag<V10DenseTag>();

    constexpr int N = 128;
    std::vector<Entity> ents;
    ents.reserve(N);

    for (int i = 0; i < N; ++i) {
        Entity e = world.Create();
        world.Add<V10Byte1>(e, static_cast<std::uint8_t>(i & 0xFF));
        world.Add<V10Bytes2>(e, static_cast<std::uint16_t>(i * 3 + 1));
        world.Add<V10Bytes4>(e, static_cast<std::uint32_t>(i * 101 + 7));
        world.Add<V10Bytes8>(e, static_cast<float>(i) + 0.25f, static_cast<float>(i) - 0.5f);
        world.Add<V10Bytes16>(e, static_cast<std::uint64_t>(i) * 17ULL,
                              static_cast<std::uint64_t>(i) * 31ULL + 9ULL);
        world.Add<V10Bytes24>(e, static_cast<std::uint64_t>(i + 1),
                              static_cast<std::uint64_t>(i + 2),
                              static_cast<std::uint64_t>(i + 3));
        V10Aligned64 aligned{};
        for (std::size_t lane = 0; lane < 8; ++lane) {
            aligned.lanes[lane] = static_cast<std::uint64_t>(i) * 100ULL + lane;
        }
        world.Add<V10Aligned64>(e, aligned);
        if (i % 2 == 0) {
            world.AddTag<V10DenseTag>(e);
        }
        ents.push_back(e);
    }

    CHECK(world.Validate().ok);

    // Verify all 7 sizes + 64B alignment survived multi-step archetype transitions.
    auto check_entity = [&](Entity e, int i, bool expect_b24, bool expect_tag) {
        CHECK_EQ(world.Get<V10Byte1>(e).v, static_cast<std::uint8_t>(i & 0xFF));
        CHECK_EQ(world.Get<V10Bytes2>(e).v, static_cast<std::uint16_t>(i * 3 + 1));
        CHECK_EQ(world.Get<V10Bytes4>(e).v, static_cast<std::uint32_t>(i * 101 + 7));
        CHECK_EQ(world.Get<V10Bytes8>(e).x, static_cast<float>(i) + 0.25f);
        CHECK_EQ(world.Get<V10Bytes8>(e).y, static_cast<float>(i) - 0.5f);
        CHECK_EQ(world.Get<V10Bytes16>(e).a, static_cast<std::uint64_t>(i) * 17ULL);
        CHECK_EQ(world.Get<V10Bytes16>(e).b, static_cast<std::uint64_t>(i) * 31ULL + 9ULL);
        if (expect_b24) {
            CHECK_EQ(world.Get<V10Bytes24>(e).a, static_cast<std::uint64_t>(i + 1));
            CHECK_EQ(world.Get<V10Bytes24>(e).b, static_cast<std::uint64_t>(i + 2));
            CHECK_EQ(world.Get<V10Bytes24>(e).c, static_cast<std::uint64_t>(i + 3));
        }
        const auto& a64 = world.Get<V10Aligned64>(e);
        CHECK_EQ(reinterpret_cast<std::uintptr_t>(&a64) % 64u, 0u);
        for (std::size_t lane = 0; lane < 8; ++lane) {
            CHECK_EQ(a64.lanes[lane], static_cast<std::uint64_t>(i) * 100ULL + lane);
        }
        CHECK_EQ(world.HasTag<V10DenseTag>(e), expect_tag);
    };

    for (int i = 0; i < N; ++i) {
        check_entity(ents[static_cast<std::size_t>(i)], i, true, (i % 2 == 0));
    }

    // Remove V10Bytes24 from half the entities (exercises RemoveDense + CopyRow swap-and-pop + CopyBytesFast).
    for (int i = 0; i < N; i += 2) {
        CHECK(world.Remove<V10Bytes24>(ents[static_cast<std::size_t>(i)]));
    }
    // RemoveRange on a subset.
    for (int i = 1; i < 20; i += 2) {
        CHECK_EQ((world.RemoveRange<V10Bytes24, V10DenseTag>(ents[static_cast<std::size_t>(i)])), 1u);
    }

    world.TrimExcess();
    CHECK(world.Validate().ok);

    for (int i = 0; i < N; ++i) {
        const bool had_b24 = (i % 2 != 0) && (i >= 20);
        const bool had_tag = (i % 2 == 0);
        check_entity(ents[static_cast<std::size_t>(i)], i, had_b24, had_tag);
    }
}

TEST(v10_aligned_bytes_and_archetype_reallocation_flags) {
    ekit::AlignedBytes buf(64);
    CHECK(buf.Data() == nullptr);
    CHECK(!buf.TrimExcess()); // already empty & null -> no pointer change
    CHECK(buf.Reserve(64));   // null -> allocated
    CHECK(!buf.Reserve(32));  // already >= 32 -> no realloc
    buf.GrowUninitialized(64);
    CHECK_EQ(buf.Size(), 64u);
    CHECK(!buf.TrimExcess()); // size == capacity -> no realloc
    CHECK(buf.Reserve(128));  // grows -> realloc
    CHECK(buf.TrimExcess());  // capacity 128 > size 64 -> shrinks & reallocs
    buf.Clear();
    CHECK(buf.TrimExcess());  // size == 0 && data != null -> releases & changes pointer
    CHECK(buf.Data() == nullptr);

    ekit::Archetype arch;
    arch.types = {1};
    arch.sizes = {sizeof(std::uint64_t)};
    arch.aligns = {alignof(std::uint64_t)};
    arch.columns.emplace_back(alignof(std::uint64_t));
    arch.BuildColumnLookup();

    CHECK(arch.Reserve(4));   // initial alloc
    CHECK(!arch.Reserve(4));  // no realloc
    for (ekit::EntityId id = 1; id <= 4; ++id) {
        CHECK(!arch.PushRowUninitialized(id));
        arch.Write<std::uint64_t>(0, static_cast<std::size_t>(id - 1), id * 11ULL);
    }
    // 5th row exceeds capacity 4 -> reallocates and returns true!
    CHECK(arch.PushRowUninitialized(5));
    arch.Write<std::uint64_t>(0, 4, 55ULL);
    for (std::size_t r = 0; r < 5; ++r) {
        CHECK_EQ(arch.Column<std::uint64_t>(0)[r], (r + 1) * 11ULL);
    }
}

// ---------------------------------------------------------------------------
// 4. Inline Variable Template Type IDs & EntityRecord Invariants
// ---------------------------------------------------------------------------

TEST(v10_type_id_inline_slots_and_world_validate) {
    CHECK_EQ(ekit::ComponentTypeIdOf<V10Unregistered>(), ekit::kInvalidComponentTypeId);

    World w1;
    World w2;
    const auto id1 = w1.RegisterComponent<V10Bytes4>();
    const auto id2 = w2.RegisterComponent<V10Bytes4>();
    CHECK_EQ(id1, id2);
    CHECK_EQ(ekit::ComponentTypeIdOf<V10Bytes4>(), id1);
    CHECK_EQ(ekit::ComponentTypeIdOf<const V10Bytes4>(), id1);

    w1.RegisterResource<V10Resource>(7);
    w2.RegisterResource<V10Resource>(9);
    CHECK_EQ(w1.GetResourceTypeId<V10Resource>(), w2.GetResourceTypeId<V10Resource>());
    CHECK_EQ(ekit::ResourceTypeIdOf<V10Resource>(), w1.GetResourceTypeId<V10Resource>());
    CHECK_EQ(ekit::ResourceTypeIdOf<const V10Resource>(), w1.GetResourceTypeId<V10Resource>());

    // Stress scalar Create/Destroy/Name/Add/Remove + Validate (including DenseColumnPtrs).
    w1.RegisterComponent<V10Bytes8>();
    w1.RegisterSparseComponent<V10SparseData>();
    std::vector<Entity> created;
    for (int i = 0; i < 100; ++i) {
        Entity e = (i % 5 == 0) ? w1.Create("ent_" + std::to_string(i)) : w1.Create();
        if (i % 2 == 0) w1.Add<V10Bytes4>(e, static_cast<std::uint32_t>(i));
        if (i % 3 == 0) w1.Add<V10Bytes8>(e, static_cast<float>(i), 1.f);
        if (i % 4 == 0) w1.Add<V10SparseData>(e, i, "sp");
        created.push_back(e);
    }
    CHECK(w1.Validate().ok);

    for (int i = 0; i < 50; ++i) {
        w1.Destroy(created[static_cast<std::size_t>(i * 2)]);
    }
    CHECK(w1.Validate().ok);

    auto recreated = w1.CreateMany(75);
    CHECK_EQ(recreated.size(), 75u);
    CHECK(w1.Validate().ok);
}

// ---------------------------------------------------------------------------
// 5. P0 Hot-Path Review Regressions
// ---------------------------------------------------------------------------

TEST(v10_non_trivial_sparse_set_and_overwrite) {
    World world;
    world.RegisterSparseComponent<V10SparseData>();

    Entity e = world.Create();
    // Insert path via World::Set<T> on non-trivially-copyable sparse type.
    V10SparseData& inserted = world.Set<V10SparseData>(e, 11, std::string("first"));
    CHECK_EQ(inserted.id, 11);
    CHECK(inserted.label == "first");
    CHECK(world.Has<V10SparseData>(e));
    CHECK_EQ(world.Get<V10SparseData>(e).id, 11);
    CHECK(world.Get<V10SparseData>(e).label == "first");

    // Overwrite path via World::Set<T> on existing non-trivially-copyable sparse type.
    V10SparseData& updated = world.Set<V10SparseData>(e, 22, std::string("second"));
    CHECK(&updated == &world.Get<V10SparseData>(e));
    CHECK_EQ(updated.id, 22);
    CHECK(updated.label == "second");

    // Verify AddOrReplace alias as well.
    V10SparseData& replaced = world.AddOrReplace<V10SparseData>(e, 33, std::string("third"));
    CHECK_EQ(replaced.id, 33);
    CHECK(replaced.label == "third");
    CHECK(world.Validate().ok);
}

TEST(v10_unbound_component_lookup_safe_guard) {
    World world;
    world.RegisterComponent<V10DensePos>();
    world.RegisterSparseComponent<V10SparseData>();

    Entity e = world.Create();
    world.Add<V10DensePos>(e, 3.f, 4.f);
    world.Add<V10SparseData>(e, 7, std::string("bound"));

    ComponentLookup<V10DensePos> unbound_dense;
    CHECK(!unbound_dense.IsValid());
    CHECK(!unbound_dense.Has(Entity::Null));
    CHECK(unbound_dense.TryGet(Entity::Null) == nullptr);
    CHECK_THROWS_AS(unbound_dense.Get(Entity::Null), EkitException);
    CHECK(!unbound_dense.Has(e));
    CHECK(unbound_dense.TryGet(e) == nullptr);
    CHECK_THROWS_AS(unbound_dense.Get(e), EkitException);

    ComponentLookup<const V10DensePos> unbound_ro = unbound_dense;
    CHECK(!unbound_ro.Has(Entity::Null));
    CHECK(unbound_ro.TryGet(Entity::Null) == nullptr);
    CHECK_THROWS_AS(unbound_ro.Get(Entity::Null), EkitException);
    CHECK(!unbound_ro.Has(e));
    CHECK(unbound_ro.TryGet(e) == nullptr);
    CHECK_THROWS_AS(unbound_ro.Get(e), EkitException);

    ComponentLookup<V10SparseData> unbound_sparse;
    CHECK(!unbound_sparse.Has(Entity::Null));
    CHECK(unbound_sparse.TryGet(Entity::Null) == nullptr);
    CHECK_THROWS_AS(unbound_sparse.Get(Entity::Null), EkitException);
    CHECK(!unbound_sparse.Has(e));
    CHECK(unbound_sparse.TryGet(e) == nullptr);
    CHECK_THROWS_AS(unbound_sparse.Get(e), EkitException);
}

TEST(v10_direct_has_for_dense_and_sparse_tags) {
    World world;
    world.RegisterTag<V10DenseTag>();
    world.RegisterSparseTag<V10SparseTag>();

    Entity e1 = world.Create();
    Entity e2 = world.Create();

    CHECK(!world.Has<V10DenseTag>(Entity::Null));
    CHECK(!world.Has<V10SparseTag>(Entity::Null));
    CHECK(!world.Has<V10DenseTag>(e1));
    CHECK(!world.Has<V10SparseTag>(e1));

    world.AddTag<V10DenseTag>(e1);
    world.AddTag<V10SparseTag>(e1);

    CHECK(world.Has<V10DenseTag>(e1));
    CHECK(world.Has<V10SparseTag>(e1));
    CHECK(!world.Has<V10DenseTag>(e2));
    CHECK(!world.Has<V10SparseTag>(e2));
    CHECK(world.Validate().ok);

    // Destroy & recycle e1 -> stale handle must report false on direct Has<Tag>.
    world.Destroy(e1);
    Entity recycled = world.Create();
    CHECK_EQ(recycled.GetIndex(), e1.GetIndex());
    world.AddTag<V10DenseTag>(recycled);
    world.AddTag<V10SparseTag>(recycled);

    CHECK(!world.Has<V10DenseTag>(e1));
    CHECK(!world.Has<V10SparseTag>(e1));
    CHECK(world.Has<V10DenseTag>(recycled));
    CHECK(world.Has<V10SparseTag>(recycled));

    CHECK(world.RemoveTag<V10DenseTag>(recycled));
    CHECK(world.RemoveTag<V10SparseTag>(recycled));
    CHECK(!world.Has<V10DenseTag>(recycled));
    CHECK(!world.Has<V10SparseTag>(recycled));
    CHECK(world.Validate().ok);
}

TEST(v10_reserve_archetype_trim_excess_and_validate) {
    World world;
    world.RegisterComponent<V10DensePos>();

    world.ReserveArchetype<V10DensePos>(1000);
    CHECK(world.Validate().ok);

    world.TrimExcess<V10DensePos>();
    CHECK(world.Validate().ok);

    // Ensure archetype remains usable after reserve -> trim release cycle.
    Entity e = world.Create();
    world.Add<V10DensePos>(e, 12.5f, -3.5f);
    CHECK(world.Has<V10DensePos>(e));
    CHECK_EQ(world.Get<V10DensePos>(e).x, 12.5f);
    CHECK_EQ(world.Get<V10DensePos>(e).y, -3.5f);
    CHECK(world.Validate().ok);

    // Zero-size CopyBytesFast(nullptr, nullptr, 0) must be a safe no-op.
    ekit::detail::CopyBytesFast(nullptr, nullptr, 0);
}

} // namespace
