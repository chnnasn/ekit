#pragma once
// ekit - query.hpp
//
// Fluent, LINQ/Unity-DOTS style queries:
//
//   world.Query<Position, Velocity>()
//        .Where([](Position& p, Velocity& v) { return v.x > 0.f; })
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
//   Optional<Ts...>() - entities may or may not have these; passed as pointers.
//   Where(predicate)  - runtime filter over the full component set.
//
// The whole chain is composed at compile time (no type erasure). ForEachBatch
// requires every queried component to be dense (aligned SoA); sparse components
// should be accessed inside the callback via world.TryGet/Get.

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <tuple>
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
         typename OptionalList, typename ExcludedList>
class Query {
    static_assert(detail::IsTypeList<RequiredList>::value, "ekit: internal error: RequiredList must be a TypeList.");
    static_assert(detail::IsTypeList<OptionalList>::value, "ekit: internal error: OptionalList must be a TypeList.");
    static_assert(detail::IsTypeList<ExcludedList>::value, "ekit: internal error: ExcludedList must be a TypeList.");
    static_assert(detail::AllComponents<RequiredList>::value && detail::AllComponents<OptionalList>::value &&
                      detail::AllComponents<ExcludedList>::value,
                  "ekit: every type used in a Query must be declared as a component. "
                  "Add 'EKIT_COMPONENT(T)' after declaring T (or specialize ekit::IsComponent<T>).");
    static_assert(!detail::IsEmptyList<RequiredList>::value,
                  "ekit: Query requires at least one component type. "
                  "Use world.Query<Position, Velocity>() or add With<T>() to a non-empty query.");

    template<typename T>
    using Access = std::conditional_t<std::is_const_v<WorldT>, const T, T>;

public:
    explicit Query(WorldT& world)
        : world_(&world) {}

    template<typename F>
    auto Where(F&& pred) const & requires std::is_copy_constructible_v<PredicateT> {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList>(
            *world_, Next{predicate_, std::forward<F>(pred)});
    }

    template<typename F>
    auto Where(F&& pred) && {
        using Next = detail::AndPredicate<PredicateT, std::decay_t<F>>;
        return Query<WorldT, Next, RequiredList, OptionalList, ExcludedList>(
            *world_, Next{std::move(predicate_), std::forward<F>(pred)});
    }

    template<typename... Ts>
    auto With() const -> Query<WorldT, PredicateT, detail::TypeListCat_t<RequiredList, TypeList<Access<Ts>...>>,
                               OptionalList, ExcludedList> {
        using NewRequired = detail::TypeListCat_t<RequiredList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, NewRequired, OptionalList, ExcludedList>(*world_, predicate_);
    }

    template<typename... Ts>
    auto Without() const -> Query<WorldT, PredicateT, RequiredList, OptionalList,
                                  detail::TypeListCat_t<ExcludedList, TypeList<Access<Ts>...>>> {
        using NewExcluded = detail::TypeListCat_t<ExcludedList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, OptionalList, NewExcluded>(*world_, predicate_);
    }

    template<typename... Ts>
    auto Optional() const -> Query<WorldT, PredicateT, RequiredList,
                                   detail::TypeListCat_t<OptionalList, TypeList<Access<Ts>...>>, ExcludedList> {
        using NewOptional = detail::TypeListCat_t<OptionalList, TypeList<Access<Ts>...>>;
        return Query<WorldT, PredicateT, RequiredList, NewOptional, ExcludedList>(*world_, predicate_);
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
        for (std::size_t aid = 0; aid < matches_->size(); ++aid)
            if ((*matches_)[aid]) count += world_->Archetypes()[aid]->RowCount();
        return count;
    }

    template<typename Visitor>
    void Visit(Visitor&& visit) const {
        Execute(nullptr, [&](Entity e, const auto&, const auto&) {
            const auto index = e.GetIndex();
            Access<Archetype>& a = *world_->Archetypes()[world_->EntityArchetype(index)];
            visit(e, a, world_->EntityRow(index));
        });
    }

    template<bool, typename Visitor>
    void Visit(Visitor&& visit) const { Visit(std::forward<Visitor>(visit)); }

    template<typename F>
    void ForEach(F&& func) const {
        Execute(nullptr, [&](Entity e, const auto& req, const auto& opt) {
            detail::InvokeBound(func, e, req, opt);
        });
    }

    template<typename F>
    void Each(F&& func) const { ForEach(std::forward<F>(func)); }

    template<typename F>
    void ForEachParallel(ThreadPool& pool, F&& func) const {
        Execute(&pool, [&](Entity e, const auto& req, const auto& opt) {
            detail::InvokeBound(func, e, req, opt);
        });
    }

    // Dense-only SoA batch iteration. Throws when a queried component is sparse.
    // Where(...) predicates are NOT evaluated by batch iteration (a per-entity
    // filter would defeat the whole SoA batch point), so chaining Where with
    // ForEachBatch is a compile error instead of a silently dropped filter.
    template<typename F>
    void ForEachBatch(F&& func, std::size_t batch_size = (std::numeric_limits<std::size_t>::max)()) const {
        static_assert(std::is_same_v<PredicateT, detail::EmptyPredicate>,
                      "ekit: ForEachBatch does not evaluate Where(...) predicates and would "
                      "silently drop them. Filter inside the batch callback, or use ForEach / "
                      "ForEachParallel for per-entity filtering.");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();

        for (std::size_t aid = 0; aid < matches_->size(); ++aid) {
            if (!(*matches_)[aid]) continue;
            Archetype& a = *world_->Archetypes()[aid];
            const std::size_t n = a.RowCount();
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
        static_assert(std::is_same_v<PredicateT, detail::EmptyPredicate>,
                      "ekit: ForEachBatchParallel does not evaluate Where(...) predicates and "
                      "would silently drop them. Filter inside the batch callback, or use "
                      "ForEachParallel for per-entity filtering.");
        detail::CheckBatchSize(batch_size);
        typename WorldT::VisitGuard guard(*world_);
        RequireAllDense();
        Prepare();

        for (std::size_t aid = 0; aid < matches_->size(); ++aid) {
            if (!(*matches_)[aid]) continue;
            Archetype& a = *world_->Archetypes()[aid];
            const std::size_t n = a.RowCount();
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

    std::size_t Count() const {
        std::size_t count = 0;
        Execute(nullptr, [&](Entity, const auto&, const auto&) { ++count; });
        return count;
    }

    // Collect handles, never references. Structural edits are safe after the
    // traversal returns. Check IsAlive if an earlier edit can destroy a match.
    std::vector<Entity> ToEntities() const {
        std::vector<Entity> result;
        if constexpr (std::is_same_v<PredicateT, detail::EmptyPredicate>) {
            result.reserve(CandidateCount());
        }
        Execute(nullptr, [&](Entity e, const auto&, const auto&) { result.push_back(e); });
        return result;
    }

private:
    // Binds this query against the World's shared plan cache. When the cache
    // is already warm for the current storage version (the common case for
    // temporaries like `world.Query<A, B>().ForEach(...)`), this performs no
    // heap allocation and no archetype scan: ids are resolved into stack
    // arrays, and bindings / matches point straight into the shared cache.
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
        has_sparse_ = has_sparse;
        all_sparse_ = all_sparse;

        required_.Bind(world_, *cache);
        optional_.Bind(world_, *cache);
        excluded_.Bind(world_, *cache);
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
        matches_ = &cache->Matches(
            std::span<const ComponentTypeId>(dense_req.data(), req_dense),
            std::span<const ComponentTypeId>(dense_exc.data(), exc_dense),
            world_->Archetypes());
        cache_ = std::move(cache);
    }

    template<typename Required, typename Optional, typename Visitor>
    void Emit(EntityId index, const Required& req, const Optional& opt, Visitor& visit) const {
        const auto e = world_->GetEntity(index);
        if constexpr (!std::is_same_v<PredicateT, detail::EmptyPredicate>) {
            if (!detail::InvokeBound(predicate_, e, req, opt)) return;
        }
        visit(e, req, opt);
    }

    template<typename F>
    void ForEachArchetypeRange(ThreadPool* pool, F&& process) const {
        // One logical range across all archetypes lets small tables share a
        // parallel job. The common single-table path allocates no range table.
        struct Range { std::size_t end, aid; };
        std::vector<Range> ranges;
        std::size_t first = 0, total = 0;
        for (std::size_t aid = 0; aid < matches_->size(); ++aid) {
            if (!(*matches_)[aid]) continue;
            const auto rows = world_->Archetypes()[aid]->RowCount();
            if (!rows) continue;
            if (!pool || pool->ThreadCount() <= 1) {
                process(aid, 0, rows);
                continue;
            }
            if (total == 0) first = aid;
            else if (ranges.empty()) ranges.push_back({total, first});
            total += rows;
            if (!ranges.empty()) ranges.push_back({total, aid});
        }
        if (total == 0) return;
        detail::ParallelFor(*pool, total, [&](std::size_t begin, std::size_t end) {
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
    void Execute(ThreadPool* pool, Visitor&& visit) const {
        typename WorldT::VisitGuard guard(*world_);
        Prepare();
        auto run = [&](std::size_t count, auto&& body) {
            if (pool) {
                detail::ParallelFor(*pool, count, [&](std::size_t begin, std::size_t end) {
                    for (auto i = begin; i < end; ++i) body(i);
                });
            } else {
                for (std::size_t i = 0; i < count; ++i) body(i);
            }
        };
        if (!has_sparse_) {
            // Dense membership is already known from the archetype signature.
            ForEachArchetypeRange(pool, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                const auto req_bases = required_.DenseColumns(a, aid);
                const auto opt_bases = optional_.DenseColumns(a, aid);
                for (auto row = begin; row < end; ++row) {
                    auto req = required_.template DenseAt<false>(req_bases, row);
                    auto opt = optional_.template DenseAt<true>(opt_bases, row);
                    Emit(a.entities[row], req, opt, visit);
                }
            });
            return;
        }
        if (all_sparse_) {
            // Dispatch once by driver type: its own component needs no sparse lookup.
            required_.DispatchSmallest([&](auto& driver) {
                using T = typename std::remove_cvref_t<decltype(driver)>::ValueType;
                const auto& entities = driver.Entities();
                run(entities.size(), [&](std::size_t row) {
                    const auto index = entities[row];
                    auto req = required_.template SparseAt<T>(index, row);
                    if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
                    auto exc = excluded_.template SparseAt<T>(index, row);
                    if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return;
                    auto opt = optional_.template SparseAt<T>(index, row);
                    Emit(index, req, opt, visit);
                });
            });
            return;
        }
        auto row_visit = [&](EntityId index, std::size_t aid, std::size_t row) {
            if (!(*matches_)[aid]) return;
            auto& a = *world_->Archetypes()[aid];
            auto req = required_.Get(index, a, aid, row);
            if (!std::apply([](auto*... p) { return ((p != nullptr) && ...); }, req)) return;
            auto exc = excluded_.Get(index, a, aid, row);
            if (std::apply([](auto*... p) { return ((p != nullptr) || ...); }, exc)) return;
            auto opt = optional_.Get(index, a, aid, row);
            Emit(index, req, opt, visit);
        };
        if (const auto* driver = required_.Smallest()) {
            const auto& entities = driver->Entities();
            run(entities.size(), [&](std::size_t i) {
                const auto index = entities[i];
                row_visit(index, world_->EntityArchetype(index), world_->EntityRow(index));
            });
        } else {
            ForEachArchetypeRange(pool, [&](std::size_t aid, std::size_t begin, std::size_t end) {
                auto& a = *world_->Archetypes()[aid];
                for (auto row = begin; row < end; ++row) row_visit(a.entities[row], aid, row);
            });
        }
    }

    // Shared plan cache snapshot; keeps the objects pointed to by the
    // bindings and by matches_ alive as long as this query uses them.
    mutable std::shared_ptr<const typename WorldT::QueryCache> cache_;
    mutable bool has_sparse_ = false;
    mutable bool all_sparse_ = false;
    mutable detail::BoundComponents<RequiredList> required_;
    mutable detail::BoundComponents<OptionalList> optional_;
    mutable detail::BoundComponents<ExcludedList> excluded_;
    mutable const std::vector<bool>* matches_ = nullptr;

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
        if (ListHasSparseId<RequiredList>() || ListHasSparseId<OptionalList>() ||
            ListHasSparseId<ExcludedList>()) {
            throw EkitException(
                "ekit: ForEachBatch requires every queried component (required, optional "
                "and excluded) to be dense (archetype SoA). Access sparse components inside "
                "the callback via world.TryGet/Get instead, or use ForEach for sparse filters.");
        }
    }

    Query(WorldT& world, PredicateT pred)
        : world_(&world), predicate_(std::move(pred)) {}

    template<typename, typename, typename, typename, typename>
    friend class Query;

    WorldT* world_;
    mutable PredicateT predicate_;
};

} // namespace ekit
