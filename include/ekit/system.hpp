#pragma once
// ekit - system.hpp
//
// Systems are classes with an Execute(World&) or Execute(World&, ThreadPool&)
// method that explicitly declare their data dependencies with `using Reads = ...`,
// `using Writes = ...`, and optional resource dependencies
// `using ReadResources = ...` / `using WriteResources = ...`:
//
//   struct MoveSystem {
//       using Reads  = ekit::TypeList<Velocity>;
//       using Writes = ekit::TypeList<Position>;
//       using ReadResources = ekit::TypeList<Time>;
//       void Execute(ekit::World& world) {
//           const auto dt = world.GetResource<Time>().delta_time;
//           world.Query<Position, Velocity>()
//                .ForEach([dt](Position& p, Velocity& v) { p.x += v.vx * dt; });
//       }
//   };
//
// Reactive systems declare `using Observe = TypeList<...>` plus any subset of
// OnAdded(World&, Entity), OnChanged(World&, Entity), OnRemoved(World&, Entity)
// and run via MakeReactiveSystem(world, MySystem{}) or Scheduler::AddReactiveSystem.

#include "world.hpp"
#include "parallel.hpp"

#include <array>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Built-in SystemGroup tags
// ---------------------------------------------------------------------------

// Empty tag types defining coarse execution phases. Register desired order
// via scheduler.AddGroup<InitializationGroup>().AddGroup<SimulationGroup>()...
struct DefaultSystemGroup {};
struct InitializationGroup {};
struct SimulationGroup {};
struct LateUpdateGroup {};
struct PresentationGroup {};
struct CleanupGroup {};

// ---------------------------------------------------------------------------
// Dependency, ordering, requirement, and lifecycle declarations
// ---------------------------------------------------------------------------

// True when S defines Execute(World&, ThreadPool&) for hybrid system + data parallelism.
template<typename S>
concept HasPoolExecute =
    requires(std::remove_cvref_t<S>& s, World& w, ThreadPool& pool) { s.Execute(w, pool); };

namespace detail {

template<typename S>
concept HasWorldExecute =
    requires(std::remove_cvref_t<S>& s, World& w) { s.Execute(w); };

template<typename G>
const char* GroupNameOf() noexcept {
    if constexpr (std::is_same_v<G, DefaultSystemGroup>) return "DefaultSystemGroup";
    else if constexpr (std::is_same_v<G, InitializationGroup>) return "InitializationGroup";
    else if constexpr (std::is_same_v<G, SimulationGroup>) return "SimulationGroup";
    else if constexpr (std::is_same_v<G, LateUpdateGroup>) return "LateUpdateGroup";
    else if constexpr (std::is_same_v<G, PresentationGroup>) return "PresentationGroup";
    else if constexpr (std::is_same_v<G, CleanupGroup>) return "CleanupGroup";
    else if constexpr (requires { { G::GetGroupName() } -> std::convertible_to<const char*>; }) {
        return G::GetGroupName();
    } else {
        return typeid(G).name();
    }
}

template<typename T, typename = void>
struct SystemReads { using type = TypeList<>; };
template<typename T>
struct SystemReads<T, std::void_t<typename T::Reads>> { using type = typename T::Reads; };
template<typename T>
using SystemReads_t = typename SystemReads<T>::type;

template<typename T, typename = void>
struct SystemWrites { using type = TypeList<>; };
template<typename T>
struct SystemWrites<T, std::void_t<typename T::Writes>> { using type = typename T::Writes; };
template<typename T>
using SystemWrites_t = typename SystemWrites<T>::type;

template<typename T, typename = void>
struct SystemReadResources { using type = TypeList<>; };
template<typename T>
struct SystemReadResources<T, std::void_t<typename T::ReadResources>> {
    using type = typename T::ReadResources;
};
template<typename T>
using SystemReadResources_t = typename SystemReadResources<T>::type;

template<typename T, typename = void>
struct SystemWriteResources { using type = TypeList<>; };
template<typename T>
struct SystemWriteResources<T, std::void_t<typename T::WriteResources>> {
    using type = typename T::WriteResources;
};
template<typename T>
using SystemWriteResources_t = typename SystemWriteResources<T>::type;

template<typename T, typename = void>
struct SystemGroup { using type = DefaultSystemGroup; };
template<typename T>
struct SystemGroup<T, std::void_t<typename T::UpdateInGroup>> {
    using type = typename T::UpdateInGroup;
};
template<typename T>
using SystemGroup_t = typename SystemGroup<T>::type;

template<typename T, typename = void>
struct SystemUpdateBefore { using type = TypeList<>; };
template<typename T>
struct SystemUpdateBefore<T, std::void_t<typename T::UpdateBefore>> {
    using type = typename T::UpdateBefore;
};
template<typename T>
using SystemUpdateBefore_t = typename SystemUpdateBefore<T>::type;

template<typename T, typename = void>
struct SystemUpdateAfter { using type = TypeList<>; };
template<typename T>
struct SystemUpdateAfter<T, std::void_t<typename T::UpdateAfter>> {
    using type = typename T::UpdateAfter;
};
template<typename T>
using SystemUpdateAfter_t = typename SystemUpdateAfter<T>::type;

template<typename T, typename = void>
struct SystemRequireForUpdate { using type = TypeList<>; };
template<typename T>
struct SystemRequireForUpdate<T, std::void_t<typename T::RequireForUpdate>> {
    using type = typename T::RequireForUpdate;
};
template<typename T>
using SystemRequireForUpdate_t = typename SystemRequireForUpdate<T>::type;

template<typename List>
struct ValidAccessList : std::false_type {};
template<typename... Ts>
struct ValidAccessList<TypeList<Ts...>> : AllComponents<TypeList<Ts...>> {};

template<typename List>
struct AllResources;
template<typename... Ts>
struct AllResources<TypeList<Ts...>>
    : std::bool_constant<(IsResource<std::remove_const_t<Ts>>::value && ...)> {};

template<typename List>
struct ValidResourceList : std::false_type {};
template<typename... Ts>
struct ValidResourceList<TypeList<Ts...>> : AllResources<TypeList<Ts...>> {};

template<typename G>
constexpr bool ValidGroupType() {
    using Raw = std::remove_cv_t<G>;
    return !std::is_reference_v<G> && std::is_class_v<Raw> && !IsTypeList<Raw>::value;
}

template<typename T>
constexpr bool ValidSystemGroup() {
    return ValidGroupType<SystemGroup_t<T>>();
}

template<typename List>
struct ValidSystemOrderList : std::false_type {};
template<typename... Ts>
struct ValidSystemOrderList<TypeList<Ts...>>
    : std::bool_constant<((!std::is_reference_v<Ts> &&
                           std::is_class_v<std::remove_cv_t<Ts>> &&
                           !IsTypeList<std::remove_cv_t<Ts>>::value) && ...)> {};

template<typename List>
struct ValidRequireForUpdateList : std::false_type {};
template<typename... Ts>
struct ValidRequireForUpdateList<TypeList<Ts...>>
    : std::bool_constant<((IsComponent<std::remove_const_t<Ts>>::value ||
                           IsTag<std::remove_const_t<Ts>>::value) && ...)> {};

template<typename T>
constexpr bool ValidSystemAccess() {
    return (requires { typename T::Reads; } || requires { typename T::Writes; } ||
            requires { typename T::ReadResources; } || requires { typename T::WriteResources; }) &&
           !(requires { typename T::Read; } || requires { typename T::Write; } ||
             requires { typename T::ReadResource; } || requires { typename T::WriteResource; }) &&
           ValidAccessList<SystemReads_t<T>>::value &&
           ValidAccessList<SystemWrites_t<T>>::value &&
           ValidResourceList<SystemReadResources_t<T>>::value &&
           ValidResourceList<SystemWriteResources_t<T>>::value;
}

template<typename List, typename WorldT>
struct AppendTypeIds;
template<typename... Ts, typename WorldT>
struct AppendTypeIds<TypeList<Ts...>, WorldT> {
    static void Apply(WorldT& world, std::vector<ComponentTypeId>& out) {
        (out.push_back(world.template GetComponentTypeId<Ts>()), ...);
    }
};

template<typename List, typename WorldT>
struct AppendResourceIds;
template<typename... Ts, typename WorldT>
struct AppendResourceIds<TypeList<Ts...>, WorldT> {
    static void Apply(WorldT& world, std::vector<ResourceTypeId>& out) {
        (out.push_back(world.template GetResourceTypeId<Ts>()), ...);
    }
};

template<typename List>
struct AppendSystemTypeIds;
template<typename... Ts>
struct AppendSystemTypeIds<TypeList<Ts...>> {
    static void Apply(std::vector<std::size_t>& out) {
        (out.push_back(TypeIdOf<std::remove_cvref_t<Ts>>()), ...);
    }
};

// Optional system lifecycle hooks (zero cost when absent).
template<typename T>
concept HasOnCreate = requires(T& s, World& w) { s.OnCreate(w); };
template<typename T>
concept HasOnStart = requires(T& s, World& w) { s.OnStart(w); };
template<typename T>
concept HasOnStop = requires(T& s, World& w) { s.OnStop(w); };
template<typename T>
concept HasOnDestroy = requires(T& s, World& w) { s.OnDestroy(w); };

// Compile-time partition of RequireForUpdate into non-tag data components and tags.
template<typename Remaining, typename DataAcc, typename TagAcc>
struct PartitionRequireList {
    using Data = DataAcc;
    using Tags = TagAcc;
};

template<typename Head, typename... Tail, typename... DataTs, typename... TagTs>
struct PartitionRequireList<TypeList<Head, Tail...>, TypeList<DataTs...>, TypeList<TagTs...>>
    : PartitionRequireList<
          TypeList<Tail...>,
          std::conditional_t<IsTag<std::remove_const_t<Head>>::value,
                             TypeList<DataTs...>,
                             TypeList<DataTs..., std::remove_const_t<Head>>>,
          std::conditional_t<IsTag<std::remove_const_t<Head>>::value,
                             TypeList<TagTs..., std::remove_const_t<Head>>,
                             TypeList<TagTs...>>> {};

template<typename DataList, typename TagList>
struct RequireForUpdateEval;

// Case 1: Both empty -> always true (zero state).
template<>
struct RequireForUpdateEval<TypeList<>, TypeList<>> {
    void Validate(World&) {}
    bool Any(World&) { return true; }
};

// Case 2: Data components only -> cached Query<DataTs...>.Any() keyed by WorldId.
template<typename... DataTs>
struct RequireForUpdateEval<TypeList<DataTs...>, TypeList<>> {
    using CachedQuery = decltype(std::declval<const World&>().template Query<DataTs...>());

    void EnsureQuery(World& world) {
        const std::uint64_t wid = world.WorldId();
        if (!cached_query_ || cached_world_id_ != wid) {
            cached_query_.emplace(std::as_const(world).template Query<DataTs...>());
            cached_world_id_ = wid;
        }
    }

    void Validate(World& world) {
        ((void)world.template GetComponentTypeId<DataTs>(), ...);
        EnsureQuery(world);
        (void)cached_query_->Any();
    }

    bool Any(World& world) {
        EnsureQuery(world);
        return cached_query_->Any();
    }

private:
    std::optional<CachedQuery> cached_query_;
    std::uint64_t cached_world_id_ = 0;
};

// Case 3: Both data components and tags -> cached Query<DataTs...>().WithTag<TagTs...>().Any().
template<typename... DataTs, typename... TagTs>
struct RequireForUpdateEval<TypeList<DataTs...>, TypeList<TagTs...>> {
    using CachedQuery = decltype(
        std::declval<const World&>().template Query<DataTs...>().template WithTag<TagTs...>());

    void EnsureQuery(World& world) {
        const std::uint64_t wid = world.WorldId();
        if (!cached_query_ || cached_world_id_ != wid) {
            cached_query_.emplace(
                std::as_const(world).template Query<DataTs...>().template WithTag<TagTs...>());
            cached_world_id_ = wid;
        }
    }

    void Validate(World& world) {
        ((void)world.template GetComponentTypeId<DataTs>(), ...);
        ((void)world.template GetComponentTypeId<TagTs>(), ...);
        EnsureQuery(world);
        (void)cached_query_->Any();
    }

    bool Any(World& world) {
        EnsureQuery(world);
        return cached_query_->Any();
    }

private:
    std::optional<CachedQuery> cached_query_;
    std::uint64_t cached_world_id_ = 0;
};

// Case 4: Tags only -> zero-allocation cached archetype / sparse-tag presence check.
template<typename... TagTs>
struct RequireForUpdateEval<TypeList<>, TypeList<TagTs...>> {
    static constexpr std::size_t kN = sizeof...(TagTs);

    void EnsureResolved(World& world) {
        const std::uint64_t wid = world.WorldId();
        const std::uint64_t reg = world.Versions().registration;
        if (cached_world_id_ == wid && cached_reg_version_ == reg) {
            return;
        }
        std::array<ComponentTypeId, kN> ids{world.template GetComponentTypeId<TagTs>()...};
        dense_count_ = 0;
        sparse_count_ = 0;
        for (ComponentTypeId id : ids) {
            if (world.IsSparseId(id)) {
                sparse_ids_[sparse_count_++] = id;
            } else {
                dense_ids_[dense_count_++] = id;
            }
        }
        cached_world_id_ = wid;
        cached_reg_version_ = reg;
    }

    void Validate(World& world) {
        EnsureResolved(world);
    }

    bool Any(World& world) {
        EnsureResolved(world);
        if (sparse_count_ == 0) {
            for (const auto& a : world.Archetypes()) {
                if (a->RowCount() == 0) continue;
                bool ok = true;
                for (std::size_t i = 0; i < dense_count_; ++i) {
                    if (a->ColumnIndex(dense_ids_[i]) < 0) {
                        ok = false;
                        break;
                    }
                }
                if (ok) return true;
            }
            return false;
        }
        const auto& sparse_storages = world.SparseStorages();
        const IComponentStorage* driver = sparse_storages[sparse_ids_[0]].get();
        for (std::size_t i = 1; i < sparse_count_; ++i) {
            const IComponentStorage* candidate = sparse_storages[sparse_ids_[i]].get();
            if (candidate->Size() < driver->Size()) {
                driver = candidate;
            }
        }
        if (driver->Size() == 0) return false;
        if (sparse_count_ == 1 && dense_count_ == 0) return true;
        for (EntityId index : driver->Entities()) {
            bool ok = true;
            for (std::size_t i = 0; i < sparse_count_; ++i) {
                if (!sparse_storages[sparse_ids_[i]]->Contains(index)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            if (dense_count_ != 0) {
                const auto& a = *world.Archetypes()[world.EntityArchetype(index)];
                for (std::size_t i = 0; i < dense_count_; ++i) {
                    if (a.ColumnIndex(dense_ids_[i]) < 0) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) return true;
        }
        return false;
    }

private:
    std::array<ComponentTypeId, kN> dense_ids_{};
    std::array<ComponentTypeId, kN> sparse_ids_{};
    std::size_t dense_count_ = 0;
    std::size_t sparse_count_ = 0;
    std::uint64_t cached_world_id_ = 0;
    std::uint64_t cached_reg_version_ = 0;
};

template<typename List>
struct RequireForUpdateChecker {
    using Parts = PartitionRequireList<List, TypeList<>, TypeList<>>;
    using Eval = RequireForUpdateEval<typename Parts::Data, typename Parts::Tags>;

    void Validate(World& world) { eval_.Validate(world); }
    bool Any(World& world) { return eval_.Any(world); }

private:
    Eval eval_{};
};

// Reactive system capability detection (C++20 concepts).
template<typename T>
concept HasOnAdded = requires(T& s, World& w, Entity e) { s.OnAdded(w, e); };
template<typename T>
concept HasOnChanged = requires(T& s, World& w, Entity e) { s.OnChanged(w, e); };
template<typename T>
concept HasOnRemoved = requires(T& s, World& w, Entity e) { s.OnRemoved(w, e); };

template<typename T>
concept ReactiveSystemLike =
    requires { typename T::Observe; } &&
    ValidAccessList<typename T::Observe>::value &&
    !IsEmptyList<typename T::Observe>::value &&
    (HasOnAdded<T> || HasOnChanged<T> || HasOnRemoved<T>);

template<typename List>
struct AttachReactiveObservers;

template<typename... Cs>
struct AttachReactiveObservers<TypeList<Cs...>> {
    static void Apply(World& world,
                      bool watch_add, std::shared_ptr<EntityObserver::State> added,
                      bool watch_change, std::shared_ptr<EntityObserver::State> changed,
                      bool watch_remove, std::shared_ptr<EntityObserver::State> removed,
                      std::vector<ScopedEventSubscription>& subs) {
        auto attach_one = [&]<typename C>(std::type_identity<C>) {
            if (watch_add) {
                subs.emplace_back(world.OnConstruct<C>([added](Entity e) { added->Push(e); }));
            }
            if (watch_change) {
                subs.emplace_back(world.OnUpdate<C>([changed](Entity e) { changed->Push(e); }));
            }
            if (watch_remove) {
                subs.emplace_back(world.OnDestroy<C>([removed](Entity e) { removed->Push(e); }));
            }
        };
        (attach_one(std::type_identity<std::remove_const_t<Cs>>{}), ...);
    }
};

} // namespace detail

// ---------------------------------------------------------------------------
// Reactive System Adapter
// ---------------------------------------------------------------------------

// Wraps a reactive system class declaring `using Observe = TypeList<...>` and
// any subset of OnAdded / OnChanged / OnRemoved into a standard schedulable
// system with Execute(World&). Deduplicated events are flushed at Execute time.
template<typename T>
class ReactiveSystemAdapter {
    static_assert(detail::ReactiveSystemLike<T>,
                  "ekit: ReactiveSystem requires `using Observe = TypeList<...>` of declared "
                  "components and at least one of OnAdded / OnChanged / OnRemoved(World&, Entity).");

public:
    using EkitWrappedSystem = T;
    using Reads = detail::SystemReads_t<T>;
    using Writes = detail::SystemWrites_t<T>;
    using ReadResources = detail::SystemReadResources_t<T>;
    using WriteResources = detail::SystemWriteResources_t<T>;
    using UpdateInGroup = detail::SystemGroup_t<T>;
    using UpdateBefore = detail::SystemUpdateBefore_t<T>;
    using UpdateAfter = detail::SystemUpdateAfter_t<T>;
    using RequireForUpdate = detail::SystemRequireForUpdate_t<T>;

    ReactiveSystemAdapter(World& world, T system)
        : system_(std::move(system)),
          added_state_(std::make_shared<EntityObserver::State>()),
          changed_state_(std::make_shared<EntityObserver::State>()),
          removed_state_(std::make_shared<EntityObserver::State>()) {
        detail::AttachReactiveObservers<typename T::Observe>::Apply(
            world,
            detail::HasOnAdded<T>, added_state_,
            detail::HasOnChanged<T>, changed_state_,
            detail::HasOnRemoved<T>, removed_state_,
            subscriptions_);
    }

    ReactiveSystemAdapter(const ReactiveSystemAdapter&) = delete;
    ReactiveSystemAdapter& operator=(const ReactiveSystemAdapter&) = delete;
    ReactiveSystemAdapter(ReactiveSystemAdapter&&) noexcept = default;
    ReactiveSystemAdapter& operator=(ReactiveSystemAdapter&&) noexcept = default;

    void Execute(World& world) requires (!HasPoolExecute<T> || detail::HasWorldExecute<T>) {
        FlushReactive(world);
        if constexpr (detail::HasWorldExecute<T>) {
            system_.Execute(world);
        }
    }

    void Execute(World& world, ThreadPool& pool) requires HasPoolExecute<T> {
        FlushReactive(world);
        system_.Execute(world, pool);
    }

    void OnCreate(World& world) requires detail::HasOnCreate<T> {
        system_.OnCreate(world);
    }
    void OnStart(World& world) requires detail::HasOnStart<T> {
        system_.OnStart(world);
    }
    void OnStop(World& world) requires detail::HasOnStop<T> {
        system_.OnStop(world);
    }
    void OnDestroy(World& world) requires detail::HasOnDestroy<T> {
        system_.OnDestroy(world);
    }

    T& System() noexcept { return system_; }
    const T& System() const noexcept { return system_; }

private:
    void FlushReactive(World& world) {
        std::vector<Entity> batch;
        if constexpr (detail::HasOnAdded<T>) {
            added_state_->Take(batch);
            for (Entity e : batch) {
                if (world.IsAlive(e)) {
                    system_.OnAdded(world, e);
                }
            }
        }
        if constexpr (detail::HasOnChanged<T>) {
            changed_state_->Take(batch);
            for (Entity e : batch) {
                if (world.IsAlive(e)) {
                    system_.OnChanged(world, e);
                }
            }
        }
        if constexpr (detail::HasOnRemoved<T>) {
            removed_state_->Take(batch);
            for (Entity e : batch) {
                system_.OnRemoved(world, e);
            }
        }
    }

    T system_;
    std::shared_ptr<EntityObserver::State> added_state_;
    std::shared_ptr<EntityObserver::State> changed_state_;
    std::shared_ptr<EntityObserver::State> removed_state_;
    std::vector<ScopedEventSubscription> subscriptions_;
};

template<typename T>
auto MakeReactiveSystem(World& world, T&& system) {
    return ReactiveSystemAdapter<std::decay_t<T>>(world, std::forward<T>(system));
}

// ---------------------------------------------------------------------------
// System interface
// ---------------------------------------------------------------------------

// Type-erased system. Scheduler stores systems through this interface.
class ISystem {
public:
    virtual ~ISystem() = default;

    virtual void Execute(World& world) = 0;

    // Optional thread-pool-aware execution for hybrid system + data parallelism.
    // Defaults to Execute(world) so custom ISystem subclasses remain 100% compatible.
    virtual void ExecuteWithPool(World& world, ThreadPool& pool) {
        (void)pool;
        Execute(world);
    }

    // Resolves the system's declared Reads/Writes against the world. Throws a
    // clear error when a declared component was never registered.
    virtual void GetDependencies(World& world, std::vector<ComponentTypeId>& reads,
                                 std::vector<ComponentTypeId>& writes) = 0;

    // Resolves the system's declared ReadResources/WriteResources against the world.
    virtual void GetResourceDependencies(World& world, std::vector<ResourceTypeId>& read_resources,
                                         std::vector<ResourceTypeId>& write_resources) {
        (void)world;
        (void)read_resources;
        (void)write_resources;
    }

    virtual void OnCreate(World& world) { (void)world; }
    virtual void OnStart(World& world) { (void)world; }
    virtual void OnStop(World& world) { (void)world; }
    virtual void OnDestroy(World& world) { (void)world; }

    virtual bool HasRequireForUpdate() const { return false; }
    virtual void GetRequirementIds(World& world, std::vector<ComponentTypeId>& reqs) {
        (void)world;
        (void)reqs;
    }
    virtual void ValidateRequirements(World& world) { (void)world; }
    virtual bool ShouldUpdate(World& world) { (void)world; return true; }

    virtual std::size_t GetGroupTypeId() const {
        return detail::TypeIdOf<DefaultSystemGroup>();
    }
    virtual const char* GetGroupName() const {
        return "DefaultSystemGroup";
    }
    virtual void GetSystemTypeIds(std::vector<std::size_t>& out) const { (void)out; }
    virtual void GetUpdateBefore(std::vector<std::size_t>& out) const { (void)out; }
    virtual void GetUpdateAfter(std::vector<std::size_t>& out) const { (void)out; }

    virtual const char* GetName() const = 0;
};

namespace detail {

template<typename T>
const char* SystemNameOf() noexcept {
    if constexpr (requires { { T::GetSystemName() } -> std::convertible_to<const char*>; }) {
        return T::GetSystemName();
    } else if constexpr (requires { typename T::EkitWrappedSystem; }) {
        return SystemNameOf<typename T::EkitWrappedSystem>();
    } else {
        return typeid(T).name();
    }
}

template<typename T>
class SystemWrapper final : public ISystem {
    struct EmptyFallback {};
    using FallbackPoolStorage =
        std::conditional_t<HasWorldExecute<T>, EmptyFallback, std::unique_ptr<ThreadPool>>;

public:
    explicit SystemWrapper(T system)
        : system_(std::move(system)) {}

    void Execute(World& world) override {
        if constexpr (HasWorldExecute<T>) {
            system_.Execute(world);
        } else {
            if (!fallback_pool_) {
                fallback_pool_ = std::make_unique<ThreadPool>(1);
            }
            system_.Execute(world, *fallback_pool_);
        }
    }

    void ExecuteWithPool(World& world, ThreadPool& pool) override {
        if constexpr (HasPoolExecute<T>) {
            system_.Execute(world, pool);
        } else {
            (void)pool;
            system_.Execute(world);
        }
    }

    void GetDependencies(World& world, std::vector<ComponentTypeId>& reads,
                         std::vector<ComponentTypeId>& writes) override {
        AppendTypeIds<SystemReads_t<T>, World>::Apply(world, reads);
        AppendTypeIds<SystemWrites_t<T>, World>::Apply(world, writes);
    }

    void GetResourceDependencies(World& world, std::vector<ResourceTypeId>& read_resources,
                                 std::vector<ResourceTypeId>& write_resources) override {
        AppendResourceIds<SystemReadResources_t<T>, World>::Apply(world, read_resources);
        AppendResourceIds<SystemWriteResources_t<T>, World>::Apply(world, write_resources);
    }

    void OnCreate(World& world) override {
        if constexpr (HasOnCreate<T>) {
            system_.OnCreate(world);
        } else {
            (void)world;
        }
    }

    void OnStart(World& world) override {
        if constexpr (HasOnStart<T>) {
            system_.OnStart(world);
        } else {
            (void)world;
        }
    }

    void OnStop(World& world) override {
        if constexpr (HasOnStop<T>) {
            system_.OnStop(world);
        } else {
            (void)world;
        }
    }

    void OnDestroy(World& world) override {
        if constexpr (HasOnDestroy<T>) {
            system_.OnDestroy(world);
        } else {
            (void)world;
        }
    }

    bool HasRequireForUpdate() const override {
        return !IsEmptyList<SystemRequireForUpdate_t<T>>::value;
    }

    void GetRequirementIds(World& world, std::vector<ComponentTypeId>& reqs) override {
        AppendTypeIds<SystemRequireForUpdate_t<T>, World>::Apply(world, reqs);
    }

    void ValidateRequirements(World& world) override {
        require_checker_.Validate(world);
    }

    bool ShouldUpdate(World& world) override {
        return require_checker_.Any(world);
    }

    std::size_t GetGroupTypeId() const override {
        return TypeIdOf<std::remove_cv_t<SystemGroup_t<T>>>();
    }

    const char* GetGroupName() const override {
        return GroupNameOf<std::remove_cv_t<SystemGroup_t<T>>>();
    }

    void GetSystemTypeIds(std::vector<std::size_t>& out) const override {
        out.push_back(TypeIdOf<std::remove_cvref_t<T>>());
        if constexpr (requires { typename T::EkitWrappedSystem; }) {
            out.push_back(TypeIdOf<std::remove_cvref_t<typename T::EkitWrappedSystem>>());
        }
    }

    void GetUpdateBefore(std::vector<std::size_t>& out) const override {
        AppendSystemTypeIds<SystemUpdateBefore_t<T>>::Apply(out);
    }

    void GetUpdateAfter(std::vector<std::size_t>& out) const override {
        AppendSystemTypeIds<SystemUpdateAfter_t<T>>::Apply(out);
    }

    const char* GetName() const override {
        return SystemNameOf<T>();
    }

private:
    T system_;
    RequireForUpdateChecker<SystemRequireForUpdate_t<T>> require_checker_{};
    FallbackPoolStorage fallback_pool_{};
};

} // namespace detail
} // namespace ekit
