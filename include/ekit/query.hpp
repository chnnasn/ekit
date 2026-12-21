#pragma once
// ekit - query.hpp
//
// Fluent, LINQ/Unity-DOTS style queries:
//
//   world.Query<Position, Velocity>()
//        .WithAny<Player, Enemy>()
//        .Without<Disabled>()
//        .Where([](Position& p, Velocity& v) { return v.x > 0.f; })
//        .Take(100)
//        .ForEach([](Entity e, Position& p, Velocity& v) { ... });
//
// Components may be dense (archetype, SoA columns) or sparse (per-type sparse
// sets). Queries with required sparse components iterate the smallest required
// sparse pool; other queries iterate matching archetypes. Bindings are cached
// on the query object and refreshed when storage metadata changes.
//
// Combinators:
//   With<Ts...>()     - require additional components (also passed to the
//                       callable, appended after the queried ones).
//   Without<Ts...>()  - require the entities to NOT have these components.
//   WithAny<Ts...>()  - require the entities to have at least one of Ts...
//                       (filter only; not passed to the callable).
//   Optional<Ts...>() - entities may or may not have these; passed as pointers.
//   Where(predicate)  - runtime filter over the full component set.
//   Skip(n) / Take(n) - slice matching entities in traversal order.
//   Compile()         - eagerly prepare bindings and archetype match plan.
//
// Execution & terminal operations:
//   ForEach / Each / ForEachParallel / ForEachBatch / ForEachBatchParallel
//   Count / Any / Empty / FirstOrNull / ToEntities / CopyEntitiesTo
//   Sum / Min / Max / Reduce

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <span>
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

// Combines two predicates with logical AND. This lets `Where` chains compose
// instead of silently keeping only the last filter, and it stores lambdas by
// value so capturing lambdas do not need to be default-constructible.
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

template<typename Groups>
struct AllComponentGroups;
template<typename... Lists>
struct AllComponentGroups<TypeList<Lists...>>
    : std::bool_constant<(AllComponents<Lists>::value && ...)> {};

template<typename WorldT, typename List>
struct ResolveIdsInto;
template<typename WorldT, typename... Ts>
struct ResolveIdsInto<WorldT, TypeList<Ts...>> {
    // Resolves the component ids of a TypeList into a fixed-size stack array
    // so Prepare() performs no heap allocation when the shared world-level
    // plan cache is already warm.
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
    using Storage = ComponentStorage<std::remove_const_t<T>>;
    std::conditional_t<std::is_const_v<T>, const Storage, Storage>* sparse = nullptr;
    // Points into the World's shared query cache; the owning Query keeps the
    // cache snapshot alive for as long as it uses this binding.
    const std::vector<std::int16_t>* columns = nullptr;

    template<typename WorldT>
    void Bind(WorldT* world, const typename WorldT::QueryCache& cache) {
        const auto id = world->template GetComponentTypeId<T>();
        sparse = world->IsSparseId(id) ? &world->template GetSparseStorage<T>() : nullptr;
        columns = &cache.ColumnIndices(id, world->Archetypes());
    }

    bool Has(EntityId index, std::size_t aid) const {
        if (sparse) return sparse->Contains(index);
        return (*columns)[aid] >= 0;
    }

    T* Get(EntityId index, Archetype& a, std::size_t aid, std::size_t row) const {
        if (sparse) return sparse->TryGet(index);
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

    bool ContainsAny(EntityId index, std::size_t aid) const {
        return std::apply([&](const auto&... b) {
            return (b.Has(index, aid) || ...);
        }, bindings);
    }

    bool ContainsAnySparse(EntityId index) const {
        return std::apply([&](const auto&... b) {
            return ((b.sparse && b.sparse->Contains(index)) || ...);
        }, bindings);
    }

    auto Get(EntityId index, Archetype& a, std::size_t aid, std::size_t row) const {
        return std::apply([&](const auto&... b) {
            return std::tuple<Ts*...>{b.Get(index, a, aid, row)...};
        }, bindings);
    }
    // Resolve column bases per execution/archetype, never across structural changes.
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
                if (!dispatched && binding.sparse == driver) {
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
                if (binding.sparse && (!result || binding.sparse->Size() < result->Size()))
                    result = binding.sparse;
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
        if (!has_sparse) return true; // already filtered at archetype level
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

// Invokes a dense-only batch callable with raw SoA component pointers.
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

} // namespace detail


template<typename WorldT, typename PredicateT, typename RequiredList,
         typename OptionalList, typename ExcludedList,
         typename AnyGroupsList = TypeList<>>
class Query {
    static_assert(detail::IsTypeList<RequiredList>::value, "ekit: internal error: RequiredList must be a TypeList.");
    static_assert(detail::IsTypeList<OptionalList>::value, "ekit: internal error: OptionalList must be a TypeList.");
    static_assert(detail::IsTypeList<ExcludedList>::value, "ekit: internal error: ExcludedList must be a TypeList.");
    static_assert(detail::IsTypeList<AnyGroupsList>::value, "ekit: internal error: AnyGroupsList must be a TypeList.");
    static_assert(detail::AllComponents<RequiredList>::value && detail::AllComponents<OptionalList>::value &&
                      detail::AllComponents<ExcludedList>::value && detail::AllComponentGroups<AnyGroupsList>::value,
                  "ekit: every type used in a Query must be declared as a component. "
                  "Add 'EKIT_COMPONENT(T)' after declaring T (or specialize ekit::IsComponent<T>).");
    static_assert(!detail::IsEmptyList<RequiredList>::value,
                  "ekit: Query requires at least one component type. "
                  "Use world.Query<Position, Velocity>() or add With<T>() to a non-empty query.");

    template<typename T>
    using Access = std::conditional_t<std::is_const_v<WorldT>, const T, T>;

    static constexpr bool kNoPredicate = std::is_same_v<PredicateT, detail::EmptyPredicate>;
    static constexpr bool kHasAnyGroups = !detail::IsEmptyList<AnyGroupsList>::value;
    static constexpr std::size_t kReqCount = detail::TypeListSize<RequiredList>::value;
    static constexpr std::size_t kExcCount = detail::TypeListSize<ExcludedList>::value;

public:
    explicit Query(WorldT& world)
        : world_(&world) {}

    template<typename F>
    auto Where(F&& pred) const & requires std::is_copy_constructible_v<PredicateT> {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList, AnyGroupsList>(
            *world_, Next{predicate_, std::forward<F>(pred)}, skip_, take_);
    }

    template<typename F>
    auto Where(F&& pred) && {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList, AnyGroupsList>(
            *world_, Next{std::move(predicate_), std::forward<F>(pred)}, skip_, take_);
    }

    template<typename... Ts>
    auto With() const -> Query<WorldT, PredicateT, detail::TypeListCat_t<RequiredList, TypeList<Access<Ts>...>>,
                               OptionalList, ExcludedList, AnyGroupsList> {
        using NewRequired = detail::TypeListCat_t<RequiredList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, NewRequired, OptionalList, ExcludedList, AnyGroupsList>(
            *world_, predicate_, skip_, take_);
    }

    template<typename... Ts>
    auto Without() const -> Query<WorldT, PredicateT, RequiredList, OptionalList,
                                  detail::TypeListCat_t<ExcludedList, TypeList<Access<Ts>...>>, AnyGroupsList> {
        using NewExcluded = detail::TypeListCat_t<ExcludedList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, NewExcluded, AnyGroupsList>(
            *world_, predicate_, skip_, take_);
    }

    template<typename... Ts>
    auto WithAny() const -> Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList,
                                  detail::TypeListCat_t<AnyGroupsList, TypeList<TypeList<Access<Ts>...>>>> {
        static_assert(sizeof...(Ts) > 0, "ekit: WithAny requires at least one component type.");
        using NewAny = detail::TypeListCat_t<AnyGroupsList, TypeList<TypeList<Access<Ts>...>>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, ExcludedList, NewAny>(
            *world_, predicate_, skip_, take_);
    }

    template<typename... Ts>
    auto Optional() const -> Query<WorldT, PredicateT, RequiredList,
                                   detail::TypeListCat_t<OptionalList, TypeList<Access<Ts>...>>, ExcludedList,
                                   AnyGroupsList> {
        using NewOptional = detail::TypeListCat_t<OptionalList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, NewOptional, ExcludedList, AnyGroupsList>(
            *world_, predicate_, skip_, take_);
    }

    Query Skip(std::size_t count) const & requires std::is_copy_constructible_v<PredicateT> {
        const std::size_t new_skip =
            (skip_ > (std::numeric_limits<std::size_t>::max)() - count)
                ? (std::numeric_limits<std::size_t>::max)()
                : skip_ + count;
        const std::size_t new_take =
            (take_ == detail::kNpos) ? detail::kNpos : (take_ > count ? take_ - count : 0);
        return Query(*world_, predicate_, new_skip, new_take);
    }

    Query Skip(std::size_t count) && {
        const std::size_t new_skip =
            (skip_ > (std::numeric_limits<std::size_t>::max)() - count)
                ? (std::numeric_limits<std::size_t>::max)()
                : skip_ + count;
        const std::size_t new_take =
            (take_ == detail::kNpos) ? detail::kNpos : (take_ > count ? take_ - count : 0);
        return Query(*world_, std::move(predicate_), new_skip, new_take);
    }

    Query Take(std::size_t count) const & requires std::is_copy_constructible_v<PredicateT> {
        const std::size_t new_take = (take_ == detail::kNpos) ? count : (std::min)(take_, count);
        return Query(*world_, predicate_, skip_, new_take);
    }

    Query Take(std::size_t count) && {
        const std::size_t new_take = (take_ == detail::kNpos) ? count : (std::min)(take_, count);
        return Query(*world_, std::move(predicate_), skip_, new_take);
    }

    // Eagerly resolves bindings and caches the archetype match plan.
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

    // Candidates before dense/sparse filters and Where. Read current pool sizes
    // even when bindings are cached.
    std::size_t CandidateCount() const {
        Prepare();
        if (const auto* driver = required_.Smallest()) return driver->Size();
        std::size_t count = 0;
        for (std::size_t aid : plan_->matched_aids) {
            count += world_->Archetypes()[aid]->RowCount();
        }
        return count;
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

    // Dense-only SoA batch iteration. Throws when a queried component is sparse.
    // Where(...) predicates are NOT evaluated by batch iteration (a per-entity
    // filter would defeat the whole SoA batch point), so chaining Where with
    // ForEachBatch is a compile error instead of a silently dropped filter.
    template<typename F>
    void ForEachBatch(F&& func, std::size_t batch_size = (std::numeric_limits<std::size_t>::max)()) const {
        static_assert(kNoPredicate,
                      "ekit: ForEachBatch does not evaluate Where(...) predicates and would "
                      "silently drop them. Filter inside the batch callback, or use ForEach / "
                      "ForEachParallel for per-entity filtering.");
        RequireNoSlice("ForEachBatch");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();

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
        RequireNoSlice("ForEachBatchParallel");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();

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
        if constexpr (kNoPredicate) {
            if (!has_sparse_) {
                std::size_t total = 0;
                for (std::size_t aid : plan_->matched_aids) {
                    total += world_->Archetypes()[aid]->RowCount();
                }
                return ApplySliceCount(total);
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups) {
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
        if constexpr (kNoPredicate) {
            if (!has_sparse_) {
                if (skip_ == 0) {
                    for (std::size_t aid : plan_->matched_aids) {
                        if (world_->Archetypes()[aid]->RowCount() != 0) return true;
                    }
                    return false;
                }
                return Count() != 0;
            }
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups) {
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
        if constexpr (kNoPredicate) {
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
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups) {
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

    // Collects matching entity handles into a caller-owned vector (preserving capacity).
    void CopyEntitiesTo(std::vector<Entity>& out) const {
        out.clear();
        Prepare();
        if (take_ == 0) return;

        if constexpr (kNoPredicate) {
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
            if constexpr (kReqCount == 1 && kExcCount == 0 && !kHasAnyGroups) {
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

    // Collect handles, never references. Structural edits are safe after the
    // traversal returns. Check IsAlive if an earlier edit can destroy a match.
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

    // Binds this query against the World's shared plan cache. When the cache
    // is already warm for the current storage version (the common case for
    // temporaries like `world.Query<A, B>().ForEach(...)`), this performs no
    // heap allocation and no archetype scan: ids are resolved into stack
    // arrays, and bindings / plans point straight into the shared cache.
    void Prepare() const {
        if (cache_ && cache_->version == world_->StorageVersion()) {
            return;
        }
        auto cache = world_->AcquireQueryCache();

        constexpr std::size_t kReq = detail::TypeListSize<RequiredList>::value;
        constexpr std::size_t kOpt = detail::TypeListSize<OptionalList>::value;
        constexpr std::size_t kExc = detail::TypeListSize<ExcludedList>::value;
        std::array<ComponentTypeId, kReq> req{};
        std::array<ComponentTypeId, kOpt> opt{};
        std::array<ComponentTypeId, kExc> exc{};
        detail::ResolveIdsInto<WorldT, RequiredList>::Into(world_, req);
        detail::ResolveIdsInto<WorldT, OptionalList>::Into(world_, opt);
        detail::ResolveIdsInto<WorldT, ExcludedList>::Into(world_, exc);

        std::array<ComponentTypeId, kReq> dense_req{};
        std::array<ComponentTypeId, kExc> dense_exc{};
        std::size_t req_dense = 0, exc_dense = 0;
        bool has_sparse = false;
        bool all_sparse = true;
        for (ComponentTypeId id : req) {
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
            if (world_->IsSparseId(id)) {
                has_sparse = true;
            } else {
                all_sparse = false;
            }
        }

        required_.Bind(world_, *cache);
        optional_.Bind(world_, *cache);
        excluded_.Bind(world_, *cache);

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

        // Canonicalize dense filter signatures so Query<A, B> and Query<B, A>
        // share the same cached plan in World::QueryCache.
        if constexpr (kReq > 1) {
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
    void EmitFast(EntityId index, const Required& req, const Optional& opt, Func& func) const {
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

        if (!has_sparse_) {
            for (std::size_t aid : plan_->matched_aids) {
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                if (rows == 0) continue;
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (std::size_t row = 0; row < rows; ++row) {
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    EmitFast(a.entities[row], req, opt, func);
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
                    auto exc = excluded_.template SparseAt<T>(index, row);
                    if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) continue;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) continue;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    EmitFast(index, req, opt, func);
                }
            });
            return;
        }

        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) {
            if (!plan_->matches[aid]) return;
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
            auto exc = excluded_.Get(index, a, aid, row);
            if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return;
            }
            auto opt = optional_.Get(index, a, aid, row);
            EmitFast(index, req, opt, func);
        };

        if (const auto* driver = required_.Smallest()) {
            const auto& entities = driver->Entities();
            for (std::size_t i = 0; i < entities.size(); ++i) {
                const auto index = entities[i];
                row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index));
            }
        } else {
            for (std::size_t aid : plan_->matched_aids) {
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                for (std::size_t row = 0; row < rows; ++row) {
                    row_visit(a.entities[row], aid, row);
                }
            }
        }
    }

    template<typename Required, typename Optional, typename Visitor>
    bool EmitSerial(EntityId index, const Required& req, const Optional& opt, Visitor& visit,
                    std::size_t& skipped, std::size_t& taken) const {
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
    void EmitParallel(EntityId index, const Required& req, const Optional& opt, Visitor& visit) const {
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

        std::size_t skipped = 0;
        std::size_t taken = 0;

        if (!has_sparse_) {
            for (std::size_t aid : plan_->matched_aids) {
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                if (rows == 0) continue;
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (std::size_t row = 0; row < rows; ++row) {
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    if (!EmitSerial(a.entities[row], req, opt, visit, skipped, taken)) return;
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
                    auto exc = excluded_.template SparseAt<T>(index, row);
                    if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) continue;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) continue;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    if (!EmitSerial(index, req, opt, visit, skipped, taken)) return;
                }
            });
            return;
        }

        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) -> bool {
            if (!plan_->matches[aid]) return true;
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return true;
            auto exc = excluded_.Get(index, a, aid, row);
            if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return true;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return true;
            }
            auto opt = optional_.Get(index, a, aid, row);
            return EmitSerial(index, req, opt, visit, skipped, taken);
        };

        if (const auto* driver = required_.Smallest()) {
            const auto& entities = driver->Entities();
            for (std::size_t i = 0; i < entities.size(); ++i) {
                const auto index = entities[i];
                if (!row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index))) return;
            }
        } else {
            for (std::size_t aid : plan_->matched_aids) {
                auto& a = *world_->Archetypes()[aid];
                const std::size_t rows = a.RowCount();
                for (std::size_t row = 0; row < rows; ++row) {
                    if (!row_visit(a.entities[row], aid, row)) return;
                }
            }
        }
    }

    template<typename F>
    void ForEachArchetypeRangeParallel(ThreadPool& pool, F&& process) const {
        struct Range { std::size_t end, aid; };
        std::vector<Range> ranges;
        std::size_t first = 0, total = 0;
        const bool single = pool.ThreadCount() <= 1;
        for (std::size_t aid : plan_->matched_aids) {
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
        detail::ParallelFor(pool, total, [&](std::size_t begin, std::size_t end) {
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

    template<typename Visitor>
    void ExecuteParallel(ThreadPool& pool, Visitor&& visit) const {
        typename WorldT::VisitGuard guard(*world_);
        Prepare();
        auto run = [&](std::size_t count, auto&& body) {
            detail::ParallelFor(pool, count, [&](std::size_t begin, std::size_t end) {
                for (auto i = begin; i < end; ++i) body(i);
            });
        };
        if (!has_sparse_) {
            ForEachArchetypeRangeParallel(pool, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (auto row = begin; row < end; ++row) {
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    EmitParallel(a.entities[row], req, opt, visit);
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
                    auto exc = excluded_.template SparseAt<T>(index, row);
                    if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return;
                    if constexpr (kHasAnyGroups) {
                        if (!any_groups_.MatchesAllSparse(index)) return;
                    }
                    auto opt = optional_.template SparseAt<T>(index, row);
                    EmitParallel(index, req, opt, visit);
                });
            });
            return;
        }
        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) {
            if (!plan_->matches[aid]) return;
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
            auto exc = excluded_.Get(index, a, aid, row);
            if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return;
            if constexpr (kHasAnyGroups) {
                if (any_has_sparse_ && !any_groups_.Matches(index, aid)) return;
            }
            auto opt = optional_.Get(index, a, aid, row);
            EmitParallel(index, req, opt, visit);
        };
        if (const auto* driver = required_.Smallest()) {
            const auto& entities = driver->Entities();
            run(entities.size(), [&](std::size_t i) {
                const auto index = entities[i];
                row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index));
            });
        } else {
            ForEachArchetypeRangeParallel(pool, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                for (auto row = begin; row < end; ++row) row_visit(a.entities[row], aid, row);
            });
        }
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
            ListHasSparseId<ExcludedList>() || any_sparse) {
            throw EkitException(
                "ekit: ForEachBatch requires every queried component (required, optional, "
                "excluded and WithAny) to be dense (archetype SoA). Access sparse components inside "
                "the callback via world.TryGet/Get instead, or use ForEach for sparse filters.");
        }
    }

    Query(WorldT& world, PredicateT pred, std::size_t skip = 0, std::size_t take = detail::kNpos)
        : world_(&world), predicate_(std::move(pred)), skip_(skip), take_(take) {}

    template<typename, typename, typename, typename, typename, typename>
    friend class Query;

    // Shared plan cache snapshot; keeps the objects pointed to by the
    // bindings and by plan_ alive as long as this query uses them.
    mutable std::shared_ptr<const typename WorldT::QueryCache> cache_;
    mutable bool has_sparse_ = false;
    mutable bool all_sparse_ = false;
    mutable bool any_has_sparse_ = false;
    mutable detail::BoundComponents<RequiredList> required_;
    mutable detail::BoundComponents<OptionalList> optional_;
    mutable detail::BoundComponents<ExcludedList> excluded_;
    mutable detail::BoundAnyGroups<AnyGroupsList> any_groups_;
    mutable const typename WorldT::QueryCache::Plan* plan_ = nullptr;

    WorldT* world_;
    mutable PredicateT predicate_;
    std::size_t skip_ = 0;
    std::size_t take_ = detail::kNpos;
};

} // namespace ekit
