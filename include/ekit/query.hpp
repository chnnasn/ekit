#pragma once
// ekit - query.hpp
//
// Fluent, LINQ/Unity-DOTS style queries:
//
//   world.Query<Position, Velocity>()
//        .WithTag<Enemy>()
//        .WithoutTag<Dead>()
//        .Changed<Position>(last_version)
//        .Where([](Position& p, Velocity& v) { return v.x > 0.f; })
//        .Take(100)
//        .ForEach([](Entity e, Position& p, Velocity& v) { ... });
//
// Combinators:
//   With<Ts...>()       - require additional components (passed to callable).
//   Without<Ts...>()    - exclude entities holding any of Ts...
//   WithAny<Ts...>()    - require at least one of Ts... (filter only).
//   WithTag<Ts...>()    - require zero-size tags (filter only, zero payload).
//   WithoutTag<Ts...>() - exclude zero-size tags.
//   Optional<Ts...>()   - pass optional components as pointers (nullptr if absent).
//   Changed<T>(ver)     - require T to have changed after `ver` (two-level skip).
//   Enabled<Ts...>()    - require enableable components to be present & enabled.
//   Disabled<Ts...>()   - require enableable components to be present & disabled.
//   IncludeDisabled()   - include disabled enableable components in the query.
//   Where(predicate)    - runtime filter over the full component set.
//   Skip(n) / Take(n)   - slice matching entities in traversal order.
//   Compile()           - eagerly prepare bindings and archetype match plan.
//
// Execution & terminal operations:
//   ForEach / Each / ForEachParallel / ForEachBatch / ForEachBatchParallel
//   Count / Any / Empty / FirstOrNull / ToEntities / CopyEntitiesTo
//   Sum / Min / Max / Reduce

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "parallel.hpp"
#include "diagnostics.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace ekit {

class World; // forward declaration only; Query is instantiated after World.

namespace detail {

struct EmptyPredicate {
    template<typename... Args>
    bool operator()(Args&&...) const {
        return true;
    }
};

template<typename A, typename B>
struct AndPredicate {
    A first;
    B second;

    AndPredicate(A a, B b)
        : first(std::move(a)), second(std::move(b)) {}

    template<typename... Args>
        requires (std::is_invocable_v<A&, Args...> && std::is_invocable_v<B&, Args...>)
    bool operator()(Args&&... args) {
        return first(std::forward<Args>(args)...) && second(std::forward<Args>(args)...);
    }
};

template<typename List>
struct AllComponents;
template<typename... Ts>
struct AllComponents<TypeList<Ts...>>
    : std::bool_constant<(IsComponent<std::remove_const_t<Ts>>::value && ...)> {};

template<typename List>
struct AllTags;
template<typename... Ts>
struct AllTags<TypeList<Ts...>>
    : std::bool_constant<(IsTag<std::remove_const_t<Ts>>::value && ...)> {};

template<typename List>
struct AllEnableable;
template<typename... Ts>
struct AllEnableable<TypeList<Ts...>>
    : std::bool_constant<(IsEnableable<std::remove_const_t<Ts>>::value && ...)> {};

template<typename List>
struct AnyEnableable;
template<typename... Ts>
struct AnyEnableable<TypeList<Ts...>>
    : std::bool_constant<(IsEnableable<std::remove_const_t<Ts>>::value || ...)> {};

template<typename T, typename List>
struct TypeListContains : std::false_type {};
template<typename T, typename... Ts>
struct TypeListContains<T, TypeList<Ts...>>
    : std::bool_constant<(std::is_same_v<std::remove_const_t<T>, std::remove_const_t<Ts>> || ...)> {};

template<typename Groups>
struct AllComponentGroups;
template<typename... Lists>
struct AllComponentGroups<TypeList<Lists...>>
    : std::bool_constant<(AllComponents<Lists>::value && ...)> {};

template<typename WorldT, typename List>
struct ResolveIdsInto;
template<typename WorldT, typename... Ts>
struct ResolveIdsInto<WorldT, TypeList<Ts...>> {
    template<std::size_t N>
    static void Into(WorldT* world, std::array<ComponentTypeId, N>& out) {
        if constexpr (sizeof...(Ts) > 0) {
            std::size_t i = 0;
            ((out[i++] = world->template GetComponentTypeId<Ts>()), ...);
        } else {
            (void)world;
            (void)out;
        }
    }
};

inline bool ArchetypeContainsAll(const Archetype& a, std::span<const ComponentTypeId> ids) {
    for (ComponentTypeId id : ids) {
        if (a.ColumnIndex(id) < 0) {
            return false;
        }
    }
    return true;
}

inline bool ArchetypeContainsAny(const Archetype& a, std::span<const ComponentTypeId> ids) {
    for (ComponentTypeId id : ids) {
        if (a.ColumnIndex(id) >= 0) {
            return true;
        }
    }
    return false;
}

// Cache stable storage objects and column indices, never relocatable column data.
template<typename T>
struct ComponentBinding {
    using Raw = std::remove_const_t<T>;
    using Storage = ComponentStorage<Raw>;
    std::conditional_t<std::is_const_v<T>, const Storage, Storage>* sparse = nullptr;
    const IComponentStorage* any_sparse = nullptr; // also handles SparseTag
    const std::vector<std::int16_t>* columns = nullptr;
    const EnableBitSet* enable_bits = nullptr;
    ComponentTypeId id = kInvalidComponentTypeId;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache) {
        id = world->template GetComponentTypeId<T>();
        if (world->IsSparseTagId(id)) {
            sparse = nullptr;
            any_sparse = world->SparseStorages()[id].get();
        } else if (world->IsSparseId(id)) {
            sparse = &world->template GetSparseStorage<T>();
            any_sparse = sparse;
        } else {
            sparse = nullptr;
            any_sparse = nullptr;
        }
        columns = &cache.ColumnIndices(id, world->Archetypes());
        if constexpr (IsEnableable<Raw>::value) {
            enable_bits = world->GetEnableBitSet(id);
        } else {
            enable_bits = nullptr;
        }
    }

    bool Has(EntityId index, std::size_t aid) const {
        if (any_sparse) return any_sparse->Contains(index);
        return (*columns)[aid] >= 0;
    }

    bool IsEnabled(EntityId index) const {
        if constexpr (IsEnableable<Raw>::value) {
            return enable_bits != nullptr && enable_bits->Test(index);
        } else {
            (void)index;
            return true;
        }
    }

    bool HasDisabledEntries() const {
        if constexpr (IsEnableable<Raw>::value) {
            return enable_bits != nullptr && enable_bits->DisabledCount() != 0;
        } else {
            return false;
        }
    }

    T* Get(EntityId index, Archetype& a, std::size_t aid, std::size_t row) const {
        if (sparse) return sparse->TryGet(index);
        if (any_sparse) return nullptr;
        const auto col = (*columns)[aid];
        return col < 0 ? nullptr : &a.Column<T>(static_cast<std::size_t>(col))[row];
    }
};

template<typename List> struct BoundComponents;
template<typename... Ts>
struct BoundComponents<TypeList<Ts...>> {
    std::tuple<ComponentBinding<Ts>...> bindings;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache) {
        std::apply([&](auto&... b) { (b.Bind(world, cache), ...); }, bindings);
    }

    bool ContainsAll(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return (b.Has(index, aid) && ...);
        }, bindings);
    }

    bool ContainsAny(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return (b.Has(index, aid) || ...);
        }, bindings);
    }

    bool ContainsAnySparse(EntityId index) const {
        return std::apply([&](const auto&... b) {
            return ((b.any_sparse && b.any_sparse->Contains(index)) || ...);
        }, bindings);
    }

    bool ContainsAllDenseInArchetype(std::size_t aid) const noexcept {
        return std::apply([&](const auto&... b) {
            return ((b.any_sparse != nullptr || (*b.columns)[aid] >= 0) && ...);
        }, bindings);
    }

    bool ContainsAllSparse(EntityId index) const {
        return std::apply([&](const auto&... b) {
            return ((!b.any_sparse || b.any_sparse->Contains(index)) && ...);
        }, bindings);
    }

    // Checks whether any enableable component in this list (not explicitly in DisabledList)
    // currently has at least one disabled instance.
    template<typename DisabledList>
    bool AnyDefaultEnableCheckActive() const {
        return std::apply([&](const auto&... b) {
            auto active = [&](const auto& binding) -> bool {
                using Raw = typename std::decay_t<decltype(binding)>::Raw;
                if constexpr (IsEnableable<Raw>::value && !TypeListContains<Raw, DisabledList>::value) {
                    return binding.HasDisabledEntries();
                } else {
                    return false;
                }
            };
            return (active(b) || ...);
        }, bindings);
    }

    // Verifies every enableable component in this list (not in DisabledList) is enabled.
    template<typename DisabledList>
    bool AllDefaultEnabled(EntityId index) const {
        return std::apply([&](const auto&... b) {
            auto ok = [&](const auto& binding) -> bool {
                using Raw = typename std::decay_t<decltype(binding)>::Raw;
                if constexpr (IsEnableable<Raw>::value && !TypeListContains<Raw, DisabledList>::value) {
                    return binding.IsEnabled(index);
                } else {
                    return true;
                }
            };
            return (ok(b) && ...);
        }, bindings);
    }

    // Masks out disabled optional components when IncludeDisabled == false.
    template<bool IncludeDisabled>
    void MaskOptionalDisabled(EntityId index, std::tuple<Ts*...>& opt_ptrs) const {
        if constexpr (!IncludeDisabled && AnyEnableable<TypeList<Ts...>>::value) {
            MaskOptionalImpl(index, opt_ptrs, std::index_sequence_for<Ts...>{});
        } else {
            (void)index;
            (void)opt_ptrs;
        }
    }

    template<std::size_t... I>
    void MaskOptionalImpl(EntityId index, std::tuple<Ts*...>& opt_ptrs,
                          std::index_sequence<I...>) const {
        auto check = [&](auto idx_tag) {
            constexpr std::size_t Idx = decltype(idx_tag)::value;
            using Raw = std::remove_const_t<std::tuple_element_t<Idx, std::tuple<Ts...>>>;
            if constexpr (IsEnableable<Raw>::value) {
                auto*& ptr = std::get<Idx>(opt_ptrs);
                if (ptr != nullptr && !std::get<Idx>(bindings).IsEnabled(index)) {
                    ptr = nullptr;
                }
            }
        };
        (check(std::integral_constant<std::size_t, I>{}), ...);
    }

    // Explicit Enabled<Ts...> check: every T must be present AND enabled.
    bool MatchesExplicitEnabled(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return ((b.Has(index, aid) && b.IsEnabled(index)) && ...);
        }, bindings);
    }

    // Explicit Disabled<Ts...> check: every T must be present AND disabled.
    bool MatchesExplicitDisabled(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return ((b.Has(index, aid) && !b.IsEnabled(index)) && ...);
        }, bindings);
    }

    auto Get(EntityId index, Archetype& a, std::size_t aid, std::size_t row) const {
        return std::apply([&](const auto&... b) {
            return std::tuple<Ts*...>{b.Get(index, a, aid, row)...};
        }, bindings);
    }

    auto DenseColumns(Archetype& a, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return std::tuple<Ts*...>{
                ((*b.columns)[aid] < 0 ? nullptr : a.Column<Ts>(static_cast<std::size_t>((*b.columns)[aid])))...};
        }, bindings);
    }

    template<bool Optional>
    static auto DenseAt(const std::tuple<Ts*...>& bases, std::size_t row) {
        return std::apply([&](auto*... p) {
            if constexpr (Optional) return std::tuple<Ts*...>{(p ? p + row : nullptr)...};
            else return std::tuple<Ts*...>{(p + row)...};
        }, bases);
    }

    template<typename Driver>
    auto SparseAt(EntityId index, std::size_t row) const {
        return std::apply([&](const auto&... b) {
            return std::tuple<Ts*...>{SparsePointer<Ts, Driver>(b, index, row)...};
        }, bindings);
    }

    template<typename T, typename Driver>
    static T* SparsePointer(const ComponentBinding<T>& b, EntityId index, std::size_t row) {
        if constexpr (std::is_same_v<std::remove_const_t<T>, Driver>) return &b.sparse->ComponentAt(row);
        else return b.sparse->TryGet(index);
    }

    template<typename F>
    void DispatchSmallest(F&& fn) const {
        const auto* driver = Smallest();
        bool dispatched = false;
        std::apply([&](const auto&... b) {
            auto dispatch = [&](const auto& binding) {
                if (!dispatched && binding.sparse && binding.sparse == driver) {
                    dispatched = true;
                    fn(*binding.sparse);
                }
            };
            (dispatch(b), ...);
        }, bindings);
    }

    const IComponentStorage* Smallest() const {
        const IComponentStorage* result = nullptr;
        std::apply([&](const auto&... b) {
            auto consider = [&](const auto& binding) {
                if (binding.any_sparse && (!result || binding.any_sparse->Size() < result->Size()))
                    result = binding.any_sparse;
            };
            (consider(b), ...);
        }, bindings);
        return result;
    }
};

template<typename GroupList>
struct BoundAnyGroup {
    BoundComponents<GroupList> group;
    bool has_sparse = false;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache,
              std::vector<std::vector<ComponentTypeId>>& dense_groups_out,
              bool& any_has_sparse, bool& all_sparse_flag) {
        constexpr std::size_t kN = TypeListSize<GroupList>::value;
        std::array<ComponentTypeId, kN> ids{};
        ResolveIdsInto<WorldT, GroupList>::Into(world, ids);
        has_sparse = false;
        for (ComponentTypeId id : ids) {
            if (world->IsSparseId(id)) {
                has_sparse = true;
                any_has_sparse = true;
            } else {
                all_sparse_flag = false;
            }
        }
        group.Bind(world, cache);
        if (!has_sparse) {
            std::vector<ComponentTypeId> sorted(ids.begin(), ids.end());
            std::sort(sorted.begin(), sorted.end());
            sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
            dense_groups_out.push_back(std::move(sorted));
        }
    }

    bool Matches(EntityId index, std::size_t aid) const {
        if (!has_sparse) return true;
        return group.ContainsAny(index, aid);
    }

    bool MatchesAllSparse(EntityId index) const {
        return group.ContainsAnySparse(index);
    }
};

template<typename GroupsList>
struct BoundAnyGroups;

template<typename... Groups>
struct BoundAnyGroups<TypeList<Groups...>> {
    std::tuple<BoundAnyGroup<Groups>...> groups;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache,
              std::vector<std::vector<ComponentTypeId>>& dense_groups_out,
              bool& any_has_sparse, bool& all_sparse_flag) {
        std::apply([&](auto&... g) {
            (g.Bind(world, cache, dense_groups_out, any_has_sparse, all_sparse_flag), ...);
        }, groups);
    }

    bool Matches(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... g) {
            return (g.Matches(index, aid) && ...);
        }, groups);
    }

    bool MatchesAllSparse(EntityId index) const {
        return std::apply([&](const auto&... g) {
            return (g.MatchesAllSparse(index) && ...);
        }, groups);
    }

    template<typename WorldT>
    static bool AnyGroupHasSparse(WorldT* world) {
        auto check_group = [&](auto tag) {
            using Group = typename decltype(tag)::type;
            constexpr std::size_t kN = TypeListSize<Group>::value;
            std::array<ComponentTypeId, kN> ids{};
            ResolveIdsInto<WorldT, Group>::Into(world, ids);
            for (ComponentTypeId id : ids) {
                if (world->IsSparseId(id)) return true;
            }
            return false;
        };
        return (check_group(std::type_identity<Groups>{}) || ...);
    }
};

// Bound change-tracking filters for Changed<T>(since).
template<typename ChangedList>
struct BoundChangedFilters;

template<typename... Ts>
struct BoundChangedFilters<TypeList<Ts...>> {
    static constexpr std::size_t kCount = sizeof...(Ts);

    std::array<const ComponentChangeTracker*, kCount> trackers{};
    std::array<bool, kCount> is_sparse{};
    BoundComponents<TypeList<Ts...>> membership;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache) {
        if constexpr (kCount > 0) {
            membership.Bind(world, cache);
            std::size_t i = 0;
            auto bind_one = [&]<typename T>(std::type_identity<T>) {
                const ComponentTypeId id = world->template GetComponentTypeId<T>();
                trackers[i] = &world->RequireChangeTracker(id, ComponentNameOf<T>());
                is_sparse[i] = world->IsSparseId(id);
                ++i;
            };
            (bind_one(std::type_identity<std::remove_const_t<Ts>>{}), ...);
        } else {
            (void)world;
            (void)cache;
        }
    }

    bool AnyWorldChange(const std::array<ChangeVersion, kCount>& versions) const noexcept {
        for (std::size_t i = 0; i < kCount; ++i) {
            if (trackers[i]->max_version <= versions[i]) {
                return false;
            }
        }
        return true;
    }

    bool ArchetypeMayMatch(std::size_t aid,
                           const std::array<ChangeVersion, kCount>& versions) const noexcept {
        for (std::size_t i = 0; i < kCount; ++i) {
            if (!is_sparse[i] && trackers[i]->ArchetypeVersion(aid) <= versions[i]) {
                return false;
            }
        }
        return membership.ContainsAllDenseInArchetype(aid);
    }

    bool MatchesEntity(EntityId index, std::size_t aid,
                       const std::array<ChangeVersion, kCount>& versions) const {
        if constexpr (kCount == 0) {
            (void)index;
            (void)aid;
            (void)versions;
            return true;
        } else {
            (void)aid;
            for (std::size_t i = 0; i < kCount; ++i) {
                if (trackers[i]->EntityVersion(index) <= versions[i]) {
                    return false;
                }
            }
            return membership.ContainsAllSparse(index);
        }
    }
};

template<typename F, typename ReqTuple, typename OptTuple>
struct CallableNeedsEntity;
template<typename F, typename... Reqs, typename... Opts>
struct CallableNeedsEntity<F, std::tuple<Reqs*...>, std::tuple<Opts*...>>
    : std::bool_constant<std::is_invocable_v<F&, Entity, Reqs&..., Opts*...>> {};

template<typename F, typename... Reqs, typename... Opts>
decltype(auto) InvokeBound(F& f, Entity e, const std::tuple<Reqs*...>& req,
                           const std::tuple<Opts*...>& opt) {
    return std::apply([&](auto*... r) -> decltype(auto) {
        return std::apply([&](auto*... o) -> decltype(auto) {
            if constexpr (std::is_invocable_v<F&, Entity, Reqs&..., Opts*...>) {
                return f(e, *r..., o...);
            } else if constexpr (std::is_invocable_v<F&, Reqs&..., Opts*...>) {
                return f(*r..., o...);
            } else {
                static_assert(AlwaysFalse<F>::value,
                    "ekit: expected callable (Entity, T&..., U*...) or (T&..., U*...).");
            }
        }, opt);
    }, req);
}

template<typename F, typename Acc, typename... Reqs, typename... Opts>
decltype(auto) InvokeReduce(F& f, Acc&& acc, Entity e, const std::tuple<Reqs*...>& req,
                            const std::tuple<Opts*...>& opt) {
    return std::apply([&](auto*... r) -> decltype(auto) {
        return std::apply([&](auto*... o) -> decltype(auto) {
            if constexpr (std::is_invocable_v<F&, Acc, Entity, Reqs&..., Opts*...>) {
                return f(std::forward<Acc>(acc), e, *r..., o...);
            } else if constexpr (std::is_invocable_v<F&, Acc, Reqs&..., Opts*...>) {
                return f(std::forward<Acc>(acc), *r..., o...);
            } else {
                static_assert(AlwaysFalse<F>::value,
                    "ekit: Reduce expects callable (Acc, Entity, T&..., U*...) or (Acc, T&..., U*...).");
            }
        }, opt);
    }, req);
}

template<typename F, typename ReqList, typename OptList>
struct InvokeBoundResult;

template<typename F, typename... Reqs, typename... Opts>
struct InvokeBoundResult<F, TypeList<Reqs...>, TypeList<Opts...>> {
    static auto Deduce() {
        if constexpr (std::is_invocable_v<F&, Entity, Reqs&..., Opts*...>) {
            return std::type_identity<std::remove_cvref_t<std::invoke_result_t<F&, Entity, Reqs&..., Opts*...>>>{};
        } else if constexpr (std::is_invocable_v<F&, Reqs&..., Opts*...>) {
            return std::type_identity<std::remove_cvref_t<std::invoke_result_t<F&, Reqs&..., Opts*...>>>{};
        } else {
            static_assert(AlwaysFalse<F>::value,
                          "ekit: expected callable (Entity, T&..., U*...) or (T&..., U*...).");
        }
    }
    using type = typename decltype(Deduce())::type;
};

template<typename F, typename Id, typename... Reqs, typename... Opts>
void InvokeBatch(F& f, Id* entities, std::size_t base, std::size_t count,
                 const std::tuple<Reqs*...>& required, const std::tuple<Opts*...>& optional) {
    auto req_ptrs = BoundComponents<TypeList<Reqs...>>::template DenseAt<false>(required, base);
    auto opt_ptrs = BoundComponents<TypeList<Opts...>>::template DenseAt<true>(optional, base);
    if constexpr (std::is_invocable_v<F&, Id*, Reqs*..., Opts*..., std::size_t>) {
        auto args = std::tuple_cat(std::make_tuple(entities + base), req_ptrs, opt_ptrs, std::make_tuple(count));
        std::apply(f, args);
    } else if constexpr (std::is_invocable_v<F&, Reqs*..., Opts*..., std::size_t>) {
        auto args = std::tuple_cat(req_ptrs, opt_ptrs, std::make_tuple(count));
        std::apply(f, args);
    } else {
        static_assert(
            AlwaysFalse<F>::value,
            "ekit: unsupported batch callable signature. Expected "
            "(EntityId*, T0*, ..., U0*, ..., std::size_t) or (T0*, ..., U0*, ..., std::size_t).");
    }
}

template<std::size_t N>
std::array<ChangeVersion, N + 1> AppendVersion(const std::array<ChangeVersion, N>& arr, ChangeVersion v) {
    std::array<ChangeVersion, N + 1> out{};
    for (std::size_t i = 0; i < N; ++i) out[i] = arr[i];
    out[N] = v;
    return out;
}

template<typename List>
struct AppendTypeNames;

template<typename... Ts>
struct AppendTypeNames<TypeList<Ts...>> {
    static void Append(std::vector<std::string>& out) {
        (out.emplace_back(ComponentNameOf<std::remove_const_t<Ts>>()), ...);
    }
};

template<typename GroupsList>
struct AppendAnyGroupNames;

template<typename... Groups>
struct AppendAnyGroupNames<TypeList<Groups...>> {
    static void Append(std::vector<std::string>& out) {
        if constexpr (sizeof...(Groups) == 1) {
            (AppendTypeNames<Groups>::Append(out), ...);
        } else if constexpr (sizeof...(Groups) > 1) {
            auto append_group = [&]<typename... Ts>(std::type_identity<TypeList<Ts...>>) {
                std::string group_str = "(";
                std::size_t idx = 0;
                auto add_one = [&](const char* name) {
                    if (idx++ != 0) group_str += " | ";
                    group_str += name;
                };
                (add_one(ComponentNameOf<std::remove_const_t<Ts>>()), ...);
                group_str += ")";
                out.push_back(std::move(group_str));
            };
            (append_group(std::type_identity<Groups>{}), ...);
        }
    }
};

} // namespace detail


template<typename WorldT, typename PredicateT, typename RequiredList,
         typename OptionalList, typename ExcludedList,
         typename AnyGroupsList = TypeList<>,
         typename RequiredTagsList = TypeList<>,
         typename ChangedList = TypeList<>,
         typename EnabledList = TypeList<>,
         typename DisabledList = TypeList<>,
         bool IncludeDisabledFlag = false>
class Query {
    static_assert(detail::IsTypeList<RequiredList>::value, "ekit: internal error: RequiredList must be a TypeList.");
    static_assert(detail::IsTypeList<OptionalList>::value, "ekit: internal error: OptionalList must be a TypeList.");
    static_assert(detail::IsTypeList<ExcludedList>::value, "ekit: internal error: ExcludedList must be a TypeList.");
    static_assert(detail::IsTypeList<AnyGroupsList>::value, "ekit: internal error: AnyGroupsList must be a TypeList.");
    static_assert(detail::IsTypeList<RequiredTagsList>::value, "ekit: internal error: RequiredTagsList must be a TypeList.");
    static_assert(detail::IsTypeList<ChangedList>::value, "ekit: internal error: ChangedList must be a TypeList.");
    static_assert(detail::IsTypeList<EnabledList>::value, "ekit: internal error: EnabledList must be a TypeList.");
    static_assert(detail::IsTypeList<DisabledList>::value, "ekit: internal error: DisabledList must be a TypeList.");
    static_assert(detail::AllComponents<RequiredList>::value && detail::AllComponents<OptionalList>::value &&
                      detail::AllComponents<ExcludedList>::value && detail::AllComponentGroups<AnyGroupsList>::value &&
                      detail::AllComponents<ChangedList>::value,
                  "ekit: every type used in a Query must be declared as a component. "
                  "Add 'EKIT_COMPONENT(T)' after declaring T (or specialize ekit::IsComponent<T>).");
    static_assert(detail::AllTags<RequiredTagsList>::value,
                  "ekit: WithTag requires types declared with EKIT_TAG(T) (or IsTag<T>).");
    static_assert(detail::AllEnableable<EnabledList>::value && detail::AllEnableable<DisabledList>::value,
                  "ekit: Enabled/Disabled filters require enableable components (EKIT_ENABLEABLE()).");
    static_assert(!detail::IsEmptyList<RequiredList>::value,
                  "ekit: Query requires at least one component type. "
                  "Use world.Query<Position, Velocity>() or add With<T>() to a non-empty query.");

    template<typename T>
    using Access = std::conditional_t<std::is_const_v<WorldT>, const T, T>;

    static constexpr bool kNoPredicate = std::is_same_v<PredicateT, detail::EmptyPredicate>;
    static constexpr bool kHasAnyGroups = !detail::IsEmptyList<AnyGroupsList>::value;
    static constexpr bool kHasRequiredTags = !detail::IsEmptyList<RequiredTagsList>::value;
    static constexpr bool kHasChanged = !detail::IsEmptyList<ChangedList>::value;
    static constexpr bool kHasExplicitEnabled = !detail::IsEmptyList<EnabledList>::value;
    static constexpr bool kHasExplicitDisabled = !detail::IsEmptyList<DisabledList>::value;
    static constexpr bool kHasDefaultEnableCheck =
        !IncludeDisabledFlag && detail::AnyEnableable<RequiredList>::value;
    static constexpr bool kHasOptionalEnableMask =
        !IncludeDisabledFlag && detail::AnyEnableable<OptionalList>::value;
    static constexpr bool kHasAnyStateFilter =
        kHasChanged || kHasExplicitEnabled || kHasExplicitDisabled || kHasDefaultEnableCheck;
    static constexpr std::size_t kReqCount = detail::TypeListSize<RequiredList>::value;
    static constexpr std::size_t kExcCount = detail::TypeListSize<ExcludedList>::value;
    static constexpr std::size_t kChangedCount = detail::TypeListSize<ChangedList>::value;

public:
    explicit Query(WorldT& world)
        : world_(&world) {}

    template<typename F>
    auto Where(F&& pred) const & requires std::is_copy_constructible_v<PredicateT> {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, Next{predicate_, std::forward<F>(pred)}, skip_, take_, changed_versions_);
    }

    template<typename F>
    auto Where(F&& pred) && {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, Next{std::move(predicate_), std::forward<F>(pred)}, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto With() const {
        using NewRequired = detail::TypeListCat_t<RequiredList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, NewRequired, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto Without() const {
        using NewExcluded = detail::TypeListCat_t<ExcludedList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, NewExcluded, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto WithAny() const {
        static_assert(sizeof...(Ts) > 0, "ekit: WithAny requires at least one component type.");
        using NewAny = detail::TypeListCat_t<AnyGroupsList, TypeList<TypeList<Access<Ts>...>>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, NewAny,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto WithTag() const {
        static_assert(sizeof...(Ts) > 0, "ekit: WithTag requires at least one tag type.");
        static_assert((IsTag<std::remove_const_t<Ts>>::value && ...),
                      "ekit: WithTag requires types declared with EKIT_TAG(T).");
        using NewTags = detail::TypeListCat_t<RequiredTagsList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     NewTags, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto WithoutTag() const {
        static_assert(sizeof...(Ts) > 0, "ekit: WithoutTag requires at least one tag type.");
        static_assert((IsTag<std::remove_const_t<Ts>>::value && ...),
                      "ekit: WithoutTag requires types declared with EKIT_TAG(T).");
        return Without<Ts...>();
    }

    template<typename... Ts>
    auto Optional() const {
        using NewOptional = detail::TypeListCat_t<OptionalList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, NewOptional, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename T>
    auto Changed(ChangeVersion since) const {
        static_assert(IsComponent<std::remove_const_t<T>>::value,
                      "ekit: Changed<T> requires a declared component type.");
        using NewChanged = detail::TypeListCat_t<ChangedList, TypeList<std::remove_const_t<T>>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, NewChanged, EnabledList, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, detail::AppendVersion(changed_versions_, since));
    }

    template<typename... Ts>
    auto Enabled() const {
        static_assert(sizeof...(Ts) > 0, "ekit: Enabled requires at least one enableable component type.");
        static_assert((IsEnableable<std::remove_const_t<Ts>>::value && ...),
                      "ekit: Enabled<T> requires components marked with EKIT_ENABLEABLE().");
        using NewEnabled = detail::TypeListCat_t<EnabledList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, NewEnabled, DisabledList, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    template<typename... Ts>
    auto Disabled() const {
        static_assert(sizeof...(Ts) > 0, "ekit: Disabled requires at least one enableable component type.");
        static_assert((IsEnableable<std::remove_const_t<Ts>>::value && ...),
                      "ekit: Disabled<T> requires components marked with EKIT_ENABLEABLE().");
        using NewDisabled = detail::TypeListCat_t<DisabledList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, NewDisabled, IncludeDisabledFlag>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    auto IncludeDisabled() const {
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, AnyGroupsList,
                     RequiredTagsList, ChangedList, EnabledList, DisabledList, true>(
            *world_, predicate_, skip_, take_, changed_versions_);
    }

    Query Skip(std::size_t count) const & requires std::is_copy_constructible_v<PredicateT> {
        const std::size_t new_skip =
            (skip_ > (std::numeric_limits<std::size_t>::max)() - count)
                ? (std::numeric_limits<std::size_t>::max)()
                : skip_ + count;
        const std::size_t new_take =
            (take_ == detail::kNpos) ? detail::kNpos : (take_ > count ? take_ - count : 0);
        return Query(*world_, predicate_, new_skip, new_take, changed_versions_);
    }

    Query Skip(std::size_t count) && {
        const std::size_t new_skip =
            (skip_ > (std::numeric_limits<std::size_t>::max)() - count)
                ? (std::numeric_limits<std::size_t>::max)()
                : skip_ + count;
        const std::size_t new_take =
            (take_ == detail::kNpos) ? detail::kNpos : (take_ > count ? take_ - count : 0);
        return Query(*world_, std::move(predicate_), new_skip, new_take, changed_versions_);
    }

    Query Take(std::size_t count) const & requires std::is_copy_constructible_v<PredicateT> {
        const std::size_t new_take = (take_ == detail::kNpos) ? count : (std::min)(take_, count);
        return Query(*world_, predicate_, skip_, new_take, changed_versions_);
    }

    Query Take(std::size_t count) && {
        const std::size_t new_take = (take_ == detail::kNpos) ? count : (std::min)(take_, count);
        return Query(*world_, std::move(predicate_), skip_, new_take, changed_versions_);
    }

    Query Compile() const & requires std::is_copy_constructible_v<PredicateT> {
        Prepare();
        return *this;
    }

    Query Compile() && {
        Prepare();
        return std::move(*this);
    }

    // ------------------------------------------------------------------
    // Execution
    // ------------------------------------------------------------------

    bool QueryHasSparse() const {
        Prepare();
        return has_sparse_;
    }

    std::size_t CandidateCount() const {
        Prepare();
        if (const auto* driver = SmallestDriver()) return driver->Size();
        std::size_t count = 0;
        for (std::size_t aid : plan_->matched_aids) {
            count += world_->Archetypes()[aid]->RowCount();
        }
        return count;
    }

    // Returns a diagnostic execution plan without evaluating any user predicate.
    QueryExplainPlan Explain() const {
        Prepare();
        QueryExplainPlan plan;
        detail::AppendTypeNames<RequiredList>::Append(plan.required);
        detail::AppendTypeNames<RequiredTagsList>::Append(plan.required);
        detail::AppendTypeNames<ExcludedList>::Append(plan.excluded);
        detail::AppendAnyGroupNames<AnyGroupsList>::Append(plan.any_of);
        detail::AppendTypeNames<OptionalList>::Append(plan.optional);
        detail::AppendTypeNames<ChangedList>::Append(plan.changed);

        plan.has_predicate = !kNoPredicate;
        plan.has_enable_filter = kHasExplicitEnabled || kHasExplicitDisabled ||
                                 kHasDefaultEnableCheck || kHasOptionalEnableMask;

        auto sum_matched_rows = [&]() -> std::size_t {
            std::size_t count = 0;
            for (std::size_t aid : plan_->matched_aids) {
                count += world_->Archetypes()[aid]->RowCount();
            }
            return count;
        };

        if (!has_sparse_) {
            plan.driver = "Dense Archetypes";
            plan.matched_archetypes = plan_->matched_aids.size();
            plan.candidate_entities = sum_matched_rows();
        } else if (all_sparse_) {
            const IComponentStorage* driver = required_.Smallest();
            plan.driver = driver != nullptr
                              ? (std::string("Sparse Pool (") + driver->GetTypeName() + ")")
                              : std::string("Sparse Pool");
            plan.matched_archetypes = 0;
            plan.candidate_entities = driver != nullptr ? driver->Size() : 0;
        } else if (const IComponentStorage* driver = SmallestDriver()) {
            plan.driver = std::string("Hybrid (Sparse Pool: ") + driver->GetTypeName() +
                          " -> Archetype Filter)";
            plan.matched_archetypes = plan_->matched_aids.size();
            plan.candidate_entities = driver->Size();
        } else {
            plan.driver = "Hybrid (Dense Archetypes -> Sparse Filter)";
            plan.matched_archetypes = plan_->matched_aids.size();
            plan.candidate_entities = sum_matched_rows();
        }
        return plan;
    }

    template<typename Visitor>
    void Visit(Visitor&& visit) const {
        ExecuteSerial([&](Entity e, const auto&, const auto&) {
            const auto index = e.GetIndex();
            Access<Archetype>& a = *world_->Archetypes()[world_->EntityArchetype(index)];
            visit(e, a, world_->EntityRow(index));
            return true;
        });
    }

    template<bool, typename Visitor>
    void Visit(Visitor&& visit) const { Visit(std::forward<Visitor>(visit)); }

    template<typename F>
    void ForEach(F&& func) const {
        if (!HasSlice()) {
            ExecuteSerialFast(func);
            return;
        }
        ExecuteSerial([&](Entity e, const auto& req, const auto& opt) {
            detail::InvokeBound(func, e, req, opt);
            return true;
        });
    }

    template<typename F>
    void Each(F&& func) const { ForEach(std::forward<F>(func)); }

    template<typename F>
    void ForEachParallel(ThreadPool& pool, F&& func) const {
        RequireNoSlice("ForEachParallel");
        ExecuteParallel(pool, [&](Entity e, const auto& req, const auto& opt) {
            detail::InvokeBound(func, e, req, opt);
        });
    }

    template<typename F>
    void ForEachParallel(ThreadPool& pool, F&& func, ParallelOptions options) const {
        RequireNoSlice("ForEachParallel");
        if (options.min_batch_size != 0 && options.max_batch_size != 0 &&
            options.min_batch_size > options.max_batch_size) {
            throw EkitException("ekit: ParallelOptions::min_batch_size cannot exceed max_batch_size.");
        }
        ExecuteParallelWithOptions(pool, options, [&](Entity e, const auto& req, const auto& opt) {
            detail::InvokeBound(func, e, req, opt);
        });
    }

    template<typename F>
    void ForEachBatch(F&& func, std::size_t batch_size = (std::numeric_limits<std::size_t>::max)()) const {
        static_assert(kNoPredicate,
                      "ekit: ForEachBatch does not evaluate Where(...) predicates and would "
                      "silently drop them. Filter inside the batch callback, or use ForEach / "
                      "ForEachParallel for per-entity filtering.");
        static_assert(!kHasChanged && !kHasExplicitEnabled && !kHasExplicitDisabled,
                      "ekit: ForEachBatch does not evaluate per-entity Changed/Enabled/Disabled filters. "
                      "Use ForEach or ForEachParallel instead.");
        RequireNoSlice("ForEachBatch");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();
        if (HasActiveDefaultEnableFilter()) {
            throw EkitException(
                "ekit: ForEachBatch cannot skip individual disabled components. "
                "Use IncludeDisabled() with manual checks or ForEach / ForEachParallel.");
        }

        for (std::size_t aid : plan_->matched_aids) {
            Archetype& a = *world_->Archetypes()[aid];
            const std::size_t n = a.RowCount();
            if (n == 0) continue;
            const auto required = required_.DenseColumns(a, aid);
            const auto optional = optional_.DenseColumns(a, aid);
            Access<EntityId>* entities = a.entities.data();
            for (std::size_t base = 0; base < n;) {
                const std::size_t count = (std::min)(batch_size, n - base);
                detail::InvokeBatch(func, entities, base, count, required, optional);
                base += count;
            }
        }
    }

    template<typename F>
    void ForEachBatchParallel(ThreadPool& pool, F&& func, std::size_t batch_size = 256) const {
        static_assert(kNoPredicate,
                      "ekit: ForEachBatchParallel does not evaluate Where(...) predicates and "
                      "would silently drop them. Filter inside the batch callback, or use "
                      "ForEachParallel for per-entity filtering.");
        static_assert(!kHasChanged && !kHasExplicitEnabled && !kHasExplicitDisabled,
                      "ekit: ForEachBatchParallel does not evaluate per-entity Changed/Enabled/Disabled filters. "
                      "Use ForEach or ForEachParallel instead.");
        RequireNoSlice("ForEachBatchParallel");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();
        if (HasActiveDefaultEnableFilter()) {
            throw EkitException(
                "ekit: ForEachBatchParallel cannot skip individual disabled components. "
                "Use IncludeDisabled() with manual checks or ForEach / ForEachParallel.");
        }

        for (std::size_t aid : plan_->matched_aids) {
            Archetype& a = *world_->Archetypes()[aid];
            const std::size_t n = a.RowCount();
            if (n == 0) continue;
            const auto required = required_.DenseColumns(a, aid);
            const auto optional = optional_.DenseColumns(a, aid);
            Access<EntityId>* entities = a.entities.data();
            const std::size_t num_batches = n / batch_size + (n % batch_size != 0);
            detail::ParallelFor(pool, num_batches, [&](std::size_t b0, std::size_t b1) {
                for (std::size_t bi = b0; bi < b1; ++bi) {
                    const std::size_t base = bi * batch_size;
                    const std::size_t count = (std::min)(batch_size, n - base);
                    detail::InvokeBatch(func, entities, base, count, required, optional);
                }
            });
        }
    }

    // ------------------------------------------------------------------
    // Fast-path counts, existence, snapshots & aggregations
    // ------------------------------------------------------------------

    std::size_t Count() const {
        Prepare();
        if (take_ == 0) return 0;
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return 0;
        }
        if (CanUseUnfilteredFastPath()) {
            if (!has_sparse_) {
                std::size_t total = 0;
                for (std::size_t aid : plan_->matched_aids) {
                    total += world_->Archetypes()[aid]->RowCount();
                }
                return ApplySliceCount(total);
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups && !kHasRequiredTags) {
                if (const auto* driver = required_.Smallest()) {
                    return ApplySliceCount(driver->Size());
                }
            }
        }
        std::size_t count = 0;
        ExecuteSerial([&](Entity, const auto&, const auto&) {
            ++count;
            return true;
        });
        return count;
    }

    bool Any() const {
        Prepare();
        if (take_ == 0) return false;
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return false;
        }
        if (CanUseUnfilteredFastPath()) {
            if (!has_sparse_) {
                if (skip_ == 0) {
                    for (std::size_t aid : plan_->matched_aids) {
                        if (world_->Archetypes()[aid]->RowCount() != 0) return true;
                    }
                    return false;
                }
                return Count() != 0;
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups && !kHasRequiredTags) {
                if (const auto* driver = required_.Smallest()) {
                    return driver->Size() > skip_;
                }
            }
        }
        bool found = false;
        ExecuteSerial([&](Entity, const auto&, const auto&) {
            found = true;
            return false;
        });
        return found;
    }

    bool Empty() const {
        return !Any();
    }

    Entity FirstOrNull() const {
        Prepare();
        if (take_ == 0) return Entity::Null;
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return Entity::Null;
        }
        if (CanUseUnfilteredFastPath()) {
            if (!has_sparse_) {
                std::size_t remaining_skip = skip_;
                for (std::size_t aid : plan_->matched_aids) {
                    const auto& a = *world_->Archetypes()[aid];
                    const std::size_t rows = a.RowCount();
                    if (remaining_skip < rows) {
                        return world_->EntityAtUnchecked(a.entities[remaining_skip]);
                    }
                    remaining_skip -= rows;
                }
                return Entity::Null;
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups && !kHasRequiredTags) {
                if (const auto* driver = required_.Smallest()) {
                    const auto& entities = driver->Entities();
                    if (skip_ < entities.size()) {
                        return world_->EntityAtUnchecked(entities[skip_]);
                    }
                    return Entity::Null;
                }
            }
        }
        Entity result = Entity::Null;
        ExecuteSerial([&](Entity e, const auto&, const auto&) {
            result = e;
            return false;
        });
        return result;
    }

    void CopyEntitiesTo(std::vector<Entity>& out) const {
        out.clear();
        Prepare();
        if (take_ == 0) return;
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return;
        }

        if (CanUseUnfilteredFastPath()) {
            if (!has_sparse_) {
                const std::size_t expected = Count();
                if (expected == 0) return;
                out.reserve(expected);
                std::size_t remaining_skip = skip_;
                std::size_t remaining_take = expected;
                for (std::size_t aid : plan_->matched_aids) {
                    if (remaining_take == 0) break;
                    const auto& a = *world_->Archetypes()[aid];
                    const std::size_t rows = a.RowCount();
                    if (remaining_skip >= rows) {
                        remaining_skip -= rows;
                        continue;
                    }
                    const std::size_t begin = remaining_skip;
                    remaining_skip = 0;
                    const std::size_t count = (std::min)(rows - begin, remaining_take);
                    for (std::size_t r = begin; r < begin + count; ++r) {
                        out.push_back(world_->EntityAtUnchecked(a.entities[r]));
                    }
                    remaining_take -= count;
                }
                return;
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups && !kHasRequiredTags) {
                if (const auto* driver = required_.Smallest()) {
                    const auto& entities = driver->Entities();
                    if (skip_ >= entities.size()) return;
                    const std::size_t avail = entities.size() - skip_;
                    const std::size_t count = take_ == detail::kNpos ? avail : (std::min)(avail, take_);
                    out.reserve(count);
                    for (std::size_t i = skip_; i < skip_ + count; ++i) {
                        out.push_back(world_->EntityAtUnchecked(entities[i]));
                    }
                    return;
                }
            }
            const std::size_t candidates = CandidateCount();
            const std::size_t reserve_hint = take_ == detail::kNpos ? candidates : (std::min)(candidates, take_);
            out.reserve(reserve_hint);
        }

        ExecuteSerial([&](Entity e, const auto&, const auto&) {
            out.push_back(e);
            return true;
        });
    }

    std::vector<Entity> ToEntities() const {
        std::vector<Entity> result;
        CopyEntitiesTo(result);
        return result;
    }

    template<typename F>
    auto Sum(F&& selector) const {
        using Value = typename detail::InvokeBoundResult<F, RequiredList, OptionalList>::type;
        Value total{};
        ExecuteSerial([&](Entity e, const auto& req, const auto& opt) {
            total += detail::InvokeBound(selector, e, req, opt);
            return true;
        });
        return total;
    }

    template<typename F>
    auto Min(F&& selector) const
        -> std::optional<typename detail::InvokeBoundResult<F, RequiredList, OptionalList>::type> {
        using Value = typename detail::InvokeBoundResult<F, RequiredList, OptionalList>::type;
        std::optional<Value> best;
        ExecuteSerial([&](Entity e, const auto& req, const auto& opt) {
            auto value = detail::InvokeBound(selector, e, req, opt);
            if (!best || value < *best) {
                best.emplace(std::move(value));
            }
            return true;
        });
        return best;
    }

    template<typename F>
    auto Max(F&& selector) const
        -> std::optional<typename detail::InvokeBoundResult<F, RequiredList, OptionalList>::type> {
        using Value = typename detail::InvokeBoundResult<F, RequiredList, OptionalList>::type;
        std::optional<Value> best;
        ExecuteSerial([&](Entity e, const auto& req, const auto& opt) {
            auto value = detail::InvokeBound(selector, e, req, opt);
            if (!best || *best < value) {
                best.emplace(std::move(value));
            }
            return true;
        });
        return best;
    }

    template<typename Acc, typename F>
    Acc Reduce(Acc init, F&& reducer) const {
        ExecuteSerial([&](Entity e, const auto& req, const auto& opt) {
            init = detail::InvokeReduce(reducer, std::move(init), e, req, opt);
            return true;
        });
        return init;
    }

private:
    bool HasSlice() const noexcept {
        return skip_ != 0 || take_ != detail::kNpos;
    }

    bool HasActiveDefaultEnableFilter() const noexcept {
        if constexpr (kHasDefaultEnableCheck) {
            return required_.template AnyDefaultEnableCheckActive<DisabledList>();
        } else {
            return false;
        }
    }

    bool CanUseUnfilteredFastPath() const noexcept {
        if constexpr (!kNoPredicate || kHasChanged || kHasExplicitEnabled || kHasExplicitDisabled) {
            return false;
        } else {
            return !HasActiveDefaultEnableFilter();
        }
    }

    bool MatchesStateFilters(EntityId index, std::size_t aid, bool check_default_enable) const {
        if constexpr (kHasDefaultEnableCheck) {
            if (check_default_enable && !required_.template AllDefaultEnabled<DisabledList>(index)) return false;
        } else {
            (void)check_default_enable;
        }
        if constexpr (kHasExplicitEnabled) {
            if (!enabled_filter_.MatchesExplicitEnabled(index, aid)) return false;
        }
        if constexpr (kHasExplicitDisabled) {
            if (!disabled_filter_.MatchesExplicitDisabled(index, aid)) return false;
        }
        if constexpr (kHasChanged) {
            if (!changed_.MatchesEntity(index, aid, changed_versions_)) return false;
        }
        (void)index;
        (void)aid;
        return true;
    }

    std::size_t ApplySliceCount(std::size_t total) const noexcept {
        if (skip_ >= total) return 0;
        const std::size_t avail = total - skip_;
        return take_ == detail::kNpos ? avail : (std::min)(avail, take_);
    }

    void RequireNoSlice(const char* op) const {
        if (HasSlice()) {
            throw EkitException(std::string("ekit: Take/Skip are not supported with ") + op +
                                ". Use ForEach or ToEntities instead.");
        }
    }

    const IComponentStorage* SmallestDriver() const {
        const IComponentStorage* d = required_.Smallest();
        if constexpr (kHasRequiredTags) {
            const IComponentStorage* td = required_tags_.Smallest();
            if (td && (!d || td->Size() < d->Size())) d = td;
        }
        return d;
    }

    void Prepare() const {
        if (cache_ && cache_->version == world_->StorageVersion()) {
            return;
        }
        auto cache = world_->AcquireQueryCache();

        constexpr std::size_t kReq = detail::TypeListSize<RequiredList>::value;
        constexpr std::size_t kOpt = detail::TypeListSize<OptionalList>::value;
        constexpr std::size_t kExc = detail::TypeListSize<ExcludedList>::value;
        constexpr std::size_t kTags = detail::TypeListSize<RequiredTagsList>::value;

        std::array<ComponentTypeId, kReq> req{};
        std::array<ComponentTypeId, kOpt> opt{};
        std::array<ComponentTypeId, kExc> exc{};
        std::array<ComponentTypeId, kTags> tags{};
        detail::ResolveIdsInto<WorldT, RequiredList>::Into(world_, req);
        detail::ResolveIdsInto<WorldT, OptionalList>::Into(world_, opt);
        detail::ResolveIdsInto<WorldT, ExcludedList>::Into(world_, exc);
        detail::ResolveIdsInto<WorldT, RequiredTagsList>::Into(world_, tags);

        std::array<ComponentTypeId, kReq + kTags> dense_req{};
        std::array<ComponentTypeId, kExc> dense_exc{};
        std::size_t req_dense = 0, exc_dense = 0;
        bool has_sparse = false;
        bool all_sparse = true;
        for (ComponentTypeId id : req) {
            if (world_->IsTagId(id)) {
                throw EkitException(
                    "ekit: zero-size tag cannot be queried as a data component. "
                    "Use Query<...>().WithTag<T>() instead.");
            }
            if (world_->IsSparseId(id)) {
                has_sparse = true;
            } else {
                dense_req[req_dense++] = id;
                all_sparse = false;
            }
        }
        for (ComponentTypeId id : tags) {
            if (world_->IsSparseId(id)) {
                has_sparse = true;
            } else {
                dense_req[req_dense++] = id;
                all_sparse = false;
            }
        }
        for (ComponentTypeId id : exc) {
            if (world_->IsSparseId(id)) {
                has_sparse = true;
            } else {
                dense_exc[exc_dense++] = id;
                all_sparse = false;
            }
        }
        for (ComponentTypeId id : opt) {
            if (world_->IsTagId(id)) {
                throw EkitException(
                    "ekit: zero-size tag cannot be used in Optional<T>(). "
                    "Use world.HasTag<T>(e) or WithTag<T>() instead.");
            }
            if (world_->IsSparseId(id)) {
                has_sparse = true;
            } else {
                all_sparse = false;
            }
        }

        required_.Bind(world_, *cache);
        optional_.Bind(world_, *cache);
        excluded_.Bind(world_, *cache);
        if constexpr (kHasRequiredTags) {
            required_tags_.Bind(world_, *cache);
        }
        if constexpr (kHasChanged) {
            changed_.Bind(world_, *cache);
            for (bool sp : changed_.is_sparse) {
                if (!sp) all_sparse = false;
            }
        }
        if constexpr (kHasExplicitEnabled) {
            enabled_filter_.Bind(world_, *cache);
        }
        if constexpr (kHasExplicitDisabled) {
            disabled_filter_.Bind(world_, *cache);
        }

        std::vector<std::vector<ComponentTypeId>> dense_any_groups;
        bool any_has_sparse = false;
        if constexpr (kHasAnyGroups) {
            any_groups_.Bind(world_, *cache, dense_any_groups, any_has_sparse, all_sparse);
            if (any_has_sparse) {
                has_sparse = true;
            }
            if (dense_any_groups.size() > 1) {
                std::sort(dense_any_groups.begin(), dense_any_groups.end());
                dense_any_groups.erase(std::unique(dense_any_groups.begin(), dense_any_groups.end()),
                                       dense_any_groups.end());
            }
        }
        has_sparse_ = has_sparse;
        all_sparse_ = all_sparse;
        any_has_sparse_ = any_has_sparse;

        if constexpr (kReq + kTags > 1) {
            if (req_dense > 1) {
                std::sort(dense_req.begin(), dense_req.begin() + req_dense);
                req_dense = static_cast<std::size_t>(
                    std::unique(dense_req.begin(), dense_req.begin() + req_dense) - dense_req.begin());
            }
        }
        if constexpr (kExc > 1) {
            if (exc_dense > 1) {
                std::sort(dense_exc.begin(), dense_exc.begin() + exc_dense);
                exc_dense = static_cast<std::size_t>(
                    std::unique(dense_exc.begin(), dense_exc.begin() + exc_dense) - dense_exc.begin());
            }
        }
        plan_ = &cache->GetPlan(
            std::span<const ComponentTypeId>(dense_req.data(), req_dense),
            std::span<const ComponentTypeId>(dense_exc.data(), exc_dense),
            dense_any_groups,
            world_->Archetypes());
        cache_ = std::move(cache);
    }

    template<typename Required, typename Optional, typename Func>
    void EmitFast(EntityId index, const Required& req, Optional opt, Func& func) const {
        if constexpr (kHasOptionalEnableMask) {
            optional_.template MaskOptionalDisabled<IncludeDisabledFlag>(index, opt);
        }
        constexpr bool pred_needs_entity =
            !kNoPredicate && detail::CallableNeedsEntity<PredicateT, Required, Optional>::value;
        constexpr bool fn_needs_entity =
            detail::CallableNeedsEntity<Func, Required, Optional>::value;
        Entity e = Entity::Null;
        if constexpr (pred_needs_entity || fn_needs_entity) {
            e = world_->EntityAtUnchecked(index);
        }
        if constexpr (!kNoPredicate) {
            if (!detail::InvokeBound(predicate_, e, req, opt)) return;
        }
        detail::InvokeBound(func, e, req, opt);
    }

    template<typename Func>
    void ExecuteSerialFast(Func& func) const {
        typename WorldT::VisitGuard guard(*world_);
        Prepare();
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return;
        }

        if (!has_sparse_) {
            const bool check_default_enable = HasActiveDefaultEnableFilter();
            const bool need_state_check = kHasChanged || kHasExplicitEnabled ||
                                          kHasExplicitDisabled || check_default_enable;
            for (std::size_t aid : plan_->matched_aids) {
                if constexpr (kHasChanged) {
                    if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) continue;
                }
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                if (rows == 0) continue;
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                if (!need_state_check) {
                    for (std::size_t row = 0; row < rows; ++row) {
                        auto req = required_.template DenseAt<false>(req_bases, row);
                        auto opt = optional_.template DenseAt<true>(opt_bases, row);
                        EmitFast(a.entities[row], req, opt, func);
                    }
                } else {
                    for (std::size_t row = 0; row < rows; ++row) {
                        const EntityId idx = a.entities[row];
                        if (!MatchesStateFilters(idx, aid, check_default_enable)) continue;
                        auto req = required_.template DenseAt<false>(req_bases, row);
                        auto opt = optional_.template DenseAt<true>(opt_bases, row);
                        EmitFast(idx, req, opt, func);
                    }
                }
            }
            return;
        }

        if (all_sparse_) {
            required_.DispatchSmallest([&](auto& driver) {
                using T = typename std::remove_cvref_t<decltype(driver)>::ValueType;
                const auto& entities = driver.Entities();
                const std::size_t n = entities.size();
                for (std::size_t row = 0; row < n; ++row) {
                    const auto index = entities[row];
                    auto req = required_.template SparseAt<T>(index, row);
                    if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) continue;
                    if constexpr (kHasRequiredTags) {
                        if (!required_tags_.ContainsAllSparse(index)) continue;
                    }
                    if (excluded_.ContainsAnySparse(index)) continue;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) continue;
                    }
                    if constexpr (kHasAnyStateFilter) {
                        if (!MatchesStateFilters(index, world_->EntityArchetype(index), HasActiveDefaultEnableFilter())) continue;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    EmitFast(index, req, opt, func);
                }
            });
            return;
        }

        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) {
            if (!plan_->matches[aid]) return;
            if constexpr (kHasChanged) {
                if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) return;
            }
            if constexpr (kHasRequiredTags) {
                if (!required_tags_.ContainsAll(index, aid)) return;
            }
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
            if (excluded_.ContainsAny(index, aid)) return;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return;
            }
            if constexpr (kHasAnyStateFilter) {
                if (!MatchesStateFilters(index, aid, HasActiveDefaultEnableFilter())) return;
            }
            auto opt = optional_.Get(index, a, aid, row);
            EmitFast(index, req, opt, func);
        };

        if (const auto* driver = SmallestDriver()) {
            const auto& entities = driver->Entities();
            for (std::size_t i = 0; i < entities.size(); ++i) {
                const auto index = entities[i];
                row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index));
            }
        } else {
            for (std::size_t aid : plan_->matched_aids) {
                if constexpr (kHasChanged) {
                    if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) continue;
                }
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                for (std::size_t row = 0; row < rows; ++row) {
                    row_visit(a.entities[row], aid, row);
                }
            }
        }
    }

    template<typename Required, typename Optional, typename Visitor>
    bool EmitSerial(EntityId index, const Required& req, Optional opt, Visitor& visit,
                    std::size_t& skipped, std::size_t& taken) const {
        if constexpr (kHasOptionalEnableMask) {
            optional_.template MaskOptionalDisabled<IncludeDisabledFlag>(index, opt);
        }
        const auto e = world_->EntityAtUnchecked(index);
        if constexpr (!kNoPredicate) {
            if (!detail::InvokeBound(predicate_, e, req, opt)) return true;
        }
        if (skipped < skip_) {
            ++skipped;
            return true;
        }
        const bool keep_going = visit(e, req, opt);
        if (take_ != detail::kNpos && ++taken >= take_) {
            return false;
        }
        return keep_going;
    }

    template<typename Required, typename Optional, typename Visitor>
    void EmitParallel(EntityId index, const Required& req, Optional opt, Visitor& visit) const {
        if constexpr (kHasOptionalEnableMask) {
            optional_.template MaskOptionalDisabled<IncludeDisabledFlag>(index, opt);
        }
        const auto e = world_->EntityAtUnchecked(index);
        if constexpr (!kNoPredicate) {
            if (!detail::InvokeBound(predicate_, e, req, opt)) return;
        }
        visit(e, req, opt);
    }

    template<typename Visitor>
    void ExecuteSerial(Visitor&& visit) const {
        typename WorldT::VisitGuard guard(*world_);
        Prepare();
        if (take_ == 0) return;
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return;
        }

        std::size_t skipped = 0;
        std::size_t taken = 0;

        if (!has_sparse_) {
            const bool check_default_enable = HasActiveDefaultEnableFilter();
            const bool need_state_check = kHasChanged || kHasExplicitEnabled ||
                                          kHasExplicitDisabled || check_default_enable;
            for (std::size_t aid : plan_->matched_aids) {
                if constexpr (kHasChanged) {
                    if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) continue;
                }
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                if (rows == 0) continue;
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (std::size_t row = 0; row < rows; ++row) {
                    const EntityId idx = a.entities[row];
                    if (need_state_check && !MatchesStateFilters(idx, aid, check_default_enable)) continue;
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    if (!EmitSerial(idx, req, opt, visit, skipped, taken)) return;
                }
            }
            return;
        }

        if (all_sparse_) {
            required_.DispatchSmallest([&](auto& driver) {
                using T = typename std::remove_cvref_t<decltype(driver)>::ValueType;
                const auto& entities = driver.Entities();
                const std::size_t n = entities.size();
                for (std::size_t row = 0; row < n; ++row) {
                    const auto index = entities[row];
                    auto req = required_.template SparseAt<T>(index, row);
                    if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) continue;
                    if constexpr (kHasRequiredTags) {
                        if (!required_tags_.ContainsAllSparse(index)) continue;
                    }
                    if (excluded_.ContainsAnySparse(index)) continue;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) continue;
                    }
                    if constexpr (kHasAnyStateFilter) {
                        if (!MatchesStateFilters(index, world_->EntityArchetype(index), HasActiveDefaultEnableFilter())) continue;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    if (!EmitSerial(index, req, opt, visit, skipped, taken)) return;
                }
            });
            return;
        }

        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) -> bool {
            if (!plan_->matches[aid]) return true;
            if constexpr (kHasChanged) {
                if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) return true;
            }
            if constexpr (kHasRequiredTags) {
                if (!required_tags_.ContainsAll(index, aid)) return true;
            }
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return true;
            if (excluded_.ContainsAny(index, aid)) return true;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return true;
            }
            if constexpr (kHasAnyStateFilter) {
                if (!MatchesStateFilters(index, aid, HasActiveDefaultEnableFilter())) return true;
            }
            auto opt = optional_.Get(index, a, aid, row);
            return EmitSerial(index, req, opt, visit, skipped, taken);
        };

        if (const auto* driver = SmallestDriver()) {
            const auto& entities = driver->Entities();
            for (std::size_t i = 0; i < entities.size(); ++i) {
                const auto index = entities[i];
                if (!row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index))) return;
            }
        } else {
            for (std::size_t aid : plan_->matched_aids) {
                if constexpr (kHasChanged) {
                    if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) continue;
                }
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                for (std::size_t row = 0; row < rows; ++row) {
                    if (!row_visit(a.entities[row], aid, row)) return;
                }
            }
        }
    }

    template<typename Dispatch, typename F>
    void ForEachArchetypeRangeParallelImpl(ThreadPool& pool, Dispatch&& dispatch, F&& process) const {
        struct Range { std::size_t end, aid; };
        std::vector<Range> ranges;
        std::size_t first = 0, total = 0;
        const bool single = pool.ThreadCount() <= 1;
        for (std::size_t aid : plan_->matched_aids) {
            if constexpr (kHasChanged) {
                if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) continue;
            }
            const auto rows = world_->Archetypes()[aid]->RowCount();
            if (!rows) continue;
            if (single) {
                process(aid, 0, rows);
                continue;
            }
            if (total == 0) first = aid;
            else if (ranges.empty()) ranges.push_back({total, first});
            total += rows;
            if (!ranges.empty()) ranges.push_back({total, aid});
        }
        if (total == 0) return;
        dispatch(total, [&](std::size_t begin, std::size_t end) {
            if (ranges.empty()) {
                process(first, begin, end);
                return;
            }
            auto it = std::upper_bound(ranges.begin(), ranges.end(), begin,
                [](std::size_t row, const Range& range) { return row < range.end; });
            while (begin < end) {
                const auto offset = it == ranges.begin() ? 0 : (it - 1)->end;
                const auto stop = (std::min)(end, it->end);
                process(it->aid, begin - offset, stop - offset);
                begin = stop;
                ++it;
            }
        });
    }

    template<typename F>
    void ForEachArchetypeRangeParallel(ThreadPool& pool, F&& process) const {
        ForEachArchetypeRangeParallelImpl(
            pool,
            [&](std::size_t total, auto&& fn) { detail::ParallelFor(pool, total, fn); },
            std::forward<F>(process));
    }

    template<typename Dispatch, typename Visitor>
    void ExecuteParallelImpl(ThreadPool& pool, Dispatch&& dispatch, Visitor&& visit) const {
        typename WorldT::VisitGuard guard(*world_);
        Prepare();
        if constexpr (kHasChanged) {
            if (!changed_.AnyWorldChange(changed_versions_)) return;
        }
        auto run = [&](std::size_t count, auto&& body) {
            dispatch(count, [&](std::size_t begin, std::size_t end) {
                for (auto i = begin; i < end; ++i) body(i);
            });
        };
        if (!has_sparse_) {
            const bool check_default_enable = HasActiveDefaultEnableFilter();
            const bool need_state_check = kHasChanged || kHasExplicitEnabled ||
                                          kHasExplicitDisabled || check_default_enable;
            ForEachArchetypeRangeParallelImpl(pool, dispatch, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (auto row = begin; row < end; ++row) {
                    const EntityId idx = a.entities[row];
                    if (need_state_check && !MatchesStateFilters(idx, aid, check_default_enable)) continue;
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    EmitParallel(idx, req, opt, visit);
                }
            });
            return;
        }
        if (all_sparse_) {
            required_.DispatchSmallest([&](auto& driver) {
                using T = typename std::remove_cvref_t<decltype(driver)>::ValueType;
                const auto& entities = driver.Entities();
                run(entities.size(), [&](std::size_t row) {
                    const auto index = entities[row];
                    auto req = required_.template SparseAt<T>(index, row);
                    if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
                    if constexpr (kHasRequiredTags) {
                        if (!required_tags_.ContainsAllSparse(index)) return;
                    }
                    if (excluded_.ContainsAnySparse(index)) return;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) return;
                    }
                    if constexpr (kHasAnyStateFilter) {
                        if (!MatchesStateFilters(index, world_->EntityArchetype(index), HasActiveDefaultEnableFilter())) return;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    EmitParallel(index, req, opt, visit);
                });
            });
            return;
        }
        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) {
            if (!plan_->matches[aid]) return;
            if constexpr (kHasChanged) {
                if (!changed_.ArchetypeMayMatch(aid, changed_versions_)) return;
            }
            if constexpr (kHasRequiredTags) {
                if (!required_tags_.ContainsAll(index, aid)) return;
            }
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
            if (excluded_.ContainsAny(index, aid)) return;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return;
            }
            if constexpr (kHasAnyStateFilter) {
                if (!MatchesStateFilters(index, aid, HasActiveDefaultEnableFilter())) return;
            }
            auto opt = optional_.Get(index, a, aid, row);
            EmitParallel(index, req, opt, visit);
        };
        if (const auto* driver = SmallestDriver()) {
            const auto& entities = driver->Entities();
            run(entities.size(), [&](std::size_t i) {
                const auto index = entities[i];
                row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index));
            });
        } else {
            ForEachArchetypeRangeParallelImpl(pool, dispatch, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                for (auto row = begin; row < end; ++row) row_visit(a.entities[row], aid, row);
            });
        }
    }

    template<typename Visitor>
    void ExecuteParallel(ThreadPool& pool, Visitor&& visit) const {
        ExecuteParallelImpl(
            pool,
            [&](std::size_t count, auto&& fn) { detail::ParallelFor(pool, count, fn); },
            std::forward<Visitor>(visit));
    }

    template<typename Visitor>
    void ExecuteParallelWithOptions(ThreadPool& pool, ParallelOptions options, Visitor&& visit) const {
        ExecuteParallelImpl(
            pool,
            [&](std::size_t count, auto&& fn) { detail::ParallelFor(pool, count, fn, options); },
            std::forward<Visitor>(visit));
    }

    template<typename List>
    bool ListHasSparseId() const {
        constexpr std::size_t kN = detail::TypeListSize<List>::value;
        if constexpr (kN != 0) {
            std::array<ComponentTypeId, kN> ids{};
            detail::ResolveIdsInto<WorldT, List>::Into(world_, ids);
            for (ComponentTypeId id : ids) {
                if (world_->IsSparseId(id)) {
                    return true;
                }
            }
        }
        return false;
    }

    void RequireAllDense() const {
        bool any_sparse = false;
        if constexpr (kHasAnyGroups) {
            any_sparse = detail::BoundAnyGroups<AnyGroupsList>::AnyGroupHasSparse(world_);
        }
        if (ListHasSparseId<RequiredList>() || ListHasSparseId<OptionalList>() ||
            ListHasSparseId<ExcludedList>() || ListHasSparseId<RequiredTagsList>() || any_sparse) {
            throw EkitException(
                "ekit: ForEachBatch requires every queried component (required, optional, "
                "excluded, WithAny and WithTag) to be dense (archetype SoA). Access sparse components inside "
                "the callback via world.TryGet/Get instead, or use ForEach for sparse filters.");
        }
    }

    Query(WorldT& world, PredicateT pred, std::size_t skip = 0, std::size_t take = detail::kNpos,
          std::array<ChangeVersion, kChangedCount> changed_versions = {})
        : world_(&world), predicate_(std::move(pred)), skip_(skip), take_(take),
          changed_versions_(changed_versions) {}

    template<typename, typename, typename, typename, typename, typename, typename,
             typename, typename, typename, bool>
    friend class Query;

    mutable std::shared_ptr<const typename WorldT::QueryCache> cache_;
    mutable bool has_sparse_ = false;
    mutable bool all_sparse_ = false;
    mutable bool any_has_sparse_ = false;
    mutable detail::BoundComponents<RequiredList> required_;
    mutable detail::BoundComponents<OptionalList> optional_;
    mutable detail::BoundComponents<ExcludedList> excluded_;
    mutable detail::BoundAnyGroups<AnyGroupsList> any_groups_;
    mutable detail::BoundComponents<RequiredTagsList> required_tags_;
    mutable detail::BoundChangedFilters<ChangedList> changed_;
    mutable detail::BoundComponents<EnabledList> enabled_filter_;
    mutable detail::BoundComponents<DisabledList> disabled_filter_;
    mutable const typename WorldT::QueryCache::Plan* plan_ = nullptr;

    WorldT* world_;
    mutable PredicateT predicate_;
    std::size_t skip_ = 0;
    std::size_t take_ = detail::kNpos;
    std::array<ChangeVersion, kChangedCount> changed_versions_{};
};

} // namespace ekit
