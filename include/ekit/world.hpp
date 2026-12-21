#pragma once
// ekit - world.hpp
//
// World - the central ECS container.
//
//   ekit::World world;
//   world.RegisterComponent<Position>();       // dense  (archetype, SoA)
//   world.RegisterSparseComponent<Velocity>(); // sparse (random access / churn)
//
//   Entity e = world.Create("player");
//   world.Add<Position>(e, 0.f, 0.f);
//   world.Add<Velocity>(e, 1.f, 0.f);
//
//   world.Query<Position, Velocity>()
//        .ForEach([](Entity e, Position& p, Velocity& v) { ... });
//
// Dense components live in archetypes (SoA columns -> fast iteration / batch /
// SIMD); sparse components live in per-type sparse sets (fast random access and
// cheap add/remove). Queries transparently mix the two.
//
// Events:
//   world.Subscribe<CollisionEvent>(handler);   // returns EventSubscription
//   world.Emit<CollisionEvent>(a, b);

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "query.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ekit {

// Storage backend for a component type.
enum class StorageKind { Dense, Sparse, Unregistered };

class World;

// ---------------------------------------------------------------------------
// Event subscriptions
// ---------------------------------------------------------------------------

namespace detail {

struct HandlerSlot {
    std::function<void(const void*)> fn;
    std::uint32_t generation = 0; // bumped every time the slot is reused
    bool alive = false;
};

// The event bus is owned by the World through a shared_ptr and referenced
// weakly by every EventSubscription, which removes the dangling-World hazard.
// Unsubscribed slots are recycled through a per-event free list (generation
// bumped on reuse) so long-lived worlds with heavy subscribe/unsubscribe churn
// do not grow their slot containers monotonically.
class EventBus {
public:
    struct Sink {
        std::deque<HandlerSlot> slots;
        std::vector<std::size_t> free;
        std::size_t active = 0;
        bool is_destroy = false;
        std::size_t id = 0;
    };

    bool HasDestroyListeners() const { return destroy_listeners_ != 0; }

    Sink& GetSink(std::size_t event_id) {
        auto& sink = sinks_[event_id];
        sink.id = event_id;
        return sink;
    }

    std::pair<std::size_t, std::uint32_t> Subscribe(std::size_t event_id,
                                                    std::function<void(const void*)> fn) {
        auto& sink = GetSink(event_id);
        auto& slots = sink.slots;
        auto& free = sink.free;
        std::size_t index = slots.size();
        // Do not reuse free slots while an Emit is active: reusing a slot at
        // index < count could overwrite a handler or fire the newly subscribed
        // handler during the already-running Emit.
        if (emit_depth_ == 0 && !free.empty()) {
            index = free.back();
            free.pop_back();
            HandlerSlot& slot = slots[index];
            slot.fn = std::move(fn);
            slot.alive = true;
            slot.generation += 1;
        } else {
            slots.push_back(HandlerSlot{std::move(fn), 0, true});
        }
        ++sink.active;
        if (sink.is_destroy) ++destroy_listeners_;
        return {index, slots[index].generation};
    }

    void Unsubscribe(std::size_t event_id, std::size_t index, std::uint32_t generation) {
        auto it = sinks_.find(event_id);
        if (it == sinks_.end()) {
            return;
        }
        auto& sink = it->second;
        auto& slots = sink.slots;
        if (index >= slots.size()) {
            return;
        }
        HandlerSlot& slot = slots[index];
        if (slot.alive && slot.generation == generation) {
            slot.alive = false;
            --sink.active;
            if (sink.is_destroy) --destroy_listeners_;
            if (emit_depth_ == 0) {
                // Destroy the callable outside the slot before recycling it.
                auto fn = std::move(slot.fn);
                fn = nullptr;
                sink.free.push_back(index);
            } else {
                // Defer callable destruction and slot recycling until the
                // outermost Emit exits, since this handler may be running.
                pending_free_.emplace_back(event_id, index);
            }
        }
    }

    bool IsSubscribed(std::size_t event_id, std::size_t index, std::uint32_t generation) const {
        auto it = sinks_.find(event_id);
        if (it == sinks_.end()) {
            return false;
        }
        const auto& slots = it->second.slots;
        return index < slots.size() && slots[index].alive &&
               slots[index].generation == generation;
    }

    void Emit(std::size_t event_id, const void* data) {
        auto it = sinks_.find(event_id);
        if (it != sinks_.end() && it->second.active) Emit(it->second, data);
    }

    void Emit(Sink& sink, const void* data) {
        struct EmitGuard {
            EventBus* bus;
            ~EmitGuard() {
                if (--bus->emit_depth_ == 0) {
                    bus->FlushPendingFree();
                }
            }
        };
        ++emit_depth_;
        EmitGuard guard{this};

        // Keep a reference to the deque (unordered_map references survive
        // rehash) and iterate by index up to the initial snapshot count so a
        // callback calling Subscribe cannot invalidate iterators or trigger
        // newly added handlers within the same Emit.
        auto& slots = sink.slots;
        const std::size_t count = slots.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (slots[i].alive) {
                slots[i].fn(data);
            }
        }
    }

private:
    void FlushPendingFree() {
        while (!pending_free_.empty()) {
            auto batch = std::move(pending_free_);
            pending_free_.clear();
            for (const auto& [event_id, index] : batch) {
                auto it = sinks_.find(event_id);
                if (it == sinks_.end() || index >= it->second.slots.size()) {
                    continue;
                }
                auto& sink = it->second;
                auto fn = std::move(sink.slots[index].fn);
                fn = nullptr;
                sink.free.push_back(index);
            }
        }
    }

    std::unordered_map<std::size_t, Sink> sinks_;
    std::size_t destroy_listeners_ = 0;
    std::vector<std::pair<std::size_t, std::size_t>> pending_free_;
    // Parallel updates may publish to a fixed set of handlers. Connecting and
    // disconnecting still require exclusive access to the World.
    std::atomic<std::size_t> emit_depth_{0};
};

template<typename T, typename = void>
struct IsSystemLike : std::false_type {};
template<typename T>
struct IsSystemLike<T, std::void_t<decltype(std::declval<T&>().Execute(std::declval<World&>()))>>
    : std::true_type {};
} // namespace detail

// A subscription handle. It keeps the World's event bus alive via a weak
// reference, so Unsubscribe() after the World has been destroyed is a safe
// no-op instead of a use-after-free.
class EventSubscription {
public:
    EventSubscription() = default;

    // Cancels the subscription. Safe to call multiple times and safe to call
    // after the World was destroyed (becomes a no-op).
    void Unsubscribe();

    // True while the handler is still subscribed and the World is alive.
    bool IsValid() const {
        if (index_ == detail::kNpos) {
            return false;
        }
        if (auto bus = bus_.lock()) {
            return bus->IsSubscribed(event_id_, index_, generation_);
        }
        return false;
    }

private:
    friend class World;
    EventSubscription(std::weak_ptr<detail::EventBus> bus, std::size_t event_id,
                      std::size_t index, std::uint32_t generation)
        : bus_(std::move(bus)), event_id_(event_id), index_(index), generation_(generation) {}
    std::weak_ptr<detail::EventBus> bus_;
    std::size_t event_id_ = 0;
    std::size_t index_ = detail::kNpos;
    std::uint32_t generation_ = 0;
};


// ---------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------

class World {
    template<typename, typename, typename, typename, typename>
    friend class Query;

    // One guard per traversal, including its parallel work and nested queries.
    // Structural writes still require external synchronization between threads.
    class VisitGuard {
    public:
        explicit VisitGuard(const World& world) : count_(world.active_visits_) {
            count_.fetch_add(1, std::memory_order_relaxed);
        }
        ~VisitGuard() { count_.fetch_sub(1, std::memory_order_relaxed); }
        VisitGuard(const VisitGuard&) = delete;
        VisitGuard& operator=(const VisitGuard&) = delete;
    private:
        std::atomic<std::size_t>& count_;
    };

    void RequireStructuralAccess() const {
        if (active_visits_.load(std::memory_order_relaxed) != 0) {
            throw EkitException("ekit: defer structural changes until iteration, Patch and "
                                "component lifecycle callbacks have finished.");
        }
    }

    // The bus never erases sinks. Cache their stable addresses for direct
    // dispatch and skip the extra destroy pass after the last disconnect.
    struct Signals {
        std::vector<detail::EventBus::Sink*> sinks;
        bool Has(ComponentTypeId id) const {
            return id < sinks.size() && sinks[id] && sinks[id]->active;
        }
    };

public:
    World() = default;
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    World(World&&) = delete;
    World& operator=(World&&) = delete;

    // =====================================================================
    // Component registration (explicit, mandatory)
    // =====================================================================

    template<typename T>
    ComponentTypeId RegisterComponent() {
        static_assert(!StableSparse<T>::value,
                      "ekit: stable sparse components require RegisterSparseComponent<T>().");
        static_assert(std::is_trivially_copyable_v<T>,
                      "ekit: dense components must be trivially copyable; use RegisterSparseComponent<T>().");
        return RegisterComponentImpl<T, StorageKind::Dense>();
    }

    // Registers T in a per-type sparse set instead of the archetype storage.
    template<typename T>
    ComponentTypeId RegisterSparseComponent() {
        if constexpr (StableSparse<T>::value || std::is_move_assignable_v<T>) {
            return RegisterComponentImpl<T, StorageKind::Sparse>();
        } else {
            static_assert(std::is_move_assignable_v<T>,
                          "ekit: use EKIT_STABLE_SPARSE_COMPONENT(T) for non-move-assignable components.");
        }
    }

    template<typename... Ts>
    void RegisterComponents() {
        (RegisterComponent<Ts>(), ...);
    }

    template<typename... Ts>
    void RegisterSparseComponents() {
        (RegisterSparseComponent<Ts>(), ...);
    }

    template<typename T>
    ComponentTypeId GetComponentTypeId() const {
        static_assert(IsComponent<std::remove_const_t<T>>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const auto id = ComponentTypeIdOf<T>();
        if (id >= component_kinds_.size() || component_kinds_[id] == StorageKind::Unregistered) {
            ThrowUnregistered(ComponentNameOf<T>());
        }
        return id;
    }

    template<typename T>
    bool IsComponentRegistered() const {
        const auto id = ComponentTypeIdOf<T>();
        return id < component_kinds_.size() && component_kinds_[id] != StorageKind::Unregistered;
    }

    // Whether T is stored in a sparse set (true) or an archetype (false).
    template<typename T>
    bool IsSparseComponent() const {
        const auto id = ComponentTypeIdOf<T>();
        return id != kInvalidComponentTypeId && static_cast<std::size_t>(id) < component_kinds_.size() &&
               component_kinds_[id] == StorageKind::Sparse;
    }

    std::size_t GetRegisteredComponentCount() const {
        return storage_count_;
    }

    const ComponentInfo& GetComponentInfo(ComponentTypeId id) const {
        return component_infos_[id];
    }

    // =====================================================================
    // Entity creation / destruction
    // =====================================================================

    Entity Create() {
        RequireStructuralAccess();
        const auto aid = EmptyArchetypeId();
        auto& empty = *archetypes_[aid];
        const auto row = empty.RowCount();
        if (!free_list_.empty()) {
            const EntityId index = free_list_.back();
            const Entity entity(index, entities_[index].GetGeneration());
            empty.PushRow(index);
            free_list_.pop_back();
            entities_[index] = entity;
            alive_[index] = 1;
            entity_archetype_[index] = aid;
            entity_row_[index] = row;
            ++alive_count_;
            return entity;
        }

        const std::size_t size = entities_.size();
        if (size > (std::numeric_limits<EntityId>::max)() || size == entities_.max_size()) {
            throw EkitException("ekit: entity slots exhausted.");
        }
        const Entity entity(static_cast<EntityId>(size), 1);
        const auto mask_size = SparseMaskSize(size + 1, sparse_words_);
        try {
            entities_.push_back(entity);
            alive_.push_back(1);
            entity_archetype_.push_back(aid);
            entity_row_.push_back(row);
            entity_sparse_mask_.resize(mask_size);
            empty.PushRow(entity.GetIndex());
        } catch (...) {
            entities_.resize(size);
            alive_.resize(size);
            entity_archetype_.resize(size);
            entity_row_.resize(size);
            entity_sparse_mask_.resize(mask_size - sparse_words_);
            throw;
        }
        ++alive_count_;
        return entity;
    }

    Entity Create(std::string_view name) {
        const bool reused = !free_list_.empty();
        const Entity e = Create();
        try {
            SetName(e, name);
        } catch (...) {
            archetypes_[empty_archetype_id_]->RemoveRow(entity_row_[e.GetIndex()]);
            if (reused) {
                entities_[e.GetIndex()] = Entity(0, e.GetGeneration());
                alive_[e.GetIndex()] = 0;
                free_list_.push_back(e.GetIndex()); // Create just popped this slot
            } else {
                entities_.pop_back();
                alive_.pop_back();
                entity_archetype_.pop_back();
                entity_row_.pop_back();
                entity_sparse_mask_.resize(entity_sparse_mask_.size() - sparse_words_);
            }
            --alive_count_;
            throw;
        }
        return e;
    }

    void Destroy(Entity e) {
        if (!IsAlive(e)) {
            return;
        }
        RequireStructuralAccess();
        const auto index = e.GetIndex();
        if (bus_->HasDestroyListeners()) NotifyDestroy(e);

        // A throwing sparse move must not leave an alive entity without a row.
        ForEachSparseId<true>(index, [&](ComponentTypeId id) {
            sparse_storages_[id]->TryRemove(index);
        });

        if (auto it = entity_to_name_.find(index); it != entity_to_name_.end()) {
            name_to_entity_.erase(it->second);
            entity_to_name_.erase(it);
        }

        EraseFromArchetype(entity_archetype_[index], entity_row_[index]);

        const auto generation = static_cast<EntityGeneration>(e.GetGeneration() + 1);
        // Keep the next generation for reuse, but clear the index in the stored
        // handle so no handle for this slot can compare equal while it is dead.
        entities_[index] = Entity(0, generation);
        alive_[index] = 0;
        --alive_count_;
        if (generation != 0) {
            free_list_.push_back(index);
        }
    }

    bool IsAlive(Entity e) const {
        return e.IsValid() && e.GetIndex() < entities_.size() &&
               entities_[e.GetIndex()] == e;
    }

    std::size_t GetAliveEntityCount() const {
        return alive_count_;
    }

    Entity GetEntity(EntityId index) const {
        return index < entities_.size() && alive_[index] != 0 ? entities_[index] : Entity::Null;
    }

    template<typename F>
    void ForEachEntity(F&& f) const {
        VisitGuard guard(*this);
        for (std::size_t i = 1; i < entities_.size(); ++i) {
            if (alive_[i] != 0) {
                f(entities_[i]);
            }
        }
    }

    // =====================================================================
    // Named entities
    // =====================================================================

    void SetName(Entity e, std::string_view name) {
        if (!IsAlive(e)) {
            throw EkitException("ekit: cannot name a dead entity.");
        }
        std::string key(name);
        auto [owner, new_name] = name_to_entity_.try_emplace(key, e);
        if (!new_name && owner->second == e) return;
        try {
            auto [entry, unnamed] = entity_to_name_.try_emplace(e.GetIndex());
            if (!unnamed) name_to_entity_.erase(entry->second);
            entry->second.swap(key);
        } catch (...) {
            if (new_name) name_to_entity_.erase(owner);
            throw;
        }
        if (!new_name) {
            entity_to_name_.erase(owner->second.GetIndex());
            owner->second = e;
        }
    }

    // Name of an entity, or "" when the entity is dead / was never named.
    // Stale handles to destroyed entities never alias a recycled slot's name:
    // both liveness and generation are checked.
    const std::string& GetName(Entity e) const {
        static const std::string kEmpty;
        if (!IsAlive(e)) {
            return kEmpty;
        }
        if (auto it = entity_to_name_.find(e.GetIndex()); it != entity_to_name_.end()) {
            return it->second;
        }
        return kEmpty;
    }

    Entity Find(std::string_view name) const {
        if (auto it = name_to_entity_.find(std::string(name)); it != name_to_entity_.end()) {
            return it->second;
        }
        return Entity::Null;
    }

    // =====================================================================
    // Component lifecycle. Connect accepts (World&, Entity) or (Entity).
    // Keep the EventSubscription to disconnect, just like Subscribe().
    // =====================================================================

    class ComponentSignal {
    public:
        template<typename F>
        EventSubscription Connect(F&& handler) const {
            return world_.ConnectSignal(signals_, id_, std::forward<F>(handler));
        }

    private:
        friend class World;
        ComponentSignal(World& world, Signals& signals, ComponentTypeId id)
            : world_(world), signals_(signals), id_(id) {}
        World& world_;
        Signals& signals_;
        ComponentTypeId id_;
    };

    template<typename T>
    ComponentSignal OnConstruct() {
        return {*this, construct_signals_, GetComponentTypeId<T>()};
    }

    template<typename T>
    ComponentSignal OnUpdate() {
        return {*this, update_signals_, GetComponentTypeId<T>()};
    }

    template<typename T>
    ComponentSignal OnDestroy() {
        return {*this, destroy_signals_, GetComponentTypeId<T>()};
    }

    template<typename T, typename F>
    EventSubscription OnConstruct(F&& handler) {
        return OnConstruct<T>().Connect(std::forward<F>(handler));
    }

    template<typename T, typename F>
    EventSubscription OnUpdate(F&& handler) {
        return OnUpdate<T>().Connect(std::forward<F>(handler));
    }

    template<typename T, typename F>
    EventSubscription OnDestroy(F&& handler) {
        return OnDestroy<T>().Connect(std::forward<F>(handler));
    }

    // =====================================================================
    // Component access
    // =====================================================================

    template<typename T, typename... Args>
    T& Add(Entity e, Args&&... args) {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        return Insert<T>(e, id, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    T& Emplace(Entity e, Args&&... args) {
        return Add<T>(e, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    T& Set(Entity e, Args&&... args) {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (component_kinds_[id] == StorageKind::Sparse) {
            auto& storage = SparseStorageAt<T>(id);
            if (T* existing = storage.TryGet(e.GetIndex())) {
                if constexpr (std::is_move_assignable_v<T>) {
                    *existing = T(std::forward<Args>(args)...);
                } else {
                    static_assert(std::is_move_assignable_v<T>,
                                  "ekit: Set and AddOrReplace need assignment. Use Add and Patch for immovable components.");
                }
                Notify(update_signals_, id, e);
                return *existing;
            }
            return Insert<T>(e, id, std::forward<Args>(args)...);
        }
        Archetype& a = *archetypes_[entity_archetype_[e.GetIndex()]];
        const std::size_t row = entity_row_[e.GetIndex()];
        const std::ptrdiff_t col = a.ColumnIndex(id);
        if (col >= 0) {
            T value{std::forward<Args>(args)...};
            a.Write<T>(static_cast<std::size_t>(col), row, value);
            Notify(update_signals_, id, e);
            return a.Column<T>(static_cast<std::size_t>(col))[row];
        }
        return Insert<T>(e, id, std::forward<Args>(args)...);
    }

    template<typename T, typename... Args>
    T& AddOrReplace(Entity e, Args&&... args) {
        return Set<T>(e, std::forward<Args>(args)...);
    }

    template<typename T>
    bool Has(Entity e) const {
        if (!IsAlive(e)) {
            return false;
        }
        return HasId(e.GetIndex(), GetComponentTypeId<T>());
    }

    template<typename... Ts>
    bool HasAll(Entity e) const {
        static_assert(sizeof...(Ts) > 0, "ekit: HasAll requires at least one component.");
        if (!IsAlive(e)) return false;
        const ComponentTypeId ids[] = {GetComponentTypeId<Ts>()...};
        for (auto id : ids) if (!HasId(e.GetIndex(), id)) return false;
        return true;
    }

    template<typename... Ts>
    bool HasAny(Entity e) const {
        static_assert(sizeof...(Ts) > 0, "ekit: HasAny requires at least one component.");
        if (!IsAlive(e)) return false;
        const ComponentTypeId ids[] = {GetComponentTypeId<Ts>()...};
        for (auto id : ids) if (HasId(e.GetIndex(), id)) return true;
        return false;
    }

    template<typename T>
    T& Get(Entity e) {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (component_kinds_[id] == StorageKind::Sparse) {
            return SparseStorageAt<T>(id).Get(e.GetIndex());
        }
        Archetype& a = *archetypes_[entity_archetype_[e.GetIndex()]];
        const std::ptrdiff_t col = a.ColumnIndex(id);
        if (col < 0) {
            throw EkitException("ekit: component is not present on this entity.");
        }
        return a.Column<T>(static_cast<std::size_t>(col))[entity_row_[e.GetIndex()]];
    }

    template<typename T>
    const T& Get(Entity e) const {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (component_kinds_[id] == StorageKind::Sparse) {
            return SparseStorageAt<T>(id).Get(e.GetIndex());
        }
        const Archetype& a = *archetypes_[entity_archetype_[e.GetIndex()]];
        const std::ptrdiff_t col = a.ColumnIndex(id);
        if (col < 0) {
            throw EkitException("ekit: component is not present on this entity.");
        }
        return a.Column<T>(static_cast<std::size_t>(col))[entity_row_[e.GetIndex()]];
    }

    template<typename T>
    T* TryGet(Entity e) {
        if (!IsAlive(e)) {
            return nullptr;
        }
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (component_kinds_[id] == StorageKind::Sparse) {
            return SparseStorageAt<T>(id).TryGet(e.GetIndex());
        }
        Archetype& a = *archetypes_[entity_archetype_[e.GetIndex()]];
        const std::ptrdiff_t col = a.ColumnIndex(id);
        if (col < 0) {
            return nullptr;
        }
        return &a.Column<T>(static_cast<std::size_t>(col))[entity_row_[e.GetIndex()]];
    }

    template<typename T>
    const T* TryGet(Entity e) const {
        if (!IsAlive(e)) {
            return nullptr;
        }
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (component_kinds_[id] == StorageKind::Sparse) {
            return SparseStorageAt<T>(id).TryGet(e.GetIndex());
        }
        const Archetype& a = *archetypes_[entity_archetype_[e.GetIndex()]];
        const std::ptrdiff_t col = a.ColumnIndex(id);
        if (col < 0) {
            return nullptr;
        }
        return &a.Column<T>(static_cast<std::size_t>(col))[entity_row_[e.GetIndex()]];
    }

    template<typename T>
    bool Remove(Entity e) {
        if (!IsAlive(e)) {
            return false;
        }
        const ComponentTypeId id = GetComponentTypeId<T>();
        RequireStructuralAccess();
        if (component_kinds_[id] == StorageKind::Sparse) {
            if (destroy_signals_.Has(id) && HasId(e.GetIndex(), id)) {
                Notify(destroy_signals_, id, e);
            }
            if (SparseStorageAt<T>(id).TryRemove(e.GetIndex())) {
                ClearSparseBit(e.GetIndex(), id);
                return true;
            }
            return false;
        }
        return RemoveDense(e, id);
    }

    template<typename T, typename F>
    void Patch(Entity e, F&& fn) {
        static_assert(std::is_invocable_v<F&, T&>,
                      "ekit: Patch requires a callable accepting (T&).");
        T& component = Get<T>(e);
        {
            VisitGuard guard(*this);
            std::invoke(fn, component);
        }
        Notify(update_signals_, ComponentTypeIdOf<T>(), e);
    }

    template<typename T>
    void ClearComponent() {
        if (!IsComponentRegistered<T>()) {
            return;
        }
        const ComponentTypeId id = GetComponentTypeId<T>();
        RequireStructuralAccess();
        if (component_kinds_[id] == StorageKind::Sparse) {
            if (destroy_signals_.Has(id)) {
                for (auto index : sparse_storages_[id]->Entities()) {
                    Notify(destroy_signals_, id, entities_[index]);
                }
            }
            SparseStorageAt<T>(id).Clear();
            // Clear the membership bit of every entity for this component.
            if (sparse_words_ != 0) {
                const std::size_t w = static_cast<std::size_t>(id) / 64;
                const std::uint64_t bit = std::uint64_t{1} << (id % 64);
                for (std::size_t i = 0; i < entities_.size(); ++i) {
                    entity_sparse_mask_[i * sparse_words_ + w] &= ~bit;
                }
            }
            return;
        }
        std::vector<EntityId> affected;
        for (std::size_t aid = 0; aid < archetypes_.size(); ++aid) {
            if (archetypes_[aid]->ColumnIndex(id) < 0) {
                continue;
            }
            for (EntityId idx : archetypes_[aid]->entities) {
                affected.push_back(idx);
            }
        }
        for (EntityId idx : affected) {
            RemoveDense(Entity(idx, entities_[idx].GetGeneration()), id);
        }
    }

    void ClearAll() {
        RequireStructuralAccess();
        free_list_.reserve(entities_.size() - 1);
        if (bus_->HasDestroyListeners()) {
            ForEachEntity([&](Entity e) { NotifyDestroy(e); });
        }
        for (auto& a : archetypes_) {
            a->Clear();
        }
        for (auto& s : sparse_storages_) {
            if (s) {
                s->Clear();
            }
        }
        free_list_.clear();
        for (std::size_t i = entities_.size() - 1; i > 0; --i) {
            auto generation = entities_[i].GetGeneration();
            if (alive_[i]) {
                generation = static_cast<EntityGeneration>(generation + 1);
                entities_[i] = Entity(0, generation);
                alive_[i] = 0;
            }
            if (generation != 0) {
                free_list_.push_back(static_cast<EntityId>(i));
            }
        }
        alive_count_ = 0;
        name_to_entity_.clear();
        entity_to_name_.clear();
        std::fill(entity_sparse_mask_.begin(), entity_sparse_mask_.end(), 0);
    }

    // =====================================================================
    // Queries
    // =====================================================================

    template<typename... Ts>
    auto Query() -> ekit::Query<World, detail::EmptyPredicate, TypeList<Ts...>,
                                TypeList<>, TypeList<>> {
        return ekit::Query<World, detail::EmptyPredicate, TypeList<Ts...>, TypeList<>,
                           TypeList<>>(*this);
    }

    template<typename... Ts>
    auto Query() const {
        return ekit::Query<const World, detail::EmptyPredicate, TypeList<const Ts...>,
                           TypeList<>, TypeList<>>(*this);
    }

    // =====================================================================
    // C#-style shortcuts
    // ---------------------------------------------------------------------
    // The fluent Query remains available for the full LINQ experience:
    //   world.Query<Position, Velocity>().With<Tag>().ForEach(...)
    // The shortcuts below cover the 90% case with a single call:
    //   world.ForEach<Position, Velocity>(...)
    //   world.Count<Position, Velocity>()
    // =====================================================================

    // Iterates every entity that has all of Ts..., passing component references
    // (optional Entity handle first). Equivalent to Query<Ts...>().ForEach(fn).
    template<typename... Ts, typename F>
    void ForEach(F&& func) {
        Query<Ts...>().ForEach(std::forward<F>(func));
    }

    template<typename... Ts, typename F>
    void ForEach(F&& func) const {
        Query<Ts...>().ForEach(std::forward<F>(func));
    }

    // Parallel scalar iteration (chunked across the pool).
    template<typename... Ts, typename F>
    void ForEachParallel(ThreadPool& pool, F&& func) {
        Query<Ts...>().ForEachParallel(pool, std::forward<F>(func));
    }

    // Dense-only SoA batch iteration. Ts... must all be dense components.
    template<typename... Ts, typename F>
    void ForEachBatch(F&& func,
                      std::size_t batch_size = (std::numeric_limits<std::size_t>::max)()) {
        Query<Ts...>().ForEachBatch(std::forward<F>(func), batch_size);
    }

    // Parallel dense-only SoA batch iteration.
    template<typename... Ts, typename F>
    void ForEachBatchParallel(ThreadPool& pool, F&& func, std::size_t batch_size = 256) {
        Query<Ts...>().ForEachBatchParallel(pool, std::forward<F>(func), batch_size);
    }

    // Number of entities that have all of Ts....
    template<typename... Ts>
    std::size_t Count() const {
        return Query<Ts...>().Count();
    }

    // =====================================================================
    // Events
    // =====================================================================

    template<typename T, typename F>
    EventSubscription Subscribe(F&& handler) {
        static_assert(std::is_invocable_v<F&, const T&>,
                      "ekit: event handlers must be callable with (const T&).");
        const std::size_t event_id = detail::TypeIdOf<T>();
        const auto [index, generation] = bus_->Subscribe(
            event_id,
            [h = std::forward<F>(handler)](const void* data) { h(*static_cast<const T*>(data)); });
        return EventSubscription(bus_, event_id, index, generation);
    }

    template<typename T, typename... Args>
    void Emit(Args&&... args) {
        T event(std::forward<Args>(args)...);
        EmitInternal(event);
    }

    template<typename T>
    void Emit(const T& event) {
        EmitInternal(event);
    }

    // =====================================================================
    // Systems
    // =====================================================================

    template<typename T>
    void RunSystem(T&& system) {
        static_assert(detail::IsSystemLike<std::decay_t<T>>::value,
                      "ekit: RunSystem requires a system object with an Execute(World&) method.");
        system.Execute(*this);
    }

    // =====================================================================
    // Storage access (queries)
    // =====================================================================

    const std::vector<std::unique_ptr<Archetype>>& Archetypes() const {
        return archetypes_;
    }

    // Sparse storages indexed by ComponentTypeId (null for dense / unregistered).
    const std::vector<std::unique_ptr<IComponentStorage>>& SparseStorages() const {
        return sparse_storages_;
    }

    std::uint64_t WorldId() const noexcept { return world_id_; }
    std::size_t StorageVersion() const { return storage_version_; }
    std::size_t EntityArchetype(EntityId index) const { return entity_archetype_[index]; }
    std::size_t EntityRow(EntityId index) const { return entity_row_[index]; }

    void ReserveEntities(std::size_t capacity) {
        RequireStructuralAccess();
        if (capacity >= entities_.max_size() || capacity > (std::numeric_limits<EntityId>::max)()) {
            throw EkitException("ekit: entity capacity is too large.");
        }
        const auto mask_size = SparseMaskSize(capacity + 1, sparse_words_);
        entities_.reserve(capacity + 1);
        alive_.reserve(capacity + 1);
        entity_archetype_.reserve(capacity + 1);
        entity_row_.reserve(capacity + 1);
        if (sparse_words_ != 0) {
            entity_sparse_mask_.reserve(mask_size);
        }
        archetypes_[EmptyArchetypeId()]->Reserve(capacity);
    }

    template<typename T>
    void ReserveSparseComponent(std::size_t capacity) {
        RequireStructuralAccess();
        const auto id = GetComponentTypeId<T>();
        if (!IsSparseId(id)) {
            throw EkitException("ekit: ReserveSparseComponent requires sparse storage.");
        }
        GetSparseStorage<T>().Reserve(capacity, entities_.capacity());
    }

    // Reserve one exact dense signature, including intermediate signatures
    // when entities are built through successive Add calls.
    template<typename... Ts>
    void ReserveArchetype(std::size_t capacity) {
        RequireStructuralAccess();
        std::vector<ComponentTypeId> ids{GetComponentTypeId<Ts>()...};
        for (auto id : ids) {
            if (IsSparseId(id)) throw EkitException("ekit: ReserveArchetype requires dense components.");
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        archetypes_[GetOrCreateArchetype(ids)]->Reserve(capacity);
    }

    // Whether a given component id uses sparse storage.
    bool IsSparseId(ComponentTypeId id) const {
        return id < component_kinds_.size() && component_kinds_[id] == StorageKind::Sparse;
    }

    // =====================================================================
    // Shared query plan cache
    // ---------------------------------------------------------------------
    // Bindings and archetype matches computed by Query::Prepare are cached
    // here, keyed by the storage version, so that the common temporary-query
    // pattern `world.Query<A, B>().ForEach(...)` does not re-allocate and
    // re-scan every archetype on each call. The cache is shared between all
    // Query objects; parallel systems may prepare queries concurrently, so
    // lazy fills are guarded by a shared mutex.
    // =====================================================================

    struct QueryCache {
        std::size_t version = 0;

        // [component id][archetype id] -> column index, or -1 when absent.
        mutable std::vector<std::vector<std::int16_t>> columns;

        // One plan per distinct (dense required, dense excluded) signature:
        // matches[aid] == true when archetype `aid` satisfies the signature.
        struct Plan {
            std::vector<ComponentTypeId> dense_required;
            std::vector<ComponentTypeId> dense_excluded;
            std::vector<bool> matches;
        };
        // deque: element addresses stay stable while new plans are appended.
        mutable std::deque<Plan> plans;
        mutable std::shared_mutex mutex;

        const std::vector<std::int16_t>& ColumnIndices(
            ComponentTypeId id, const std::vector<std::unique_ptr<Archetype>>& archetypes) const {
            {
                std::shared_lock<std::shared_mutex> lock(mutex);
                if (id < columns.size() && columns[id].size() == archetypes.size()) {
                    return columns[id];
                }
            }
            std::unique_lock<std::shared_mutex> lock(mutex);
            if (id < columns.size() && columns[id].size() == archetypes.size()) {
                return columns[id];
            }
            std::vector<std::int16_t> row;
            row.reserve(archetypes.size());
            for (const auto& a : archetypes) {
                row.push_back(static_cast<std::int16_t>(a->ColumnIndex(id)));
            }
            columns[id] = std::move(row);
            return columns[id];
        }

        const std::vector<bool>& Matches(
            std::span<const ComponentTypeId> dense_required,
            std::span<const ComponentTypeId> dense_excluded,
            const std::vector<std::unique_ptr<Archetype>>& archetypes) const {
            {
                std::shared_lock<std::shared_mutex> lock(mutex);
                if (const std::vector<bool>* found = Find(dense_required, dense_excluded)) {
                    return *found;
                }
            }
            std::unique_lock<std::shared_mutex> lock(mutex);
            if (const std::vector<bool>* found = Find(dense_required, dense_excluded)) {
                return *found;
            }
            Plan plan;
            plan.dense_required.assign(dense_required.begin(), dense_required.end());
            plan.dense_excluded.assign(dense_excluded.begin(), dense_excluded.end());
            plan.matches.reserve(archetypes.size());
            for (const auto& a : archetypes) {
                plan.matches.push_back(detail::ArchetypeContainsAll(*a, dense_required) &&
                                       !detail::ArchetypeContainsAny(*a, dense_excluded));
            }
            plans.push_back(std::move(plan));
            return plans.back().matches;
        }

    private:
        const std::vector<bool>* Find(std::span<const ComponentTypeId> dense_required,
                                      std::span<const ComponentTypeId> dense_excluded) const {
            for (const Plan& plan : plans) {
                if (plan.dense_required.size() == dense_required.size() &&
                    plan.dense_excluded.size() == dense_excluded.size() &&
                    std::equal(plan.dense_required.begin(), plan.dense_required.end(),
                               dense_required.begin()) &&
                    std::equal(plan.dense_excluded.begin(), plan.dense_excluded.end(),
                               dense_excluded.begin())) {
                    return &plan.matches;
                }
            }
            return nullptr;
        }
    };

    // Returns the shared cache for the current storage version, rebuilding it
    // when archetypes / components changed. The returned pointer keeps the
    // cache alive; old Query objects simply hold the previous snapshot.
    std::shared_ptr<const QueryCache> AcquireQueryCache() const {
        std::lock_guard<std::mutex> lock(query_cache_mutex_);
        if (!query_cache_ || query_cache_->version != storage_version_) {
            auto fresh = std::make_shared<QueryCache>();
            fresh->version = storage_version_;
            fresh->columns.resize(component_infos_.size());
            query_cache_ = std::move(fresh);
        }
        return query_cache_;
    }

    // Typed access to a sparse component storage (used by queries).
    template<typename T>
    auto& GetSparseStorage() {
        const auto id = GetComponentTypeId<T>();
        if (!IsSparseId(id)) throw EkitException("ekit: GetSparseStorage requires a sparse component.");
        return SparseStorageAt<T>(id);
    }

    template<typename T>
    const auto& GetSparseStorage() const {
        const auto id = GetComponentTypeId<T>();
        if (!IsSparseId(id)) throw EkitException("ekit: GetSparseStorage requires a sparse component.");
        return SparseStorageAt<T>(id);
    }

private:
    template<typename F>
    EventSubscription ConnectSignal(Signals& signals, ComponentTypeId id, F&& handler) {
        using Handler = std::decay_t<F>;
        static_assert(std::is_copy_constructible_v<Handler>,
                      "ekit: lifecycle handlers must be copy constructible.");
        if (id >= signals.sinks.size()) signals.sinks.resize(static_cast<std::size_t>(id) + 1);
        if (!signals.sinks[id]) {
            auto& sink = bus_->GetSink(detail::NextTypeId().fetch_add(1));
            sink.is_destroy = &signals == &destroy_signals_;
            signals.sinks[id] = &sink;
        }
        const auto event_id = signals.sinks[id]->id;
        const auto [index, generation] = bus_->Subscribe(event_id,
            [this, fn = std::forward<F>(handler)](const void* data) mutable {
                const auto e = *static_cast<const Entity*>(data);
                if constexpr (std::is_invocable_v<Handler&, World&, Entity>) {
                    std::invoke(fn, *this, e);
                } else if constexpr (std::is_invocable_v<Handler&, Entity>) {
                    std::invoke(fn, e);
                } else {
                    static_assert(detail::AlwaysFalse<Handler>::value,
                                  "ekit: lifecycle handlers must accept (World&, Entity) or (Entity).");
                }
            });
        return EventSubscription(bus_, event_id, index, generation);
    }

    void Notify(const Signals& signals, ComponentTypeId id, Entity e) {
        if (!signals.Has(id)) return;
        VisitGuard guard(*this);
        bus_->Emit(*signals.sinks[id], &e);
    }

    template<bool Erase, typename F>
    void ForEachSparseId(EntityId index, F&& visit) {
        const auto base = static_cast<std::size_t>(index) * sparse_words_;
        for (std::size_t w = 0; w < sparse_words_; ++w) {
            auto bits = entity_sparse_mask_[base + w];
            while (bits != 0) {
                const auto id = static_cast<ComponentTypeId>(w * 64 + std::countr_zero(bits));
                visit(id);
                bits &= bits - 1;
                if constexpr (Erase) entity_sparse_mask_[base + w] = bits;
            }
        }
    }

    // Publish the complete pre-destruction state, including sibling components
    // and the name. No row has moved yet, even if a handler throws.
    void NotifyDestroy(Entity e) {
        const auto index = e.GetIndex();
        for (auto id : archetypes_[entity_archetype_[index]]->types) {
            Notify(destroy_signals_, id, e);
        }
        ForEachSparseId<false>(index, [&](ComponentTypeId id) { Notify(destroy_signals_, id, e); });
    }

    bool HasId(EntityId index, ComponentTypeId id) const {
        if (!IsSparseId(id)) return archetypes_[entity_archetype_[index]]->ColumnIndex(id) >= 0;
        const auto word = static_cast<std::size_t>(index) * sparse_words_ + id / 64;
        return (entity_sparse_mask_[word] & (std::uint64_t{1} << (id % 64))) != 0;
    }

    template<typename T, typename... Args>
    T& Insert(Entity e, ComponentTypeId id, Args&&... args) {
        RequireStructuralAccess();
        if (IsSparseId(id)) {
            T& result = SparseStorageAt<T>(id).Emplace(e.GetIndex(), std::forward<Args>(args)...);
            SetSparseBit(e.GetIndex(), id);
            Notify(construct_signals_, id, e);
            return result;
        }
        T& result = AddDense<T>(e, id, std::forward<Args>(args)...);
        Notify(construct_signals_, id, e);
        return result;
    }

    [[noreturn]] static void ThrowUnregistered(const char* name) {
        throw EkitException("ekit: component '" + std::string(name) +
                            "' is not registered in this World. Call world.RegisterComponent<" +
                            name + ">() first.");
    }

    // Internal only: callers have already validated the ID and storage kind.
    template<typename T>
    auto& SparseStorageAt(ComponentTypeId id) {
        using Storage = ComponentStorage<std::remove_const_t<T>>;
        using Qualified = std::conditional_t<std::is_const_v<T>, const Storage, Storage>;
        return *static_cast<Qualified*>(sparse_storages_[id].get());
    }

    template<typename T>
    const auto& SparseStorageAt(ComponentTypeId id) const {
        return *static_cast<const ComponentStorage<std::remove_const_t<T>>*>(sparse_storages_[id].get());
    }

    template<typename T, StorageKind Kind>
    ComponentTypeId RegisterComponentImpl() {
        RequireStructuralAccess();
        static_assert(IsComponent<std::remove_const_t<T>>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)' after "
                      "declaring T, or specialize ekit::IsComponent<T>.");


        // Atomic compare-and-swap on the global slot: independent Worlds can
        // safely register the same component type concurrently and end up
        // with the same id.
        static_assert(std::is_same_v<T, std::remove_cvref_t<T>>, "ekit: register the unqualified component type.");
        auto& slot = detail::ComponentTypeIdSlot<T>();
        ComponentTypeId id = slot.load(std::memory_order_acquire);
        if (id == kInvalidComponentTypeId) {
            const ComponentTypeId assigned = detail::NextComponentTypeId().fetch_add(1);
            ComponentTypeId expected = kInvalidComponentTypeId;
            if (slot.compare_exchange_strong(expected, assigned, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                id = assigned;
            } else {
                id = expected; // another thread registered T first
            }
        }
        if (id >= component_kinds_.size()) {
            component_infos_.resize(static_cast<std::size_t>(id) + 1);
            component_kinds_.resize(static_cast<std::size_t>(id) + 1, StorageKind::Unregistered);
        }
        if (component_kinds_[id] == Kind) {
            return id;
        }
        if (component_kinds_[id] != StorageKind::Unregistered) {
            throw EkitException("ekit: component already registered with a different storage kind.");
        }
        if constexpr (Kind == StorageKind::Sparse) {
            if (static_cast<std::size_t>(id) >= sparse_storages_.size()) {
                sparse_storages_.resize(static_cast<std::size_t>(id) + 1);
            }
            auto storage = std::make_unique<ComponentStorage<T>>();
            GrowSparseMask(static_cast<std::size_t>(id) / 64 + 1);
            sparse_storages_[id] = std::move(storage);
        }
        component_infos_[id] = ComponentInfo{sizeof(T), alignof(T), ComponentNameOf<T>()};
        component_kinds_[id] = Kind;
        ++storage_count_;
        ++storage_version_;
        return id;
    }

    // Add a DENSE component (moves the entity between archetypes).
    template<typename T, typename... Args>
    T& AddDense(Entity e, ComponentTypeId id, Args&&... args) {
        const EntityId index = e.GetIndex();
        const std::size_t from_aid = entity_archetype_[index];
        const std::size_t from_row = entity_row_[index];
        Archetype& from = *archetypes_[from_aid];
        if (from.ColumnIndex(id) >= 0) {
            throw EkitException("ekit: component already present on this entity.");
        }

        // Construct before mutating target archetype so a throwing constructor
        // leaves both archetypes intact.
        T value{std::forward<Args>(args)...};

        // Cached transition edge: skip the signature copy/sort/index lookup.
        const std::size_t to_aid = AddEdge(from, id);
        Archetype& to = *archetypes_[to_aid];

        to.PushRow(index);
        const std::size_t to_row = to.RowCount() - 1;
        for (std::size_t k = 0; k < from.types.size(); ++k) {
            const ComponentTypeId cid = from.types[k];
            const std::ptrdiff_t to_k = to.ColumnIndex(cid);
            std::memcpy(to.columns[to_k].Data() + to_row * from.sizes[k],
                        from.columns[k].Data() + from_row * from.sizes[k], from.sizes[k]);
        }
        const std::ptrdiff_t new_k = to.ColumnIndex(id);
        to.Write<T>(static_cast<std::size_t>(new_k), to_row, value);

        EraseFromArchetype(from_aid, from_row);
        entity_archetype_[index] = to_aid;
        entity_row_[index] = to_row;
        return to.Column<T>(static_cast<std::size_t>(new_k))[to_row];
    }

    bool RemoveDense(Entity e, ComponentTypeId id) {
        const EntityId index = e.GetIndex();
        const std::size_t from_aid = entity_archetype_[index];
        const std::size_t from_row = entity_row_[index];
        Archetype& from = *archetypes_[from_aid];
        if (from.ColumnIndex(id) < 0) {
            return false;
        }

        const std::size_t to_aid = RemoveEdge(from, id);
        Archetype& to = *archetypes_[to_aid];

        Notify(destroy_signals_, id, e);
        to.PushRow(index);
        const std::size_t to_row = to.RowCount() - 1;
        for (std::size_t k = 0; k < from.types.size(); ++k) {
            if (from.types[k] == id) {
                continue;
            }
            const std::ptrdiff_t to_k = to.ColumnIndex(from.types[k]);
            std::memcpy(to.columns[to_k].Data() + to_row * from.sizes[k],
                        from.columns[k].Data() + from_row * from.sizes[k], from.sizes[k]);
        }

        EraseFromArchetype(from_aid, from_row);
        entity_archetype_[index] = to_aid;
        entity_row_[index] = to_row;
        return true;
    }

    // Archetype reached from `from` by adding component `id` (memoized edge).
    std::size_t AddEdge(Archetype& from, ComponentTypeId id) {
        if (auto it = from.add_edges.find(id); it != from.add_edges.end()) {
            return it->second;
        }
        std::vector<ComponentTypeId> target_types = from.types;
        target_types.push_back(id);
        std::sort(target_types.begin(), target_types.end());
        const std::size_t to_aid = GetOrCreateArchetype(target_types);
        from.add_edges.emplace(id, to_aid);
        return to_aid;
    }

    // Archetype reached from `from` by removing component `id` (memoized edge).
    std::size_t RemoveEdge(Archetype& from, ComponentTypeId id) {
        if (auto it = from.remove_edges.find(id); it != from.remove_edges.end()) {
            return it->second;
        }
        std::vector<ComponentTypeId> target_types;
        target_types.reserve(from.types.size());
        for (ComponentTypeId t : from.types) {
            if (t != id) {
                target_types.push_back(t);
            }
        }
        const std::size_t to_aid = GetOrCreateArchetype(target_types);
        from.remove_edges.emplace(id, to_aid);
        return to_aid;
    }

    std::size_t EmptyArchetypeId() {
        if (empty_archetype_id_ == detail::kNpos) {
            empty_archetype_id_ = GetOrCreateArchetype({});
        }
        return empty_archetype_id_;
    }

    std::size_t GetOrCreateArchetype(const std::vector<ComponentTypeId>& types) {
        auto it = archetype_index_.find(types);
        if (it != archetype_index_.end()) {
            return it->second;
        }
        auto a = std::make_unique<Archetype>();
        a->types = types;
        a->BuildColumnLookup();
        a->sizes.reserve(types.size());
        a->aligns.reserve(types.size());
        for (ComponentTypeId id : types) {
            a->sizes.push_back(component_infos_[id].size);
            a->aligns.push_back(component_infos_[id].align);
            a->columns.emplace_back(component_infos_[id].align);
        }
        const std::size_t id = archetypes_.size();
        archetypes_.push_back(std::move(a));
        try {
            archetype_index_.emplace(types, id);
        } catch (...) {
            archetypes_.pop_back();
            throw;
        }
        ++storage_version_;
        return id;
    }

    void EraseFromArchetype(std::size_t aid, std::size_t row) {
        Archetype& a = *archetypes_[aid];
        a.RemoveRow(row);
        if (row < a.RowCount()) {
            const EntityId moved = a.entities[row];
            entity_archetype_[moved] = aid;
            entity_row_[moved] = row;
        }
    }

    void RequireAlive(Entity e) const {
        if (!IsAlive(e)) {
            throw EkitException("ekit: invalid or dead entity passed to World operation.");
        }
    }

    // -----------------------------------------------------------------
    // Sparse membership bitmask
    //
    // One bit per (entity, sparse component id), laid out as
    // entity_sparse_mask_[entity_index * sparse_words_ + word]. World::Add /
    // Remove / ClearComponent keep it in sync so World::Destroy only has to
    // visit the sparse storages the entity actually holds, instead of every
    // registered sparse storage (the cost of which grows linearly with the
    // number of registered sparse component types).
    // -----------------------------------------------------------------

    std::size_t SparseMaskSize(std::size_t slots, std::size_t words) const {
        if (words && slots > entity_sparse_mask_.max_size() / words) {
            throw EkitException("ekit: sparse membership mask is too large.");
        }
        return slots * words;
    }

    void GrowSparseMask(std::size_t words) {
        if (words <= sparse_words_) {
            return;
        }
        const std::size_t count = entities_.size();
        std::vector<std::uint64_t> fresh(SparseMaskSize(count, words), 0);
        for (std::size_t i = 0; i < count; ++i) {
            for (std::size_t w = 0; w < sparse_words_; ++w) {
                fresh[i * words + w] = entity_sparse_mask_[i * sparse_words_ + w];
            }
        }
        entity_sparse_mask_.swap(fresh);
        sparse_words_ = words;
    }

    void SetSparseBit(EntityId index, ComponentTypeId id) {
        entity_sparse_mask_[static_cast<std::size_t>(index) * sparse_words_ + id / 64] |=
            std::uint64_t{1} << (id % 64);
    }

    void ClearSparseBit(EntityId index, ComponentTypeId id) {
        entity_sparse_mask_[static_cast<std::size_t>(index) * sparse_words_ + id / 64] &=
            ~(std::uint64_t{1} << (id % 64));
    }

    template<typename T>
    void EmitInternal(const T& event) {
        auto bus = bus_;
        bus->Emit(detail::TypeIdOf<T>(), &event);
    }

    std::uint64_t world_id_ = detail::NextWorldId().fetch_add(1, std::memory_order_relaxed);
    mutable std::atomic<std::size_t> active_visits_{0};
    Signals construct_signals_, update_signals_, destroy_signals_;
    std::vector<ComponentInfo> component_infos_{ComponentInfo{}};
    std::vector<StorageKind> component_kinds_{StorageKind::Unregistered};
    std::size_t storage_count_ = 0;
    std::size_t storage_version_ = 0;

    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::size_t empty_archetype_id_ = detail::kNpos;
    std::map<std::vector<ComponentTypeId>, std::size_t> archetype_index_;
    std::vector<std::unique_ptr<IComponentStorage>> sparse_storages_;

    std::size_t sparse_words_ = 0;
    std::vector<std::uint64_t> entity_sparse_mask_;

    std::vector<Entity> entities_{Entity::Null};
    std::vector<std::uint8_t> alive_{0};
    std::vector<EntityId> free_list_;
    std::size_t alive_count_ = 0;

    std::vector<std::size_t> entity_archetype_{0};
    std::vector<std::size_t> entity_row_{0};

    std::unordered_map<std::string, Entity> name_to_entity_;
    std::unordered_map<EntityId, std::string> entity_to_name_;

    std::shared_ptr<detail::EventBus> bus_ = std::make_shared<detail::EventBus>();
    mutable std::shared_ptr<QueryCache> query_cache_;
    mutable std::mutex query_cache_mutex_;
};

inline void EventSubscription::Unsubscribe() {
    if (auto bus = bus_.lock()) {
        bus->Unsubscribe(event_id_, index_, generation_);
    }
    bus_.reset();
    index_ = detail::kNpos;
}

} // namespace ekit
