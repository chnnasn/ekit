#pragma once
// ekit - prefab.hpp
//
// ComponentTraits, EntityRemap, CloneRegistry, CloneBuilder, and Prefab
// instantiation for ekit.
//
// Design principles:
// - Explicit over implicit: component/tag clone handlers are explicitly
//   registered via CloneRegistry::RegisterCloneable<T>().
// - Customizable per-component cloning via ekit::ComponentTraits<T>
//   (ClonePolicy, optional Clone(const T&), optional RemapEntities(T&, const EntityRemap&)).
// - PrefabTag marks template entities so normal gameplay queries can skip them
//   via .WithoutTag<PrefabTag>(). Instantiate() clones the prefab (and its
//   entire hierarchy if Children is present), strips PrefabTag, rebuilds
//   Parent/Children links, and remaps internal Entity references before
//   inserting cloned components so lifecycle hooks and change tracking observe
//   the final remapped state.

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "world.hpp"
#include "relationship.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// ClonePolicy & EntityRemap
// ---------------------------------------------------------------------------

enum class ClonePolicy : std::uint8_t {
    Copy,
    DeepCopy,
    Shared,
    Reinitialize,
    Skip,
    RemapEntity
};

// Flat reusable Entity -> Entity mapping table.
// Clear() retains backing vector capacity so InstantiateMany performs zero
// per-instance heap allocations for entity remapping.
class EntityRemap {
public:
    void Reserve(std::size_t capacity) {
        entries_.reserve(capacity);
    }

    void Bind(Entity src, Entity dst) {
        const std::size_t order = entries_.size();
        if (!entries_.empty() && entries_.back().src >= src) {
            sorted_ = false;
        }
        entries_.push_back(Entry{src, dst, order});
    }

    // Returns the remapped entity if `e` was bound; otherwise returns `e`
    // unchanged (preserving external references outside the cloned subtree).
    Entity Map(Entity e) const noexcept {
        if (entries_.empty()) {
            return e;
        }
        if (entries_.size() <= kLinearThreshold) {
            // Reverse linear scan returns the most recent Bind() in O(N) L1-cache time.
            for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
                if (it->src == e) {
                    return it->dst;
                }
            }
            return e;
        }
        EnsureSorted();
        auto it = std::lower_bound(
            entries_.begin(), entries_.end(), e,
            [](const Entry& entry, Entity key) { return entry.src < key; });
        if (it != entries_.end() && it->src == e) {
            return it->dst;
        }
        return e;
    }

    bool Contains(Entity src) const noexcept {
        if (entries_.empty()) {
            return false;
        }
        if (entries_.size() <= kLinearThreshold) {
            for (const auto& entry : entries_) {
                if (entry.src == src) {
                    return true;
                }
            }
            return false;
        }
        EnsureSorted();
        auto it = std::lower_bound(
            entries_.begin(), entries_.end(), src,
            [](const Entry& entry, Entity key) { return entry.src < key; });
        return it != entries_.end() && it->src == src;
    }

    void Clear() noexcept {
        entries_.clear();
        sorted_ = true;
    }

    std::size_t Size() const noexcept {
        if (!sorted_ && entries_.size() > 1) {
            EnsureSorted();
        }
        return entries_.size();
    }

    bool Empty() const noexcept {
        return entries_.empty();
    }

private:
    static constexpr std::size_t kLinearThreshold = 32;

    struct Entry {
        Entity src{};
        Entity dst{};
        std::size_t order = 0;
    };

    void EnsureSorted() const noexcept {
        if (sorted_) {
            return;
        }
        std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
            if (a.src != b.src) {
                return a.src < b.src;
            }
            return a.order < b.order;
        });
        // Compact duplicate source keys, keeping the most recent binding (highest order).
        std::size_t write = 0;
        for (std::size_t read = 0; read < entries_.size(); ++read) {
            if (read + 1 < entries_.size() && entries_[read].src == entries_[read + 1].src) {
                continue;
            }
            if (write != read) {
                entries_[write] = entries_[read];
            }
            ++write;
        }
        entries_.resize(write);
        sorted_ = true;
    }

    mutable std::vector<Entry> entries_;
    mutable bool sorted_ = true;
};

// ---------------------------------------------------------------------------
// ComponentTraits<T> & Concepts
// ---------------------------------------------------------------------------

template<typename T>
struct ComponentTraits {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Copy;
};

// Built-in hierarchy components are managed explicitly by hierarchy cloning so
// raw component copying never creates asymmetric Parent/Children links.
template<>
struct ComponentTraits<Parent> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Skip;
};

template<>
struct ComponentTraits<Children> {
    static constexpr ClonePolicy clone_policy = ClonePolicy::Skip;
};

template<typename T>
concept HasCustomClone = requires(const T& src) {
    { ComponentTraits<T>::Clone(src) } -> std::same_as<T>;
} || requires(const T& src) {
    { ComponentTraits<T>::Clone(src) } -> std::convertible_to<T>;
};

template<typename T>
concept HasEntityRemapHook = requires(T& value, const EntityRemap& remap) {
    { ComponentTraits<T>::RemapEntities(value, remap) };
};

namespace detail {

template<typename T>
concept HasEntityMember = requires(T& value) {
    { value.entity } -> std::same_as<Entity&>;
};

template<typename T>
concept HasTargetMember = requires(T& value) {
    { value.target } -> std::same_as<Entity&>;
};

} // namespace detail

// ---------------------------------------------------------------------------
// PrefabTag
// ---------------------------------------------------------------------------

struct PrefabTag {
    EKIT_TAG(PrefabTag);
};

// ---------------------------------------------------------------------------
// CloneRegistry & CloneBuilder
// ---------------------------------------------------------------------------

class CloneBuilder;

class CloneRegistry {
public:
    // Explicitly registers clone behavior for component or tag type `T`.
    // Idempotent. Respects ComponentTraits<T>::clone_policy, optional
    // ComponentTraits<T>::Clone(const T&), optional
    // ComponentTraits<T>::RemapEntities(T&, const EntityRemap&), Dense/Sparse
    // storage, Tag storage, and Enableable state.
    template<typename T>
    CloneRegistry& RegisterCloneable() {
        static_assert(IsComponent<T>::value || IsTag<T>::value,
                      "ekit::CloneRegistry::RegisterCloneable<T>: T must be declared with "
                      "EKIT_COMPONENT(T), EKIT_TAG(T), or specialize ekit::IsComponent<T>.");
        static_assert(std::is_same_v<T, std::remove_cvref_t<T>>,
                      "ekit::CloneRegistry::RegisterCloneable<T>: pass an unqualified type T.");

        const std::type_index key(typeid(T));
        if (type_to_index_.find(key) != type_to_index_.end()) {
            return *this; // idempotent
        }

        constexpr ClonePolicy policy = ComponentTraits<T>::clone_policy;

        CloneEntry entry{
            key,
            policy,
            &HasComponentImpl<T>,
            nullptr
        };

        if constexpr (policy != ClonePolicy::Skip) {
            if constexpr (IsTag<T>::value) {
                entry.clone_fn = &CloneTagImpl<T>;
            } else {
                ValidateComponentCloneability<T, policy>();
                if constexpr (policy != ClonePolicy::Reinitialize &&
                              (HasEntityRemapHook<T> || policy == ClonePolicy::RemapEntity)) {
                    ValidateRemapSupport<T, policy>();
                }
                entry.clone_fn = &CloneComponentImpl<T, policy>;
            }
        }

        const std::size_t idx = entries_.size();
        entries_.push_back(entry);
        try {
            type_to_index_.emplace(key, idx);
        } catch (...) {
            entries_.pop_back();
            throw;
        }
        return *this;
    }

    template<typename... Ts>
    CloneRegistry& RegisterCloneables() {
        (RegisterCloneable<Ts>(), ...);
        return *this;
    }

    template<typename T>
    bool IsCloneableRegistered() const {
        return type_to_index_.find(std::type_index(typeid(std::remove_cvref_t<T>))) !=
               type_to_index_.end();
    }

    // Immediate single-entity clone (does not clone children; remaps self-references).
    inline Entity Clone(World& world, Entity src) const {
        return CloneInternal(world, src, /*include_hierarchy=*/false,
                             /*strip_prefab_tag=*/false, /*excluded=*/{});
    }

    // Starts a fluent CloneBuilder for `src` in `world`.
    inline CloneBuilder BeginClone(World& world, Entity src) const noexcept;

    // Creates a prefab entity tagged with PrefabTag (explicitly registering
    // PrefabTag if not yet registered in `world`).
    static inline Entity CreatePrefab(World& world) {
        if (!world.IsComponentRegistered<PrefabTag>()) {
            world.RegisterTag<PrefabTag>();
        }
        const Entity prefab = world.Create();
        try {
            world.AddTag<PrefabTag>(prefab);
        } catch (...) {
            if (world.IsAlive(prefab)) {
                world.Destroy(prefab);
            }
            throw;
        }
        return prefab;
    }

    static inline Entity CreatePrefab(World& world, std::string_view name) {
        if (!world.IsComponentRegistered<PrefabTag>()) {
            world.RegisterTag<PrefabTag>();
        }
        const Entity prefab = world.Create(name);
        try {
            world.AddTag<PrefabTag>(prefab);
        } catch (...) {
            if (world.IsAlive(prefab)) {
                world.Destroy(prefab);
            }
            throw;
        }
        return prefab;
    }

    // Instantiates a prefab (including its full hierarchy if Children is
    // present), strips PrefabTag from all instantiated entities, rebuilds
    // Parent/Children links, and remaps internal Entity references.
    inline Entity Instantiate(World& world, Entity prefab) const {
        return CloneInternal(world, prefab, /*include_hierarchy=*/true,
                             /*strip_prefab_tag=*/true, /*excluded=*/{});
    }

    // Instantiates `count` independent copies of `prefab`.
    // Strong exception safety: if creating any instance fails, all previously
    // created instances in this batch are destroyed before rethrowing.
    inline std::vector<Entity> InstantiateMany(World& world, Entity prefab,
                                               std::size_t count) const {
        return CloneManyInternal(world, prefab, count, /*include_hierarchy=*/true,
                                 /*strip_prefab_tag=*/true, /*excluded=*/{});
    }

private:
    friend class CloneBuilder;

    struct CloneEntry {
        std::type_index type;
        ClonePolicy policy = ClonePolicy::Copy;
        bool (*has_fn)(const World&, Entity) = nullptr;
        void (*clone_fn)(World&, Entity, Entity, const EntityRemap&) = nullptr;
    };

    struct SubtreeNode {
        Entity src = Entity::Null;
        std::size_t parent_slot = detail::kNpos;
        std::vector<const CloneEntry*> active_entries;
    };

    template<typename T, ClonePolicy Policy>
    static constexpr void ValidateComponentCloneability() {
        if constexpr (Policy == ClonePolicy::Reinitialize) {
            static_assert(std::is_default_constructible_v<T>,
                          "ekit: ClonePolicy::Reinitialize requires T to be default-constructible.");
        } else if constexpr (Policy == ClonePolicy::DeepCopy) {
            static_assert(HasCustomClone<T>,
                          "ekit: ClonePolicy::DeepCopy requires an explicit "
                          "ComponentTraits<T>::Clone(const T&) hook (use ClonePolicy::Copy "
                          "for standard copy construction).");
        } else if constexpr (!HasCustomClone<T>) {
            static_assert(std::is_copy_constructible_v<T>,
                          "ekit: component must be copy-constructible, provide "
                          "ComponentTraits<T>::Clone(const T&), or use "
                          "ClonePolicy::Skip / ClonePolicy::Reinitialize.");
        }
    }

    template<typename T, ClonePolicy Policy>
    static constexpr void ValidateRemapSupport() {
        if constexpr (Policy == ClonePolicy::RemapEntity) {
            static_assert(HasEntityRemapHook<T> || detail::HasEntityMember<T> ||
                              detail::HasTargetMember<T>,
                          "ekit: ClonePolicy::RemapEntity requires "
                          "ComponentTraits<T>::RemapEntities(T&, const EntityRemap&) "
                          "(or an Entity member named 'entity' or 'target').");
            static_assert(!(detail::HasEntityMember<T> && detail::HasTargetMember<T>) ||
                              HasEntityRemapHook<T>,
                          "ekit: component has both 'entity' and 'target' Entity members; "
                          "provide an explicit ComponentTraits<T>::RemapEntities(T&, const EntityRemap&).");
        }
    }

    template<typename T>
    static void ApplyRemap(T& value, const EntityRemap& remap) {
        if constexpr (HasEntityRemapHook<T>) {
            ComponentTraits<T>::RemapEntities(value, remap);
        } else if constexpr (detail::HasEntityMember<T>) {
            value.entity = remap.Map(value.entity);
        } else if constexpr (detail::HasTargetMember<T>) {
            value.target = remap.Map(value.target);
        }
    }

    template<typename T>
    static bool HasComponentImpl(const World& world, Entity src) {
        if (!world.IsComponentRegistered<T>()) {
            return false;
        }
        if constexpr (IsTag<T>::value) {
            return world.HasTag<T>(src);
        } else {
            return world.Has<T>(src);
        }
    }

    template<typename T>
    static void CloneTagImpl(World& world, Entity src, Entity dst, const EntityRemap&) {
        world.AddTag<T>(dst);
        if constexpr (IsEnableable<T>::value) {
            world.SetEnabled<T>(dst, world.IsEnabled<T>(src));
        }
    }

    template<typename T>
    struct CustomCloneFactory {
        const T& src;
        operator T() const {
            return ComponentTraits<T>::Clone(src);
        }
    };

    template<typename T, ClonePolicy Policy>
    static void CloneComponentImpl(World& world, Entity src, Entity dst,
                                   const EntityRemap& remap) {
        constexpr bool kNeedsRemap =
            (Policy != ClonePolicy::Reinitialize) &&
            (HasEntityRemapHook<T> || Policy == ClonePolicy::RemapEntity);

        if constexpr (Policy == ClonePolicy::Reinitialize) {
            world.Add<T>(dst);
        } else if constexpr (kNeedsRemap) {
            if constexpr (std::is_move_constructible_v<T>) {
                // Remap on the local copy before Add<T> so OnConstruct callbacks
                // and change tracking observe the final remapped handles.
                if constexpr (HasCustomClone<T>) {
                    T value = ComponentTraits<T>::Clone(world.Get<T>(src));
                    ApplyRemap(value, remap);
                    world.Add<T>(dst, std::move(value));
                } else {
                    T value(world.Get<T>(src));
                    ApplyRemap(value, remap);
                    world.Add<T>(dst, std::move(value));
                }
            } else {
                // Immovable StableSparse component: construct in-place via
                // guaranteed copy elision, then remap.
                if constexpr (HasCustomClone<T>) {
                    T& added = world.Add<T>(dst, CustomCloneFactory<T>{world.Get<T>(src)});
                    ApplyRemap(added, remap);
                } else {
                    T& added = world.Add<T>(dst, world.Get<T>(src));
                    ApplyRemap(added, remap);
                }
            }
        } else if constexpr (HasCustomClone<T>) {
            if constexpr (std::is_move_constructible_v<T>) {
                world.Add<T>(dst, ComponentTraits<T>::Clone(world.Get<T>(src)));
            } else {
                world.Add<T>(dst, CustomCloneFactory<T>{world.Get<T>(src)});
            }
        } else {
            world.Add<T>(dst, world.Get<T>(src));
        }

        if constexpr (IsEnableable<T>::value && Policy != ClonePolicy::Reinitialize) {
            world.SetEnabled<T>(dst, world.IsEnabled<T>(src));
        }
    }

    static inline bool IsExcluded(std::type_index type,
                                  const std::vector<std::type_index>& excluded,
                                  bool strip_prefab_tag) noexcept {
        if (type == std::type_index(typeid(Parent)) ||
            type == std::type_index(typeid(Children))) {
            return true;
        }
        if (strip_prefab_tag && type == std::type_index(typeid(PrefabTag))) {
            return true;
        }
        for (const auto& ex : excluded) {
            if (ex == type) {
                return true;
            }
        }
        return false;
    }

    inline std::vector<SubtreeNode> PreparePlan(
        const World& world, Entity src, bool include_hierarchy, bool strip_prefab_tag,
        const std::vector<std::type_index>& excluded) const {
        if (!world.IsAlive(src)) {
            throw EkitException("ekit::CloneRegistry: source entity is invalid or dead.");
        }

        // Collect eligible entries once for the whole batch.
        std::vector<const CloneEntry*> candidate_entries;
        candidate_entries.reserve(entries_.size());
        for (const auto& entry : entries_) {
            if (entry.clone_fn == nullptr || entry.policy == ClonePolicy::Skip) {
                continue;
            }
            if (IsExcluded(entry.type, excluded, strip_prefab_tag)) {
                continue;
            }
            candidate_entries.push_back(&entry);
        }

        std::vector<SubtreeNode> nodes;
        nodes.push_back(SubtreeNode{src, detail::kNpos, {}});

        if (include_hierarchy && world.IsComponentRegistered<Children>()) {
            std::unordered_set<Entity> visited;
            visited.insert(src);
            for (std::size_t idx = 0; idx < nodes.size(); ++idx) {
                const Entity cur = nodes[idx].src;
                for (Entity child : Hierarchy::GetChildren(world, cur)) {
                    if (world.IsAlive(child) && visited.insert(child).second) {
                        nodes.push_back(SubtreeNode{child, idx, {}});
                    }
                }
            }
        }

        // Pre-filter active components per node once so InstantiateMany avoids
        // scanning absent components per instance.
        for (auto& node : nodes) {
            for (const CloneEntry* entry : candidate_entries) {
                if (entry->has_fn(world, node.src)) {
                    node.active_entries.push_back(entry);
                }
            }
        }

        return nodes;
    }

    inline Entity ExecuteSinglePlan(World& world, const std::vector<SubtreeNode>& nodes,
                                    EntityRemap& remap,
                                    std::vector<Entity>& dst_entities) const {
        const std::size_t n = nodes.size();
        dst_entities.resize(n);
        remap.Clear();

        if (n == 1) {
            dst_entities[0] = world.Create();
        } else {
            world.CreateMany(std::span<Entity>(dst_entities));
        }

        try {
            // Bind the entire source -> destination map before adding components
            // so clone handlers can remap entity references prior to World::Add.
            for (std::size_t i = 0; i < n; ++i) {
                remap.Bind(nodes[i].src, dst_entities[i]);
            }

            // Rebuild hierarchy links before inserting user components so
            // OnConstruct callbacks observe a complete hierarchy.
            if (n > 1) {
                for (std::size_t i = 1; i < n; ++i) {
                    Hierarchy::SetParent(world, dst_entities[i],
                                         dst_entities[nodes[i].parent_slot]);
                }
            }

            for (std::size_t i = 0; i < n; ++i) {
                const Entity s = nodes[i].src;
                const Entity d = dst_entities[i];
                for (const CloneEntry* entry : nodes[i].active_entries) {
                    entry->clone_fn(world, s, d, remap);
                }
            }
        } catch (...) {
            for (auto it = dst_entities.rbegin(); it != dst_entities.rend(); ++it) {
                if (world.IsAlive(*it)) {
                    world.Destroy(*it);
                }
            }
            throw;
        }

        return dst_entities[0];
    }

    inline Entity CloneInternal(World& world, Entity src, bool include_hierarchy,
                                bool strip_prefab_tag,
                                const std::vector<std::type_index>& excluded) const {
        const auto nodes = PreparePlan(world, src, include_hierarchy, strip_prefab_tag, excluded);
        if (nodes.size() > 1) {
            Hierarchy::RegisterHierarchy(world);
        }
        EntityRemap remap;
        remap.Reserve(nodes.size());
        std::vector<Entity> dst_entities;
        return ExecuteSinglePlan(world, nodes, remap, dst_entities);
    }

    inline std::vector<Entity> CloneManyInternal(
        World& world, Entity src, std::size_t count, bool include_hierarchy,
        bool strip_prefab_tag, const std::vector<std::type_index>& excluded) const {
        // Validate source even when count == 0 for consistent error reporting.
        if (!world.IsAlive(src)) {
            throw EkitException("ekit::CloneRegistry: source entity is invalid or dead.");
        }
        std::vector<Entity> roots;
        if (count == 0) {
            return roots;
        }
        const auto nodes = PreparePlan(world, src, include_hierarchy, strip_prefab_tag, excluded);
        if (nodes.size() > 1) {
            Hierarchy::RegisterHierarchy(world);
        }
        roots.reserve(count);
        EntityRemap remap;
        remap.Reserve(nodes.size());
        std::vector<Entity> dst_entities;
        dst_entities.reserve(nodes.size());
        try {
            for (std::size_t c = 0; c < count; ++c) {
                roots.push_back(ExecuteSinglePlan(world, nodes, remap, dst_entities));
            }
        } catch (...) {
            for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
                if (world.IsAlive(*it)) {
                    if (nodes.size() > 1) {
                        Hierarchy::DestroyHierarchy(
                            world, *it, DestroyHierarchyPolicy::DestroySubtree);
                    } else {
                        world.Destroy(*it);
                    }
                }
            }
            throw;
        }
        return roots;
    }

    std::vector<CloneEntry> entries_;
    std::unordered_map<std::type_index, std::size_t> type_to_index_;
};

// ---------------------------------------------------------------------------
// CloneBuilder (fluent builder for customized entity / hierarchy cloning)
// ---------------------------------------------------------------------------

class CloneBuilder {
public:
    CloneBuilder(const CloneRegistry& registry, World& world, Entity src) noexcept
        : registry_(&registry), world_(&world), src_(src) {}

    template<typename... Ts>
    CloneBuilder& Without() {
        static_assert(sizeof...(Ts) > 0,
                      "ekit::CloneBuilder::Without requires at least one component or tag type.");
        static_assert(((IsComponent<std::remove_cvref_t<Ts>>::value ||
                        IsTag<std::remove_cvref_t<Ts>>::value) && ...),
                      "ekit::CloneBuilder::Without requires declared component or tag types.");
        (AddExcluded<std::remove_cvref_t<Ts>>(), ...);
        return *this;
    }

    CloneBuilder& WithHierarchy(bool include_hierarchy = true) noexcept {
        include_hierarchy_ = include_hierarchy;
        return *this;
    }

    CloneBuilder& StripPrefabTag(bool strip = true) noexcept {
        strip_prefab_tag_ = strip;
        return *this;
    }

    inline Entity Create() const {
        return registry_->CloneInternal(*world_, src_, include_hierarchy_,
                                        strip_prefab_tag_, excluded_);
    }

    inline std::vector<Entity> CreateMany(std::size_t count) const {
        return registry_->CloneManyInternal(*world_, src_, count, include_hierarchy_,
                                            strip_prefab_tag_, excluded_);
    }

private:
    template<typename T>
    void AddExcluded() {
        const std::type_index key(typeid(T));
        if (std::find(excluded_.begin(), excluded_.end(), key) == excluded_.end()) {
            excluded_.push_back(key);
        }
    }

    const CloneRegistry* registry_ = nullptr;
    World* world_ = nullptr;
    Entity src_ = Entity::Null;
    bool include_hierarchy_ = false;
    bool strip_prefab_tag_ = false;
    std::vector<std::type_index> excluded_;
};

inline CloneBuilder CloneRegistry::BeginClone(World& world, Entity src) const noexcept {
    return CloneBuilder(*this, world, src);
}

// Convenience free helpers matching CloneRegistry::CreatePrefab.
inline Entity CreatePrefab(World& world) {
    return CloneRegistry::CreatePrefab(world);
}

inline Entity CreatePrefab(World& world, std::string_view name) {
    return CloneRegistry::CreatePrefab(world, name);
}

} // namespace ekit
