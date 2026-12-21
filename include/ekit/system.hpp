#pragma once
// ekit - system.hpp
//
// Systems are classes with an Execute(World&) method that explicitly declare
// their data dependencies with `using Reads = ...`, `using Writes = ...`,
// and optional resource dependencies `using ReadResources = ...` /
// `using WriteResources = ...`:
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

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Dependency declarations
// ---------------------------------------------------------------------------

namespace detail {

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
    using Reads = detail::SystemReads_t<T>;
    using Writes = detail::SystemWrites_t<T>;
    using ReadResources = detail::SystemReadResources_t<T>;
    using WriteResources = detail::SystemWriteResources_t<T>;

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

    void Execute(World& world) {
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

    T& System() noexcept { return system_; }
    const T& System() const noexcept { return system_; }

private:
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

    virtual const char* GetName() const = 0;
};

namespace detail {

template<typename T>
class SystemWrapper final : public ISystem {
public:
    explicit SystemWrapper(T system)
        : system_(std::move(system)) {}

    void Execute(World& world) override {
        system_.Execute(world);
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

    const char* GetName() const override {
        return typeid(T).name();
    }

private:
    T system_;
};

} // namespace detail
} // namespace ekit
