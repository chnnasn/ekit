#include <ekit/ekit.hpp>
#include <ekit/dynamic_buffer.hpp>
#include <ekit/relationship.hpp>
#include <ekit/prefab.hpp>
#include "test_framework.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace v06_test {

// ---------------------------------------------------------------------------
// Test helper types for DynamicBuffer
// ---------------------------------------------------------------------------

struct TrackedString {
    inline static int live_count = 0;
    std::string value;

    TrackedString() : value() { ++live_count; }
    explicit TrackedString(std::string v) : value(std::move(v)) { ++live_count; }
    TrackedString(const TrackedString& o) : value(o.value) { ++live_count; }
    TrackedString(TrackedString&& o) noexcept : value(std::move(o.value)) { ++live_count; }
    TrackedString& operator=(const TrackedString& o) = default;
    TrackedString& operator=(TrackedString&& o) noexcept = default;
    ~TrackedString() { --live_count; }
};

struct alignas(64) OverAlignedItem {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t pad[6]{};
};

struct Waypoint {
    float x = 0.f;
    float y = 0.f;
};

// ---------------------------------------------------------------------------
// Test helper components for Hierarchy / Clone / Prefab
// ---------------------------------------------------------------------------

struct V6Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V6Position);
};

struct V6Velocity {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(V6Velocity);
};

struct V6RuntimeCache {
    int dirty_frames = 0;
    std::string scratch;
    EKIT_COMPONENT(V6RuntimeCache);
};

struct V6TransientDebug {
    int debug_id = 0;
    EKIT_COMPONENT(V6TransientDebug);
};

struct V6SharedMesh {
    std::shared_ptr<int> resource;
    EKIT_COMPONENT(V6SharedMesh);
};

struct V6DeepPayload {
    std::unique_ptr<int> data;
    EKIT_COMPONENT(V6DeepPayload);
};

struct V6Links {
    ekit::Entity primary{};
    std::vector<ekit::Entity> refs;
    EKIT_COMPONENT(V6Links);
};

struct V6FollowTarget {
    ekit::Entity entity{};
    EKIT_COMPONENT(V6FollowTarget);
};

struct V6EnableableBuff {
    float multiplier = 1.f;
    EKIT_COMPONENT(V6EnableableBuff);
    EKIT_ENABLEABLE();
};

struct V6EnemyTag {
    EKIT_TAG(V6EnemyTag);
};

struct V6Label {
    std::string name;
    EKIT_COMPONENT(V6Label);
};

// Regression helper types
struct CopyOnlyItem {
    int value = 0;
    explicit CopyOnlyItem(int v = 0) : value(v) {}
    CopyOnlyItem(const CopyOnlyItem& o) : value(o.value) {}
    CopyOnlyItem& operator=(const CopyOnlyItem& o) {
        value = o.value;
        return *this;
    }
    CopyOnlyItem(CopyOnlyItem&&) = delete;
    CopyOnlyItem& operator=(CopyOnlyItem&&) = delete;
};

struct ThrowingItem {
    inline static int live_count = 0;
    inline static int copies_until_throw = -1;
    int value = 0;

    explicit ThrowingItem(int v = 0) : value(v) { ++live_count; }
    ThrowingItem(const ThrowingItem& o) : value(o.value) {
        if (copies_until_throw == 0) {
            throw std::runtime_error("ThrowingItem copy failed");
        }
        if (copies_until_throw > 0) {
            --copies_until_throw;
        }
        ++live_count;
    }
    ThrowingItem(ThrowingItem&& o) : value(o.value) {
        if (copies_until_throw == 0) {
            throw std::runtime_error("ThrowingItem move failed");
        }
        if (copies_until_throw > 0) {
            --copies_until_throw;
        }
        ++live_count;
    }
    ThrowingItem& operator=(const ThrowingItem&) = default;
    ThrowingItem& operator=(ThrowingItem&&) = default;
    ~ThrowingItem() { --live_count; }
};

struct V6MoveOnlySkipped {
    std::unique_ptr<int> ptr;
    EKIT_COMPONENT(V6MoveOnlySkipped);
};

struct V6MoveOnlyReinit {
    std::unique_ptr<int> ptr;
    EKIT_COMPONENT(V6MoveOnlyReinit);
};

struct V6ThrowingCloneComp {
    inline static int remaining_before_throw = -1;
    int id = 0;
    EKIT_COMPONENT(V6ThrowingCloneComp);
};

struct V6ImmovableStableComp {
    int value = 0;
    V6ImmovableStableComp() = default;
    explicit V6ImmovableStableComp(int v) : value(v) {}
    V6ImmovableStableComp(const V6ImmovableStableComp&) = delete;
    V6ImmovableStableComp& operator=(const V6ImmovableStableComp&) = delete;
    V6ImmovableStableComp(V6ImmovableStableComp&&) = delete;
    V6ImmovableStableComp& operator=(V6ImmovableStableComp&&) = delete;
    EKIT_STABLE_SPARSE_COMPONENT(V6ImmovableStableComp);
};

} // namespace v06_test

// Custom ComponentTraits specializations in namespace ekit
namespace ekit {

template<>
struct ComponentTraits<v06_test::V6RuntimeCache> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Reinitialize;
};

template<>
struct ComponentTraits<v06_test::V6TransientDebug> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Skip;
};

template<>
struct ComponentTraits<v06_test::V6SharedMesh> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Shared;
};

template<>
struct ComponentTraits<v06_test::V6DeepPayload> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::DeepCopy;
    static v06_test::V6DeepPayload Clone(const v06_test::V6DeepPayload& src) {
        v06_test::V6DeepPayload dst;
        if (src.data) {
            dst.data = std::make_unique<int>(*src.data);
        }
        return dst;
    }
};

template<>
struct ComponentTraits<v06_test::V6Links> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::RemapEntity;
    static void RemapEntities(v06_test::V6Links& value, const EntityRemap& remap) {
        value.primary = remap.Map(value.primary);
        for (Entity& ref : value.refs) {
            ref = remap.Map(ref);
        }
    }
};

template<>
struct ComponentTraits<v06_test::V6FollowTarget> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::RemapEntity;
};

template<>
struct ComponentTraits<v06_test::V6MoveOnlySkipped> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Skip;
};

template<>
struct ComponentTraits<v06_test::V6MoveOnlyReinit> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Reinitialize;
};

template<>
struct ComponentTraits<v06_test::V6ThrowingCloneComp> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::DeepCopy;
    static v06_test::V6ThrowingCloneComp Clone(const v06_test::V6ThrowingCloneComp& src) {
        if (v06_test::V6ThrowingCloneComp::remaining_before_throw == 0) {
            throw std::runtime_error("intentional clone failure");
        }
        if (v06_test::V6ThrowingCloneComp::remaining_before_throw > 0) {
            --v06_test::V6ThrowingCloneComp::remaining_before_throw;
        }
        return src;
    }
};

template<>
struct ComponentTraits<v06_test::V6ImmovableStableComp> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::DeepCopy;
    static v06_test::V6ImmovableStableComp Clone(const v06_test::V6ImmovableStableComp& src) {
        return v06_test::V6ImmovableStableComp(src.value);
    }
};

} // namespace ekit

namespace {

using ekit::AddBuffer;
using ekit::Children;
using ekit::CloneBuilder;
using ekit::ClonePolicy;
using ekit::CloneRegistry;
using ekit::ComponentTraits;
using ekit::CreatePrefab;
using ekit::DestroyHierarchyPolicy;
using ekit::DynamicBuffer;
using ekit::EkitException;
using ekit::Entity;
using ekit::EntityRemap;
using ekit::GetBuffer;
using ekit::HasBuffer;
using ekit::Hierarchy;
using ekit::IsComponent;
using ekit::Parent;
using ekit::PrefabTag;
using ekit::RegisterBuffer;
using ekit::RemoveBuffer;
using ekit::TryGetBuffer;
using ekit::World;

using namespace v06_test;

// ===========================================================================
// 1. DynamicBuffer Tests
// ===========================================================================

TEST(v06_dynamic_buffer_inline_and_spill) {
    static_assert(IsComponent<DynamicBuffer<int, 4>>::value);
    static_assert(std::is_same_v<DynamicBuffer<int, 4>::element_type, int>);
    static_assert(DynamicBuffer<int, 4>::inline_capacity == 4);
    static_assert(std::is_nothrow_move_constructible_v<DynamicBuffer<int, 4>>);
    static_assert(std::is_nothrow_move_assignable_v<DynamicBuffer<int, 4>>);

    DynamicBuffer<int, 4> buf;
    CHECK(buf.Empty());
    CHECK_EQ(buf.Size(), std::size_t{0});
    CHECK_EQ(buf.Capacity(), std::size_t{4});
    CHECK(buf.IsInline());

    // Fill up to inline capacity without heap spill.
    for (int i = 0; i < 4; ++i) {
        buf.Add(i * 10);
    }
    CHECK(!buf.Empty());
    CHECK_EQ(buf.Size(), std::size_t{4});
    CHECK_EQ(buf.Capacity(), std::size_t{4});
    CHECK(buf.IsInline());
    CHECK_EQ(buf.Front(), 0);
    CHECK_EQ(buf.Back(), 30);

    // Trigger spill to heap.
    int& fifth = buf.Emplace(40);
    CHECK_EQ(fifth, 40);
    CHECK(!buf.IsInline());
    CHECK_EQ(buf.Size(), std::size_t{5});
    CHECK(buf.Capacity() >= std::size_t{8});

    // Verify all elements survived spill intact via AsSpan and range-for.
    auto sp = buf.AsSpan();
    CHECK_EQ(sp.size(), std::size_t{5});
    int expected = 0;
    for (int v : buf) {
        CHECK_EQ(v, expected);
        expected += 10;
    }

    // Aliased Add (adding an element from inside the buffer while spilling).
    buf.Reserve(buf.Capacity()); // no-op
    while (buf.Size() < buf.Capacity()) {
        buf.Add(buf[0]);
    }
    // Next Add forces reallocation while reading buf[2] (20).
    buf.Add(buf[2]);
    CHECK_EQ(buf.Back(), 20);

    // Bounds-checked At() throws std::out_of_range.
    CHECK_EQ(buf.At(1), 10);
    CHECK_THROWS_AS(buf.At(buf.Size()), std::out_of_range);

    // Clear resets size but retains capacity.
    const std::size_t cap_before_clear = buf.Capacity();
    buf.Clear();
    CHECK(buf.Empty());
    CHECK_EQ(buf.Size(), std::size_t{0});
    CHECK_EQ(buf.Capacity(), cap_before_clear);
    CHECK_THROWS_AS(buf.Front(), std::out_of_range);
    CHECK_THROWS_AS(buf.Back(), std::out_of_range);
}

TEST(v06_dynamic_buffer_non_trivial_and_lifetimes) {
    TrackedString::live_count = 0;
    {
        DynamicBuffer<TrackedString, 2> buf;
        buf.Emplace("alpha");
        buf.Emplace("beta");
        CHECK(buf.IsInline());
        CHECK_EQ(TrackedString::live_count, 2);

        // Spill to heap
        buf.Emplace("gamma");
        CHECK(!buf.IsInline());
        CHECK_EQ(TrackedString::live_count, 3);

        // Copy construction
        DynamicBuffer<TrackedString, 2> copy(buf);
        CHECK_EQ(copy.Size(), std::size_t{3});
        CHECK(copy[0].value == "alpha");
        CHECK(copy[1].value == "beta");
        CHECK(copy[2].value == "gamma");
        CHECK_EQ(TrackedString::live_count, 6);

        // Move construction (steals heap buffer in O(1))
        const TrackedString* old_ptr = copy.Data();
        DynamicBuffer<TrackedString, 2> moved(std::move(copy));
        CHECK(moved.Data() == old_ptr);
        CHECK(copy.Empty());
        CHECK(copy.IsInline());
        CHECK_EQ(TrackedString::live_count, 6);

        // Inline move
        DynamicBuffer<TrackedString, 2> small_a;
        small_a.Emplace("one");
        small_a.Emplace("two");
        CHECK(small_a.IsInline());
        DynamicBuffer<TrackedString, 2> small_b(std::move(small_a));
        CHECK(small_b.IsInline());
        CHECK_EQ(small_b.Size(), std::size_t{2});
        CHECK(small_b[0].value == "one");
        CHECK(small_b[1].value == "two");
        CHECK(small_a.Empty());

        // Copy assignment
        small_a = moved;
        CHECK_EQ(small_a.Size(), std::size_t{3});
        CHECK(small_a[2].value == "gamma");
    }
    // Every constructed TrackedString must have been destroyed cleanly.
    CHECK_EQ(TrackedString::live_count, 0);
}

TEST(v06_dynamic_buffer_move_only_and_removals) {
    static_assert(!std::is_copy_constructible_v<DynamicBuffer<std::unique_ptr<int>, 2>>);
    static_assert(std::is_move_constructible_v<DynamicBuffer<std::unique_ptr<int>, 2>>);
    static_assert(std::is_move_assignable_v<DynamicBuffer<std::unique_ptr<int>, 2>>);

    DynamicBuffer<std::unique_ptr<int>, 2> buf;
    buf.Add(std::make_unique<int>(10));
    buf.Add(std::make_unique<int>(20));
    CHECK(buf.IsInline());

    // Spill with move-only type
    buf.Add(std::make_unique<int>(30));
    buf.Add(std::make_unique<int>(40));
    buf.Add(std::make_unique<int>(50));
    CHECK(!buf.IsInline());
    CHECK_EQ(buf.Size(), std::size_t{5});

    // Order-preserving RemoveAt(1) removes 20 -> [10, 30, 40, 50]
    buf.RemoveAt(1);
    CHECK_EQ(buf.Size(), std::size_t{4});
    CHECK_EQ(*buf[0], 10);
    CHECK_EQ(*buf[1], 30);
    CHECK_EQ(*buf[2], 40);
    CHECK_EQ(*buf[3], 50);

    // O(1) RemoveAtSwapBack(1) replaces 30 with 50 -> [10, 50, 40]
    buf.RemoveAtSwapBack(1);
    CHECK_EQ(buf.Size(), std::size_t{3});
    CHECK_EQ(*buf[0], 10);
    CHECK_EQ(*buf[1], 50);
    CHECK_EQ(*buf[2], 40);

    CHECK_THROWS_AS(buf.RemoveAt(3), std::out_of_range);
    CHECK_THROWS_AS(buf.RemoveAtSwapBack(3), std::out_of_range);

    // Resize up & down with move-only default-constructible elements
    buf.Resize(5);
    CHECK_EQ(buf.Size(), std::size_t{5});
    CHECK(buf[3] == nullptr);
    CHECK(buf[4] == nullptr);
    buf.Resize(2);
    CHECK_EQ(buf.Size(), std::size_t{2});
    CHECK_EQ(*buf[0], 10);
    CHECK_EQ(*buf[1], 50);
}

TEST(v06_dynamic_buffer_overaligned_and_world_integration) {
    // Verify over-aligned storage both inline and on heap.
    DynamicBuffer<OverAlignedItem, 2> aligned;
    aligned.Add(OverAlignedItem{1, 2});
    CHECK(reinterpret_cast<std::uintptr_t>(aligned.Data()) % alignof(OverAlignedItem) == 0);
    aligned.Add(OverAlignedItem{3, 4});
    aligned.Add(OverAlignedItem{5, 6}); // spills to heap
    CHECK(!aligned.IsInline());
    CHECK(reinterpret_cast<std::uintptr_t>(aligned.Data()) % alignof(OverAlignedItem) == 0);
    CHECK_EQ(aligned[2].a, std::uint64_t{5});

    // World integration via RegisterBuffer / AddBuffer / GetBuffer / TryGetBuffer / HasBuffer / RemoveBuffer
    World world;
    RegisterBuffer<Waypoint, 4>(world);
    RegisterBuffer<std::unique_ptr<int>, 2>(world);

    const Entity e1 = world.Create();
    const Entity e2 = world.Create();

    CHECK((!HasBuffer<Waypoint, 4>(world, e1)));
    CHECK((TryGetBuffer<Waypoint, 4>(world, e1) == nullptr));

    auto& path = AddBuffer<Waypoint, 4>(world, e1);
    CHECK((HasBuffer<Waypoint, 4>(world, e1)));
    path.Emplace(1.f, 2.f);
    path.Emplace(3.f, 4.f);
    path.Emplace(5.f, 6.f);

    const World& cworld = world;
    const auto& cpath = GetBuffer<Waypoint, 4>(cworld, e1);
    CHECK_EQ(cpath.Size(), std::size_t{3});
    CHECK(cpath.IsInline());
    CHECK_EQ(cpath.AsSpan()[1].x, 3.f);

    // Move-only DynamicBuffer stored in World sparse storage
    auto& ptr_buf = AddBuffer<std::unique_ptr<int>, 2>(world, e2);
    ptr_buf.Add(std::make_unique<int>(99));
    ptr_buf.Add(std::make_unique<int>(100));
    ptr_buf.Add(std::make_unique<int>(101));
    const int last_val = *GetBuffer<std::unique_ptr<int>, 2>(world, e2)[2];
    CHECK_EQ(last_val, 101);

    // Querying DynamicBuffer directly through World::Query
    int total_waypoints = 0;
    world.Query<DynamicBuffer<Waypoint, 4>>().ForEach([&](Entity e, auto& buf) {
        CHECK(e == e1);
        total_waypoints += static_cast<int>(buf.Size());
    });
    CHECK_EQ(total_waypoints, 3);

    CHECK((RemoveBuffer<Waypoint, 4>(world, e1)));
    CHECK((!HasBuffer<Waypoint, 4>(world, e1)));
    CHECK((!RemoveBuffer<Waypoint, 4>(world, e1)));
}

// ===========================================================================
// 2. Hierarchy / Relationship Tests
// ===========================================================================

TEST(v06_hierarchy_parent_child_reparent_and_remove) {
    World world;
    Hierarchy::RegisterHierarchy(world);
    Hierarchy::RegisterHierarchy(world); // idempotent

    const Entity root1 = world.Create();
    const Entity root2 = world.Create();
    const Entity c1 = world.Create();
    const Entity c2 = world.Create();

    CHECK(Hierarchy::GetParent(world, c1) == Entity::Null);
    CHECK(Hierarchy::GetChildren(world, root1).empty());

    Hierarchy::SetParent(world, c1, root1);
    Hierarchy::SetParent(world, c2, root1);
    Hierarchy::SetParent(world, c1, root1); // idempotent no-op

    CHECK(Hierarchy::GetParent(world, c1) == root1);
    CHECK(Hierarchy::GetParent(world, c2) == root1);
    CHECK_EQ(Hierarchy::GetChildren(world, root1).size(), std::size_t{2});
    CHECK(Hierarchy::ValidateHierarchy(world));

    // Reparent c1 from root1 -> root2
    Hierarchy::SetParent(world, c1, root2);
    CHECK(Hierarchy::GetParent(world, c1) == root2);
    CHECK_EQ(Hierarchy::GetChildren(world, root1).size(), std::size_t{1});
    CHECK(Hierarchy::GetChildren(world, root1)[0] == c2);
    CHECK_EQ(Hierarchy::GetChildren(world, root2).size(), std::size_t{1});
    CHECK(Hierarchy::GetChildren(world, root2)[0] == c1);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // RemoveParent
    Hierarchy::RemoveParent(world, c1);
    CHECK(Hierarchy::GetParent(world, c1) == Entity::Null);
    CHECK(Hierarchy::GetChildren(world, root2).empty());
    CHECK(!world.Has<Parent>(c1));
    CHECK(!world.Has<Children>(root2));
    CHECK(Hierarchy::ValidateHierarchy(world));
}

TEST(v06_hierarchy_cycle_prevention) {
    World world;
    Hierarchy::RegisterHierarchy(world);

    const Entity a = world.Create();
    const Entity b = world.Create();
    const Entity c = world.Create();

    // Direct self-parent must throw std::logic_error and leave hierarchy intact.
    CHECK_THROWS_AS(Hierarchy::SetParent(world, a, a), std::logic_error);
    CHECK(Hierarchy::GetParent(world, a) == Entity::Null);
    CHECK(Hierarchy::GetChildren(world, a).empty());
    CHECK(Hierarchy::ValidateHierarchy(world));

    // Build A -> B -> C (A is parent of B, B is parent of C)
    Hierarchy::SetParent(world, b, a);
    Hierarchy::SetParent(world, c, b);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // Attempting to make C the parent of A would form A -> B -> C -> A cycle!
    CHECK_THROWS_AS(Hierarchy::SetParent(world, a, c), std::logic_error);

    // Hierarchy must remain completely untouched.
    CHECK(Hierarchy::GetParent(world, a) == Entity::Null);
    CHECK(Hierarchy::GetParent(world, b) == a);
    CHECK(Hierarchy::GetParent(world, c) == b);
    CHECK(Hierarchy::GetChildren(world, c).empty());
    CHECK(Hierarchy::ValidateHierarchy(world));

    // 2-node cycle attempt (B as parent of A) must also fail cleanly.
    CHECK_THROWS_AS(Hierarchy::SetParent(world, a, b), std::logic_error);
    CHECK(Hierarchy::ValidateHierarchy(world));
}

TEST(v06_hierarchy_traversal_and_destroy_policies) {
    World world;
    Hierarchy::RegisterHierarchy(world);
    world.RegisterSparseComponent<V6Label>();

    // Tree:
    //   root
    //     |-- a
    //     |   |-- a1
    //     |   \-- a2
    //     \-- b
    //         \-- b1
    const Entity root = world.Create();
    const Entity a = world.Create();
    const Entity a1 = world.Create();
    const Entity a2 = world.Create();
    const Entity b = world.Create();
    const Entity b1 = world.Create();

    world.Add<V6Label>(root, V6Label{"root"});
    world.Add<V6Label>(a, V6Label{"a"});
    world.Add<V6Label>(a1, V6Label{"a1"});
    world.Add<V6Label>(a2, V6Label{"a2"});
    world.Add<V6Label>(b, V6Label{"b"});
    world.Add<V6Label>(b1, V6Label{"b1"});

    Hierarchy::SetParent(world, a, root);
    Hierarchy::SetParent(world, b, root);
    Hierarchy::SetParent(world, a1, a);
    Hierarchy::SetParent(world, a2, a);
    Hierarchy::SetParent(world, b1, b);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // ForEachChild
    std::vector<std::string> direct;
    Hierarchy::ForEachChild(world, root, [&](Entity child) {
        direct.push_back(world.Get<V6Label>(child).name);
    });
    CHECK_EQ(direct.size(), std::size_t{2});
    CHECK(direct[0] == "a");
    CHECK(direct[1] == "b");

    // ForEachDescendant with (Entity, std::size_t depth) -> DFS pre-order
    std::vector<std::pair<std::string, std::size_t>> dfs;
    Hierarchy::ForEachDescendant(world, root, [&](Entity e, std::size_t depth) {
        dfs.emplace_back(world.Get<V6Label>(e).name, depth);
    });
    CHECK_EQ(dfs.size(), std::size_t{5});
    CHECK(dfs[0].first == "a" && dfs[0].second == 1);
    CHECK(dfs[1].first == "a1" && dfs[1].second == 2);
    CHECK(dfs[2].first == "a2" && dfs[2].second == 2);
    CHECK(dfs[3].first == "b" && dfs[3].second == 1);
    CHECK(dfs[4].first == "b1" && dfs[4].second == 2);

    // ForEachDescendant with single (Entity) parameter
    std::size_t count = 0;
    Hierarchy::ForEachDescendant(world, root, [&](Entity) { ++count; });
    CHECK_EQ(count, std::size_t{5});

    // DestroyHierarchy with OrphanChildren on `a`: destroys `a`, orphans `a1` and `a2`, detaches `a` from `root`.
    Hierarchy::DestroyHierarchy(world, a, DestroyHierarchyPolicy::OrphanChildren);
    CHECK(!world.IsAlive(a));
    CHECK(world.IsAlive(a1));
    CHECK(world.IsAlive(a2));
    CHECK(Hierarchy::GetParent(world, a1) == Entity::Null);
    CHECK(Hierarchy::GetParent(world, a2) == Entity::Null);
    CHECK_EQ(Hierarchy::GetChildren(world, root).size(), std::size_t{1});
    CHECK(Hierarchy::GetChildren(world, root)[0] == b);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // DestroyHierarchy with DestroySubtree on `root`: destroys `b1`, `b`, `root` bottom-up!
    std::vector<std::string> destroy_order;
    auto sub = world.OnDestroy<V6Label>([&](World& w, Entity e) {
        destroy_order.push_back(w.Get<V6Label>(e).name);
    });
    Hierarchy::DestroyHierarchy(world, root, DestroyHierarchyPolicy::DestroySubtree);
    sub.Unsubscribe();

    CHECK(!world.IsAlive(root));
    CHECK(!world.IsAlive(b));
    CHECK(!world.IsAlive(b1));
    CHECK(world.IsAlive(a1));
    CHECK(world.IsAlive(a2));
    CHECK_EQ(destroy_order.size(), std::size_t{3});
    // Children destroyed before parents (bottom-up)
    CHECK(destroy_order[0] == "b1");
    CHECK(destroy_order[1] == "b");
    CHECK(destroy_order[2] == "root");
    CHECK(Hierarchy::ValidateHierarchy(world));
}

TEST(v06_hierarchy_validate_detects_corruption) {
    World world;
    Hierarchy::RegisterHierarchy(world);

    const Entity p = world.Create();
    const Entity c = world.Create();
    Hierarchy::SetParent(world, c, p);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // Destroying a child directly without Hierarchy leaves a dead link in parent's Children.
    world.Destroy(c);
    CHECK(!Hierarchy::ValidateHierarchy(world));

    // Clean up and test asymmetric Parent-only corruption
    world.Remove<Children>(p);
    CHECK(Hierarchy::ValidateHierarchy(world));

    const Entity orphan = world.Create();
    world.Add<Parent>(orphan, Parent{p}); // missing from p's Children!
    CHECK(!Hierarchy::ValidateHierarchy(world));
}

// ===========================================================================
// 3. Clone, ComponentTraits, CloneBuilder, and Prefab Tests
// ===========================================================================

TEST(v06_clone_policies_and_builder) {
    World world;
    world.RegisterComponent<V6Position>();
    world.RegisterComponent<V6Velocity>();
    world.RegisterSparseComponent<V6RuntimeCache>();
    world.RegisterComponent<V6TransientDebug>();
    world.RegisterSparseComponent<V6SharedMesh>();
    world.RegisterSparseComponent<V6DeepPayload>();
    world.RegisterComponent<V6EnableableBuff>();
    world.RegisterTag<V6EnemyTag>();
    RegisterBuffer<int, 4>(world);

    CloneRegistry registry;
    registry.RegisterCloneables<V6Position, V6Velocity, V6RuntimeCache, V6TransientDebug,
                                V6SharedMesh, V6DeepPayload, V6EnableableBuff, V6EnemyTag,
                                DynamicBuffer<int, 4>>();
    // Idempotent repeat registration
    registry.RegisterCloneable<V6Position>();
    CHECK(registry.IsCloneableRegistered<V6Position>());

    auto shared_res = std::make_shared<int>(777);

    const Entity src = world.Create();
    world.Add<V6Position>(src, V6Position{10.f, 20.f});
    world.Add<V6Velocity>(src, V6Velocity{3.f, 4.f});
    world.Add<V6RuntimeCache>(src, V6RuntimeCache{42, "cached"});
    world.Add<V6TransientDebug>(src, V6TransientDebug{999});
    world.Add<V6SharedMesh>(src, V6SharedMesh{shared_res});
    world.Add<V6DeepPayload>(src, V6DeepPayload{std::make_unique<int>(1234)});
    world.Add<V6EnableableBuff>(src, V6EnableableBuff{2.5f});
    world.Disable<V6EnableableBuff>(src);
    world.AddTag<V6EnemyTag>(src);
    auto& src_buf = AddBuffer<int, 4>(world, src);
    src_buf.Add(1);
    src_buf.Add(2);
    src_buf.Add(3);

    // 1. Immediate single-entity Clone
    const Entity copy = registry.Clone(world, src);
    CHECK(world.IsAlive(copy));
    CHECK(copy != src);

    // Copy policy
    CHECK_EQ(world.Get<V6Position>(copy).x, 10.f);
    CHECK_EQ(world.Get<V6Position>(copy).y, 20.f);
    CHECK_EQ(world.Get<V6Velocity>(copy).vx, 3.f);

    // Reinitialize policy -> default-constructed
    CHECK(world.Has<V6RuntimeCache>(copy));
    CHECK_EQ(world.Get<V6RuntimeCache>(copy).dirty_frames, 0);
    CHECK(world.Get<V6RuntimeCache>(copy).scratch.empty());

    // Skip policy -> absent on clone
    CHECK(!world.Has<V6TransientDebug>(copy));

    // Shared policy -> same underlying shared_ptr
    CHECK(world.Get<V6SharedMesh>(copy).resource.get() == shared_res.get());
    CHECK_EQ(shared_res.use_count(), 3L); // local + src + copy

    // DeepCopy policy (custom ComponentTraits::Clone) -> distinct allocation, equal value
    CHECK(world.Has<V6DeepPayload>(copy));
    CHECK(world.Get<V6DeepPayload>(copy).data.get() != world.Get<V6DeepPayload>(src).data.get());
    CHECK_EQ(*world.Get<V6DeepPayload>(copy).data, 1234);

    // Enableable state preserved (disabled on src -> disabled on copy)
    CHECK(world.Has<V6EnableableBuff>(copy));
    CHECK(!world.IsEnabled<V6EnableableBuff>(copy));
    CHECK_EQ(world.Get<V6EnableableBuff>(copy).multiplier, 2.5f);

    // Tag preserved
    CHECK(world.HasTag<V6EnemyTag>(copy));

    // DynamicBuffer deep-copied independently
    CHECK((HasBuffer<int, 4>(world, copy)));
    const std::size_t copy_buf_size = GetBuffer<int, 4>(world, copy).Size();
    CHECK_EQ(copy_buf_size, std::size_t{3});
    GetBuffer<int, 4>(world, copy)[0] = 999;
    const int src_first = GetBuffer<int, 4>(world, src)[0];
    CHECK_EQ(src_first, 1);

    // 2. CloneBuilder with Without<T>()
    const Entity stripped = CloneBuilder(registry, world, src)
                                .Without<V6Velocity>()
                                .Without<V6EnemyTag>()
                                .Create();
    CHECK(world.Has<V6Position>(stripped));
    CHECK(!world.Has<V6Velocity>(stripped));
    CHECK(!world.HasTag<V6EnemyTag>(stripped));
    CHECK(world.Has<V6DeepPayload>(stripped));

    // CreateMany via CloneBuilder
    auto batch = registry.BeginClone(world, src).Without<V6Velocity>().CreateMany(5);
    CHECK_EQ(batch.size(), std::size_t{5});
    for (Entity e : batch) {
        CHECK(world.Has<V6Position>(e));
        CHECK(!world.Has<V6Velocity>(e));
    }
}

TEST(v06_prefab_hierarchy_remap_and_instantiate) {
    World world;
    Hierarchy::RegisterHierarchy(world);
    world.RegisterComponent<V6Position>();
    world.RegisterSparseComponent<V6Links>();
    world.RegisterComponent<V6FollowTarget>();
    world.RegisterSparseComponent<V6Label>();

    CloneRegistry registry;
    registry.RegisterCloneables<V6Position, V6Links, V6FollowTarget, V6Label, PrefabTag>();

    // External world entity (must NOT be remapped)
    const Entity global_sun = world.Create();
    world.Add<V6Label>(global_sun, V6Label{"sun"});

    // Build a 3-node prefab hierarchy:
    //   ship (PrefabTag)
    //     |-- turret (PrefabTag)
    //     |   \-- barrel
    //     \-- shield
    const Entity ship = CreatePrefab(world);
    CHECK(world.HasTag<PrefabTag>(ship));
    world.Add<V6Position>(ship, V6Position{1.f, 2.f});
    world.Add<V6Label>(ship, V6Label{"ship"});

    const Entity turret = CreatePrefab(world);
    world.Add<V6Position>(turret, V6Position{0.f, 5.f});
    world.Add<V6Label>(turret, V6Label{"turret"});

    const Entity barrel = world.Create();
    world.Add<V6Position>(barrel, V6Position{0.f, 1.f});
    world.Add<V6Label>(barrel, V6Label{"barrel"});

    const Entity shield = world.Create();
    world.Add<V6Position>(shield, V6Position{-1.f, 0.f});
    world.Add<V6Label>(shield, V6Label{"shield"});

    Hierarchy::SetParent(world, turret, ship);
    Hierarchy::SetParent(world, shield, ship);
    Hierarchy::SetParent(world, barrel, turret);

    // Internal + external entity references inside the prefab
    world.Add<V6Links>(ship, V6Links{turret, {barrel, shield, global_sun}});
    world.Add<V6FollowTarget>(turret, V6FollowTarget{ship});
    world.Add<V6FollowTarget>(barrel, V6FollowTarget{turret});
    world.Add<V6FollowTarget>(shield, V6FollowTarget{global_sun});

    CHECK(Hierarchy::ValidateHierarchy(world));

    // Instantiate the prefab
    const Entity inst_ship = registry.Instantiate(world, ship);
    CHECK(world.IsAlive(inst_ship));
    CHECK(inst_ship != ship);
    // PrefabTag MUST be stripped from instance root and descendants!
    CHECK(!world.HasTag<PrefabTag>(inst_ship));

    const auto inst_kids = Hierarchy::GetChildren(world, inst_ship);
    CHECK_EQ(inst_kids.size(), std::size_t{2});
    const Entity inst_turret = inst_kids[0];
    const Entity inst_shield = inst_kids[1];
    CHECK(!world.HasTag<PrefabTag>(inst_turret));
    CHECK(!world.HasTag<PrefabTag>(inst_shield));
    CHECK(inst_turret != turret);
    CHECK(inst_shield != shield);

    const auto turret_kids = Hierarchy::GetChildren(world, inst_turret);
    CHECK_EQ(turret_kids.size(), std::size_t{1});
    const Entity inst_barrel = turret_kids[0];
    CHECK(inst_barrel != barrel);

    // Verify Parent links rebuilt on cloned subtree
    CHECK(Hierarchy::GetParent(world, inst_ship) == Entity::Null);
    CHECK(Hierarchy::GetParent(world, inst_turret) == inst_ship);
    CHECK(Hierarchy::GetParent(world, inst_shield) == inst_ship);
    CHECK(Hierarchy::GetParent(world, inst_barrel) == inst_turret);

    // Verify EntityRemap remapped internal references and preserved external `global_sun`
    const auto& links = world.Get<V6Links>(inst_ship);
    CHECK(links.primary == inst_turret);
    CHECK_EQ(links.refs.size(), std::size_t{3});
    CHECK(links.refs[0] == inst_barrel);
    CHECK(links.refs[1] == inst_shield);
    CHECK(links.refs[2] == global_sun);

    CHECK(world.Get<V6FollowTarget>(inst_turret).entity == inst_ship);
    CHECK(world.Get<V6FollowTarget>(inst_barrel).entity == inst_turret);
    CHECK(world.Get<V6FollowTarget>(inst_shield).entity == global_sun);

    // Verify gameplay query with WithoutTag<PrefabTag>() sees only instantiated entities (not prefab nodes tagged with PrefabTag)
    std::size_t non_prefab_positions = 0;
    world.Query<V6Position>().WithoutTag<PrefabTag>().ForEach([&](Entity e, V6Position&) {
        CHECK(e != ship);
        CHECK(e != turret);
        ++non_prefab_positions;
    });
    // barrel + shield (untagged on prefab) + 4 instantiated nodes = 6
    CHECK_EQ(non_prefab_positions, std::size_t{6});

    // Original prefab hierarchy and references remain untouched
    CHECK(world.HasTag<PrefabTag>(ship));
    CHECK(world.Get<V6Links>(ship).primary == turret);
    CHECK(Hierarchy::ValidateHierarchy(world));
}

TEST(v06_prefab_instantiate_many_1000) {
    World world;
    Hierarchy::RegisterHierarchy(world);
    world.RegisterComponent<V6Position>();
    world.RegisterComponent<V6FollowTarget>();

    CloneRegistry registry;
    registry.RegisterCloneables<V6Position, V6FollowTarget, PrefabTag>();

    const Entity prefab_root = CreatePrefab(world);
    world.Add<V6Position>(prefab_root, V6Position{5.f, 6.f});

    const Entity prefab_child = CreatePrefab(world);
    world.Add<V6Position>(prefab_child, V6Position{0.f, 1.f});
    world.Add<V6FollowTarget>(prefab_child, V6FollowTarget{prefab_root});
    Hierarchy::SetParent(world, prefab_child, prefab_root);

    constexpr std::size_t kCount = 1000;
    const std::vector<Entity> instances = registry.InstantiateMany(world, prefab_root, kCount);
    CHECK_EQ(instances.size(), kCount);

    std::unordered_set<Entity> unique_roots;
    unique_roots.reserve(kCount);
    for (Entity inst : instances) {
        CHECK(world.IsAlive(inst));
        CHECK(!world.HasTag<PrefabTag>(inst));
        CHECK(unique_roots.insert(inst).second);
        CHECK_EQ(world.Get<V6Position>(inst).x, 5.f);

        const auto kids = Hierarchy::GetChildren(world, inst);
        CHECK_EQ(kids.size(), std::size_t{1});
        const Entity kid = kids[0];
        CHECK(!world.HasTag<PrefabTag>(kid));
        CHECK(Hierarchy::GetParent(world, kid) == inst);
        CHECK(world.Get<V6FollowTarget>(kid).entity == inst);
    }

    // 1000 roots + 1000 children + 2 prefab entities = 2002 alive entities
    CHECK_EQ(world.GetAliveEntityCount(), std::size_t{2002});
    CHECK(Hierarchy::ValidateHierarchy(world));
}

// ===========================================================================
// 4. Adversarial Review Regression Tests
// ===========================================================================

TEST(v06_dynamic_buffer_zero_inline_and_aliased_resize_and_self_assign) {
    // EBO: DynamicBuffer<T, 0> must not waste inline padding bytes.
    static_assert(sizeof(DynamicBuffer<int, 0>) == sizeof(int*) + 2 * sizeof(std::size_t));

    DynamicBuffer<int, 0> zbuf;
    CHECK(zbuf.Empty());
    CHECK(!zbuf.IsInline());
    CHECK_EQ(zbuf.Capacity(), std::size_t{0});
    CHECK(zbuf.Data() == nullptr);
    zbuf.Add(7);
    zbuf.Add(8);
    CHECK(!zbuf.IsInline());
    CHECK_EQ(zbuf.Size(), std::size_t{2});
    CHECK_EQ(zbuf[0], 7);
    CHECK_EQ(zbuf[1], 8);

    DynamicBuffer<int, 0> zcopy(zbuf);
    CHECK_EQ(zcopy.Size(), std::size_t{2});
    CHECK_EQ(zcopy[1], 8);
    DynamicBuffer<int, 0> zmoved(std::move(zcopy));
    CHECK(zcopy.Empty());
    CHECK_EQ(zmoved[0], 7);

    // Aliased Resize(n, buf[0]) across reallocation with heap-owning std::string
    DynamicBuffer<std::string, 2> sbuf;
    sbuf.Add(std::string("long_heap_allocated_string_payload_for_alias_test_0123456789"));
    CHECK(sbuf.IsInline());
    sbuf.Resize(10, sbuf[0]); // forces spill while copying sbuf[0]
    CHECK(!sbuf.IsInline());
    CHECK_EQ(sbuf.Size(), std::size_t{10});
    for (std::size_t i = 0; i < sbuf.Size(); ++i) {
        CHECK(sbuf[i] == "long_heap_allocated_string_payload_for_alias_test_0123456789");
    }

    // Self copy-assignment and self move-assignment (inline and spilled)
    DynamicBuffer<std::string, 2> inline_self;
    inline_self.Emplace("keep_inline");
    auto& inline_ref = inline_self;
    inline_self = inline_ref;
    CHECK_EQ(inline_self.Size(), std::size_t{1});
    CHECK(inline_self[0] == "keep_inline");
    inline_self = std::move(inline_ref);
    CHECK_EQ(inline_self.Size(), std::size_t{1});
    CHECK(inline_self[0] == "keep_inline");

    auto& spilled_ref = sbuf;
    sbuf = spilled_ref;
    CHECK_EQ(sbuf.Size(), std::size_t{10});
    sbuf = std::move(spilled_ref);
    CHECK_EQ(sbuf.Size(), std::size_t{10});
    CHECK(sbuf[9] == "long_heap_allocated_string_payload_for_alias_test_0123456789");
}

TEST(v06_dynamic_buffer_copy_only_and_throwing_strong_safety) {
    // Copy-only element type (move ctor/assign deleted)
    DynamicBuffer<CopyOnlyItem, 2> cbuf;
    cbuf.Emplace(1);
    cbuf.Emplace(2);
    CHECK(cbuf.IsInline());
    cbuf.Add(CopyOnlyItem(3)); // spill via copy
    CHECK(!cbuf.IsInline());
    CHECK_EQ(cbuf.Size(), std::size_t{3});
    cbuf.RemoveAt(0);
    CHECK_EQ(cbuf.Size(), std::size_t{2});
    CHECK_EQ(cbuf[0].value, 2);
    CHECK_EQ(cbuf[1].value, 3);
    cbuf.RemoveAtSwapBack(0);
    CHECK_EQ(cbuf.Size(), std::size_t{1});
    CHECK_EQ(cbuf[0].value, 3);

    // Inline move of copy-only buffer falls back to copying inline elements
    DynamicBuffer<CopyOnlyItem, 4> cinline;
    cinline.Emplace(10);
    cinline.Emplace(20);
    DynamicBuffer<CopyOnlyItem, 4> cinline_moved(std::move(cinline));
    CHECK_EQ(cinline_moved.Size(), std::size_t{2});
    CHECK_EQ(cinline_moved[0].value, 10);
    CHECK_EQ(cinline_moved[1].value, 20);
    CHECK(cinline.Empty());

    // Strong exception safety on throwing copy/move constructors
    ThrowingItem::live_count = 0;
    ThrowingItem::copies_until_throw = -1;
    {
        DynamicBuffer<ThrowingItem, 4> dst;
        dst.Emplace(100);
        dst.Emplace(200);

        DynamicBuffer<ThrowingItem, 4> src;
        src.Emplace(1);
        src.Emplace(2);
        src.Emplace(3);

        // Throw on 2nd copy during copy-assignment -> dst must remain [100, 200] untouched!
        ThrowingItem::copies_until_throw = 1;
        CHECK_THROWS_AS(dst = src, std::runtime_error);
        ThrowingItem::copies_until_throw = -1;
        CHECK_EQ(dst.Size(), std::size_t{2});
        CHECK_EQ(dst[0].value, 100);
        CHECK_EQ(dst[1].value, 200);

        // Throw during inline move-assignment -> dst must remain [100, 200] and src intact!
        ThrowingItem::copies_until_throw = 1;
        CHECK_THROWS_AS(dst = std::move(src), std::runtime_error);
        ThrowingItem::copies_until_throw = -1;
        CHECK_EQ(dst.Size(), std::size_t{2});
        CHECK_EQ(dst[0].value, 100);
        CHECK_EQ(dst[1].value, 200);
        CHECK_EQ(src.Size(), std::size_t{3});
        CHECK_EQ(src[0].value, 1);

        // Throw during Reserve -> dst must remain [100, 200]
        ThrowingItem::copies_until_throw = 1;
        CHECK_THROWS_AS(dst.Reserve(16), std::runtime_error);
        ThrowingItem::copies_until_throw = -1;
        CHECK_EQ(dst.Size(), std::size_t{2});
        CHECK_EQ(dst[0].value, 100);
        CHECK_EQ(dst[1].value, 200);
    }
    CHECK_EQ(ThrowingItem::live_count, 0);
}

TEST(v06_hierarchy_adversarial_callbacks_cycles_and_rollback) {
    World world;
    Hierarchy::RegisterHierarchy(world);

    // 1. ForEachChild removing children during iteration (<= 16 inline snapshot and > 16 heap snapshot)
    const Entity parent_small = world.Create();
    std::vector<Entity> small_kids;
    for (int i = 0; i < 4; ++i) {
        Entity k = world.Create();
        small_kids.push_back(k);
        Hierarchy::SetParent(world, k, parent_small);
    }
    std::size_t visited_small = 0;
    Hierarchy::ForEachChild(world, parent_small, [&](Entity child) {
        ++visited_small;
        Hierarchy::RemoveParent(world, child);
    });
    CHECK_EQ(visited_small, std::size_t{4});
    CHECK(Hierarchy::GetChildren(world, parent_small).empty());
    CHECK(Hierarchy::ValidateHierarchy(world));

    const Entity parent_large = world.Create();
    for (int i = 0; i < 20; ++i) {
        Hierarchy::SetParent(world, world.Create(), parent_large);
    }
    std::size_t visited_large = 0;
    Hierarchy::ForEachChild(world, parent_large, [&](Entity child) {
        ++visited_large;
        Hierarchy::RemoveParent(world, child);
    });
    CHECK_EQ(visited_large, std::size_t{20});
    CHECK(Hierarchy::GetChildren(world, parent_large).empty());
    CHECK(Hierarchy::ValidateHierarchy(world));

    // 2. RemoveParent on unregistered World is a safe no-op
    {
        World fresh_world;
        Entity e = fresh_world.Create();
        Hierarchy::RemoveParent(fresh_world, e);
        CHECK(Hierarchy::GetParent(fresh_world, e) == Entity::Null);
    }

    // 3. SetParent rollback on active visit (when removing emptied old parent Children throws)
    const Entity old_p = world.Create();
    const Entity new_p = world.Create();
    const Entity existing_new_child = world.Create();
    const Entity mover = world.Create();
    Hierarchy::SetParent(world, mover, old_p);
    Hierarchy::SetParent(world, existing_new_child, new_p);
    CHECK(Hierarchy::ValidateHierarchy(world));

    bool threw_during_visit = false;
    world.ForEachEntity([&](Entity e) {
        if (e == mover) {
            try {
                // new_p already has Children, mover already has Parent, but old_p's Children
                // becomes empty and Remove<Children> throws due to active visit.
                Hierarchy::SetParent(world, mover, new_p);
            } catch (const EkitException&) {
                threw_during_visit = true;
            }
        }
    });
    CHECK(threw_during_visit);
    // Rollback must have restored mover -> old_p and reverted new_p's Children list!
    CHECK(Hierarchy::GetParent(world, mover) == old_p);
    CHECK_EQ(Hierarchy::GetChildren(world, old_p).size(), std::size_t{1});
    CHECK(Hierarchy::GetChildren(world, old_p)[0] == mover);
    CHECK_EQ(Hierarchy::GetChildren(world, new_p).size(), std::size_t{1});
    CHECK(Hierarchy::GetChildren(world, new_p)[0] == existing_new_child);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // 4. ForEachDescendant & SetParent resilience against manually-corrupted cycles
    const Entity cyc_a = world.Create();
    const Entity cyc_b = world.Create();
    const Entity outsider = world.Create();
    world.Add<Parent>(cyc_a, Parent{cyc_b});
    world.Add<Parent>(cyc_b, Parent{cyc_a});
    world.Add<Children>(cyc_a, Children{{cyc_b}});
    world.Add<Children>(cyc_b, Children{{cyc_a}});
    CHECK(!Hierarchy::ValidateHierarchy(world));

    std::size_t cyc_visits = 0;
    Hierarchy::ForEachDescendant(world, cyc_a, [&](Entity e, std::size_t depth) {
        CHECK(e == cyc_b);
        CHECK_EQ(depth, std::size_t{1});
        ++cyc_visits;
    });
    CHECK_EQ(cyc_visits, std::size_t{1});

    // Attempting SetParent under a pre-existing cycle must throw std::logic_error!
    CHECK_THROWS_AS(Hierarchy::SetParent(world, outsider, cyc_a), std::logic_error);
}

TEST(v06_prefab_adversarial_rollback_move_only_and_on_construct) {
    World world;
    Hierarchy::RegisterHierarchy(world);
    world.RegisterComponent<V6FollowTarget>();
    world.RegisterSparseComponent<V6MoveOnlySkipped>();
    world.RegisterSparseComponent<V6MoveOnlyReinit>();
    world.RegisterComponent<V6ThrowingCloneComp>();
    world.RegisterSparseComponent<V6ImmovableStableComp>();

    CloneRegistry registry;
    registry.RegisterCloneables<V6FollowTarget, V6MoveOnlySkipped, V6MoveOnlyReinit,
                                V6ThrowingCloneComp, V6ImmovableStableComp, PrefabTag>();

    // 1. Move-only types with Skip / Reinitialize and immovable StableSparse with DeepCopy::Clone
    const Entity template_e = CreatePrefab(world);
    world.Add<V6MoveOnlySkipped>(template_e, V6MoveOnlySkipped{std::make_unique<int>(42)});
    world.Add<V6MoveOnlyReinit>(template_e, V6MoveOnlyReinit{std::make_unique<int>(99)});
    world.Add<V6ImmovableStableComp>(template_e, 555);

    const Entity child_e = CreatePrefab(world);
    world.Add<V6FollowTarget>(child_e, V6FollowTarget{template_e});
    Hierarchy::SetParent(world, child_e, template_e);

    // Verify OnConstruct observes ALREADY-remapped Entity handle (not prefab's handle!)
    Entity observed_target = Entity::Null;
    Entity observed_parent = Entity::Null;
    auto sub = world.OnConstruct<V6FollowTarget>([&](World& w, Entity e) {
        observed_target = w.Get<V6FollowTarget>(e).entity;
        observed_parent = Hierarchy::GetParent(w, e);
    });

    const Entity inst = registry.Instantiate(world, template_e);
    sub.Unsubscribe();

    CHECK(!world.Has<V6MoveOnlySkipped>(inst));
    CHECK(world.Has<V6MoveOnlyReinit>(inst));
    CHECK(world.Get<V6MoveOnlyReinit>(inst).ptr == nullptr);
    CHECK(world.Has<V6ImmovableStableComp>(inst));
    CHECK_EQ(world.Get<V6ImmovableStableComp>(inst).value, 555);
    CHECK(observed_target == inst);
    CHECK(observed_parent == inst);

    // 2. InstantiateMany rollback on partial failure (no leaked entities!)
    world.Add<V6ThrowingCloneComp>(template_e, V6ThrowingCloneComp{7});
    const std::size_t alive_before = world.GetAliveEntityCount();
    V6ThrowingCloneComp::remaining_before_throw = 2; // succeed on 2 instances, fail on 3rd
    CHECK_THROWS_AS(registry.InstantiateMany(world, template_e, 5), std::runtime_error);
    V6ThrowingCloneComp::remaining_before_throw = -1;
    CHECK_EQ(world.GetAliveEntityCount(), alive_before);
    CHECK(Hierarchy::ValidateHierarchy(world));

    // 3. Const CloneBuilder Create / CreateMany
    const CloneBuilder builder = registry.BeginClone(world, inst).WithHierarchy(true);
    const Entity built_one = builder.Create();
    const auto built_two = builder.CreateMany(2);
    CHECK(world.IsAlive(built_one));
    CHECK_EQ(built_two.size(), std::size_t{2});
    CHECK(Hierarchy::ValidateHierarchy(world));

    // 4. EntityRemap > 32 entries sorted lookup + re-bind override
    EntityRemap large_remap;
    for (std::uint32_t i = 50; i >= 1; --i) {
        large_remap.Bind(Entity(i, 1), Entity(i + 1000, 1));
    }
    large_remap.Bind(Entity(25, 1), Entity(9999, 1)); // override
    CHECK(large_remap.Contains(Entity(1, 1)));
    CHECK(large_remap.Contains(Entity(50, 1)));
    CHECK(!large_remap.Contains(Entity(51, 1)));
    CHECK(large_remap.Map(Entity(25, 1)) == Entity(9999, 1));
    CHECK(large_remap.Map(Entity(42, 1)) == Entity(1042, 1));
    CHECK(large_remap.Map(Entity(77, 1)) == Entity(77, 1));
    CHECK_EQ(large_remap.Size(), std::size_t{50});
    large_remap.Clear();
    CHECK(large_remap.Empty());
}

} // namespace
