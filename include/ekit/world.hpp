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
#include "memory.hpp"
#include "component.hpp"
#include "diagnostics.hpp"
#include "dynamic_buffer.hpp"
#include "query.hpp"

#include <algorithm>
#include <array>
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

class World;
class CommandBuffer;

struct WorldVersions {
    std::uint64_t registration = 0;
    std::uint64_t archetype = 0;
    std::uint64_t structural = 0;
    ChangeVersion change = 0;
};

struct WorldStatistics {
    std::size_t alive_entities = 0;
    std::size_t registered_components = 0;
    std::size_t registered_tags = 0;
    std::size_t registered_resources = 0;
    std::size_t archetypes = 0;
    std::size_t sparse_pools = 0;
    std::size_t cached_queries = 0;
    std::uint64_t structural_changes = 0;
    ChangeVersion change_version = 0;
};

namespace detail {

class IDeferredEventQueue {
public:
    virtual ~IDeferredEventQueue() = default;
    virtual void Flush(class EventBus& bus) = 0;
    virtual std::size_t Size() const = 0;
    virtual void Clear() = 0;
    virtual std::size_t MemoryBytes() const = 0;
    virtual std::size_t UsedMemoryBytes() const = 0;
};

} // namespace detail

// ---------------------------------------------------------------------------
// Event subscriptions
// ---------------------------------------------------------------------------

namespace detail {

template<typename... Ts>
struct AreDistinct : std::true_type {};

template<typename T, typename... Rest>
struct AreDistinct<T, Rest...>
    : std::bool_constant<((!std::is_same_v<T, Rest>) && ...) && AreDistinct<Rest...>::value> {};

struct HandlerSlot {
    std::function<void(const void*)> fn;
    std::uint32_t generation = 0; // bumped every time the slot is reused
    std::size_t next_free = kNpos;
    bool alive = false;
};

// The event bus is owned by the World through a shared_ptr and referenced
// weakly by every EventSubscription, which removes the dangling-World hazard.
// Unsubscribed slots are recycled through an intrusive per-event free list
// (generation bumped on reuse) so Unsubscribe never allocates.
class EventBus {
public:
    struct Sink {
        std::deque<HandlerSlot> slots;
        std::size_t free_head = kNpos;
        std::size_t pending_free_head = kNpos;
        Sink* next_pending_sink = nullptr;
        bool in_pending_list = false;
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
        std::size_t index = slots.size();
        // Do not reuse free slots while an Emit is active: reusing a slot at
        // index < count could overwrite a handler or fire the newly subscribed
        // handler during the already-running Emit.
        if (emit_depth_.load(std::memory_order_relaxed) == 0 && sink.free_head != kNpos) {
            index = sink.free_head;
            HandlerSlot& slot = slots[index];
            sink.free_head = slot.next_free;
            slot.next_free = kNpos;
            slot.fn = std::move(fn);
            slot.alive = true;
            slot.generation += 1;
        } else {
            slots.push_back(HandlerSlot{std::move(fn), 0, kNpos, true});
        }
        ++sink.active;
        if (sink.is_destroy) ++destroy_listeners_;
        return {index, slots[index].generation};
    }

    void Unsubscribe(std::size_t event_id, std::size_t index, std::uint32_t generation) noexcept {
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
            if (emit_depth_.load(std::memory_order_relaxed) == 0) {
                // Destroy the callable outside the slot before linking onto free_head.
                auto fn = std::move(slot.fn);
                fn = nullptr;
                slot.next_free = sink.free_head;
                sink.free_head = index;
            } else {
                // Defer callable destruction and slot recycling until the
                // outermost Emit exits, using an intrusive list (zero allocations).
                slot.next_free = sink.pending_free_head;
                sink.pending_free_head = index;
                if (!sink.in_pending_list) {
                    sink.in_pending_list = true;
                    sink.next_pending_sink = pending_sinks_head_;
                    pending_sinks_head_ = &sink;
                }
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
                if (bus->emit_depth_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    bus->FlushPendingFree();
                }
            }
        };
        emit_depth_.fetch_add(1, std::memory_order_relaxed);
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

    std::size_t MemoryBytes() const noexcept {
        std::size_t bytes = sizeof(*this) + sinks_.bucket_count() * sizeof(void*);
        for (const auto& [_, sink] : sinks_) {
            bytes += sizeof(Sink) + sink.slots.size() * sizeof(HandlerSlot);
        }
        return bytes;
    }

    std::size_t UsedMemoryBytes() const noexcept {
        std::size_t bytes = sizeof(*this);
        for (const auto& [_, sink] : sinks_) {
            bytes += sizeof(Sink) + sink.active * sizeof(HandlerSlot);
        }
        return bytes;
    }

private:
    void FlushPendingFree() noexcept {
        while (pending_sinks_head_ != nullptr) {
            Sink* sink = pending_sinks_head_;
            pending_sinks_head_ = sink->next_pending_sink;
            sink->next_pending_sink = nullptr;
            sink->in_pending_list = false;
            while (sink->pending_free_head != kNpos) {
                const std::size_t idx = sink->pending_free_head;
                sink->pending_free_head = sink->slots[idx].next_free;
                sink->slots[idx].next_free = kNpos;
                auto fn = std::move(sink->slots[idx].fn);
                fn = nullptr;
                sink->slots[idx].next_free = sink->free_head;
                sink->free_head = idx;
            }
        }
    }

    std::unordered_map<std::size_t, Sink> sinks_;
    std::size_t destroy_listeners_ = 0;
    Sink* pending_sinks_head_ = nullptr;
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
    void Unsubscribe() noexcept;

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

// RAII subscription handle that automatically disconnects on destruction.
class ScopedEventSubscription {
public:
    ScopedEventSubscription() = default;
    explicit ScopedEventSubscription(EventSubscription subscription) noexcept
        : subscription_(std::move(subscription)) {}

    ~ScopedEventSubscription() {
        subscription_.Unsubscribe();
    }

    ScopedEventSubscription(const ScopedEventSubscription&) = delete;
    ScopedEventSubscription& operator=(const ScopedEventSubscription&) = delete;

    ScopedEventSubscription(ScopedEventSubscription&& other) noexcept
        : subscription_(std::exchange(other.subscription_, EventSubscription{})) {}

    ScopedEventSubscription& operator=(ScopedEventSubscription&& other) noexcept {
        if (this != &other) {
            subscription_.Unsubscribe();
            subscription_ = std::exchange(other.subscription_, EventSubscription{});
        }
        return *this;
    }

    void Unsubscribe() noexcept {
        subscription_.Unsubscribe();
    }

    bool IsValid() const {
        return subscription_.IsValid();
    }

    // Releases ownership and returns the underlying manual EventSubscription.
    EventSubscription Release() noexcept {
        return std::exchange(subscription_, EventSubscription{});
    }

private:
    EventSubscription subscription_;
};

// RAII edit handle returned by world.Edit<T>(entity). Automatically marks the
// component changed and fires OnUpdate<T> when leaving scope (unless Cancel()
// is called).
template<typename T>
class ComponentEditGuard {
public:
    ComponentEditGuard(World& world, Entity entity, ComponentTypeId id, T* ptr) noexcept
        : world_(&world), entity_(entity), id_(id), ptr_(ptr) {}

    ~ComponentEditGuard();

    ComponentEditGuard(const ComponentEditGuard&) = delete;
    ComponentEditGuard& operator=(const ComponentEditGuard&) = delete;

    ComponentEditGuard(ComponentEditGuard&& other) noexcept
        : world_(std::exchange(other.world_, nullptr)),
          entity_(other.entity_),
          id_(other.id_),
          ptr_(std::exchange(other.ptr_, nullptr)) {}

    ComponentEditGuard& operator=(ComponentEditGuard&&) = delete;

    T* operator->() noexcept { return ptr_; }
    const T* operator->() const noexcept { return ptr_; }
    T& operator*() noexcept { return *ptr_; }
    const T& operator*() const noexcept { return *ptr_; }
    T* Get() noexcept { return ptr_; }
    const T* Get() const noexcept { return ptr_; }

    void Cancel() noexcept { world_ = nullptr; }

private:
    World* world_ = nullptr;
    Entity entity_ = Entity::Null;
    ComponentTypeId id_ = kInvalidComponentTypeId;
    T* ptr_ = nullptr;
};

// RAII observer collecting deduplicated entities from component lifecycle events.
class EntityObserver {
public:
    struct State {
        std::mutex mutex;
        std::vector<Entity> entities;
        std::vector<std::uint64_t> seen_bits; // entity-index bitset for O(1) dedup

        void Push(Entity e) {
            std::lock_guard<std::mutex> lock(mutex);
            const std::size_t idx = static_cast<std::size_t>(e.GetIndex());
            const std::size_t word = idx / 64;
            const std::uint64_t bit = std::uint64_t{1} << (idx % 64);
            if (word >= seen_bits.size()) {
                seen_bits.resize(word + 1, 0);
            }
            if ((seen_bits[word] & bit) == 0) {
                seen_bits[word] |= bit;
                entities.push_back(e);
            }
        }

        void Take(std::vector<Entity>& out) {
            std::lock_guard<std::mutex> lock(mutex);
            out.clear();
            out.reserve(entities.size());
            for (Entity e : entities) {
                const std::size_t idx = static_cast<std::size_t>(e.GetIndex());
                seen_bits[idx / 64] &= ~(std::uint64_t{1} << (idx % 64));
                out.push_back(e);
            }
            entities.clear();
        }

        void Clear() {
            std::lock_guard<std::mutex> lock(mutex);
            for (Entity e : entities) {
                const std::size_t idx = static_cast<std::size_t>(e.GetIndex());
                seen_bits[idx / 64] &= ~(std::uint64_t{1} << (idx % 64));
            }
            entities.clear();
        }

        std::size_t Size() {
            std::lock_guard<std::mutex> lock(mutex);
            return entities.size();
        }
    };

    EntityObserver() = default;
    EntityObserver(const EntityObserver&) = delete;
    EntityObserver& operator=(const EntityObserver&) = delete;
    EntityObserver(EntityObserver&&) noexcept = default;
    EntityObserver& operator=(EntityObserver&&) noexcept = default;

    void Collect(std::vector<Entity>& out) {
        if (!state_) {
            out.clear();
            return;
        }
        state_->Take(out);
    }

    template<typename F>
    void Drain(F&& fn) {
        std::vector<Entity> batch;
        Collect(batch);
        for (Entity e : batch) {
            fn(e);
        }
    }

    std::size_t Size() const {
        return state_ ? state_->Size() : 0;
    }

    bool Empty() const {
        return Size() == 0;
    }

    void Clear() {
        if (state_) state_->Clear();
    }

    void Disconnect() noexcept {
        subscriptions_.clear();
    }

protected:
    friend class World;

    explicit EntityObserver(std::shared_ptr<State> state)
        : state_(std::move(state)) {}

    void AddSubscription(EventSubscription sub) {
        subscriptions_.emplace_back(std::move(sub));
    }

    std::shared_ptr<State> state_;
    std::vector<ScopedEventSubscription> subscriptions_;
};

// Fluent builder returned by world.Observe<T>(). Implicitly usable as an
// EntityObserver (moves subscriptions and state cleanly).
template<typename T>
class ObserverBuilder : public EntityObserver {
public:
    ObserverBuilder(const ObserverBuilder&) = delete;
    ObserverBuilder& operator=(const ObserverBuilder&) = delete;
    ObserverBuilder(ObserverBuilder&&) noexcept = default;
    ObserverBuilder& operator=(ObserverBuilder&&) noexcept = default;

    ObserverBuilder& OnAdd() &;
    ObserverBuilder&& OnAdd() && { OnAdd(); return std::move(*this); }
    ObserverBuilder& OnUpdate() &;
    ObserverBuilder&& OnUpdate() && { OnUpdate(); return std::move(*this); }
    ObserverBuilder& OnRemove() &;
    ObserverBuilder&& OnRemove() && { OnRemove(); return std::move(*this); }

private:
    friend class World;
    explicit ObserverBuilder(World& world)
        : EntityObserver(std::make_shared<State>()), world_(&world) {}
    World* world_ = nullptr;
};


// Unity DOTS-style cached component accessor for repeated random-access lookups
// (Get / TryGet / Has) on a single component type T (or const T).
//
// Created via world.GetComponentLookup<T>(). Registration and non-tag checks
// execute once at lookup construction time:
//   - Sparse / StableSparse: caches direct ComponentStorage<Raw>* pointer,
//     bypassing ComponentTypeIdOf, component_kinds_, sparse_storages_, and
//     World::records_ on every lookup.
//   - Dense: caches World* and ComponentTypeId, reading records_ and
//     dense_column_ptrs_[id] dynamically so the handle survives entity creation,
//     ReserveEntities, new archetypes, and column reallocations.
template<typename T>
class ComponentLookup {
public:
    using RawType = std::remove_const_t<T>;
    using ValueType = T;
    static constexpr bool IsReadOnly = std::is_const_v<T>;

    static_assert(std::is_same_v<RawType, std::remove_cvref_t<T>>,
                  "ekit: ComponentLookup<T> requires an unqualified or const component type.");
    static_assert(IsComponent<RawType>::value,
                  "ekit: ComponentLookup<T> requires a declared component type. Add 'EKIT_COMPONENT(T)'.");

    ComponentLookup() noexcept = default;

    // Implicit conversion from mutable ComponentLookup<U> to read-only ComponentLookup<const U>.
    template<typename U = T>
        requires std::is_const_v<U>
    ComponentLookup(const ComponentLookup<RawType>& other) noexcept
        : world_(other.world_), sparse_storage_(other.sparse_storage_), id_(other.id_) {}

    bool IsValid() const noexcept { return world_ != nullptr; }
    explicit operator bool() const noexcept { return IsValid(); }
    bool IsSparse() const noexcept { return sparse_storage_ != nullptr; }

    T& Get(Entity e) const;
    T* TryGet(Entity e) const noexcept;
    bool Has(Entity e) const noexcept;

private:
    friend class World;
    friend class ComponentLookup<const RawType>;

    using WorldPtr = std::conditional_t<IsReadOnly, const World*, World*>;
    using StoragePtr = std::conditional_t<IsReadOnly, const ComponentStorage<RawType>*,
                                          ComponentStorage<RawType>*>;

    ComponentLookup(WorldPtr world, ComponentTypeId id, StoragePtr sparse_storage) noexcept
        : world_(world), sparse_storage_(sparse_storage), id_(id) {}

    WorldPtr world_ = nullptr;
    StoragePtr sparse_storage_ = nullptr;
    ComponentTypeId id_ = kInvalidComponentTypeId;
};


// ---------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------

class World {
    template<typename, typename, typename, typename, typename, typename, typename,
             typename, typename, typename, bool>
    friend class Query;
    friend class CommandBuffer;
    template<typename>
    friend class ComponentEditGuard;
    template<typename>
    friend class ObserverBuilder;
    template<typename>
    friend class ComponentLookup;

    // Compact per-entity slot combining handle/generation, archetype id, and row
    // in a single 16-byte record (4 records per 64-byte cache line).
    // Slot 0 is always Entity::Null; dead slots store Entity(0, next_generation).
    struct EntityRecord {
        Entity entity = Entity::Null;
        std::uint32_t archetype = 0;
        std::uint32_t row = 0;
    };
    static_assert(sizeof(EntityRecord) == 16,
                  "ekit: EntityRecord must be exactly 16 bytes.");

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
        bool any_connected = false;
        bool Has(ComponentTypeId id) const noexcept {
            return any_connected && id < sinks.size() && sinks[id] && sinks[id]->active;
        }
    };

public:
    World() = default;
    explicit World(const WorldConfig& config)
        : config_(config.Normalized()),
          column_memory_resource_(config.memory_resource) {}
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    World(World&&) = delete;
    World& operator=(World&&) = delete;

    const WorldConfig& Config() const noexcept {
        return config_;
    }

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

    // Registers a zero-size Tag stored in the Archetype signature (0 bytes per entity).
    template<typename T>
    ComponentTypeId RegisterTag() {
        static_assert(IsTag<T>::value,
                      "ekit: RegisterTag requires a type declared with EKIT_TAG(T) (or IsTag<T>).");
        static_assert(std::is_empty_v<T>,
                      "ekit: zero-size tags must be empty structs (no data members).");
        return RegisterComponentImpl<T, StorageKind::Tag>();
    }

    // Registers a zero-size Tag stored in a sparse index (0 payload bytes, fast add/remove churn).
    template<typename T>
    ComponentTypeId RegisterSparseTag() {
        static_assert(IsTag<T>::value,
                      "ekit: RegisterSparseTag requires a type declared with EKIT_TAG(T) (or IsTag<T>).");
        static_assert(std::is_empty_v<T>,
                      "ekit: zero-size tags must be empty structs (no data members).");
        return RegisterComponentImpl<T, StorageKind::SparseTag>();
    }

    template<typename... Ts>
    void RegisterTags() {
        (RegisterTag<Ts>(), ...);
    }

    template<typename... Ts>
    void RegisterSparseTags() {
        (RegisterSparseTag<Ts>(), ...);
    }

    // =====================================================================
    // DynamicBuffer convenience methods (Sparse SBO per-entity buffers)
    // =====================================================================

    template<typename T, std::size_t InlineCap = 8>
    ComponentTypeId RegisterBuffer() {
        return RegisterSparseComponent<DynamicBuffer<T, InlineCap>>();
    }

    template<typename T, std::size_t InlineCap = 8>
    bool IsBufferRegistered() const {
        return IsComponentRegistered<DynamicBuffer<T, InlineCap>>();
    }

    template<typename T, std::size_t InlineCap = 8>
    DynamicBuffer<T, InlineCap>& AddBuffer(Entity e) {
        return Add<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    DynamicBuffer<T, InlineCap>& GetBuffer(Entity e) {
        return Get<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    const DynamicBuffer<T, InlineCap>& GetBuffer(Entity e) const {
        return Get<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    DynamicBuffer<T, InlineCap>* TryGetBuffer(Entity e) {
        return TryGet<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    const DynamicBuffer<T, InlineCap>* TryGetBuffer(Entity e) const {
        return TryGet<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    bool HasBuffer(Entity e) const {
        return Has<DynamicBuffer<T, InlineCap>>(e);
    }

    template<typename T, std::size_t InlineCap = 8>
    bool RemoveBuffer(Entity e) {
        return Remove<DynamicBuffer<T, InlineCap>>(e);
    }

    // =====================================================================
    // Zero-size Tag operations
    // =====================================================================

    template<typename T>
    void AddTag(Entity e) {
        static_assert(IsTag<T>::value,
                      "ekit: AddTag requires a type declared with EKIT_TAG(T).");
        RequireAlive(e);
        RequireStructuralAccess();
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (!IsTagId(id)) {
            throw EkitException("ekit: AddTag requires a component registered with RegisterTag<T>() or RegisterSparseTag<T>().");
        }
        if (HasId(e.GetIndex(), id)) {
            return; // idempotent
        }
        if (component_kinds_[id] == StorageKind::SparseTag) {
            static_cast<TagStorage<T>*>(sparse_storages_[id].get())->Insert(e.GetIndex());
            SetSparseBit(e.GetIndex(), id);
            ++versions_.structural;
            if (has_change_trackers_) [[unlikely]] {
                RecordComponentChange(id, e.GetIndex(), records_[e.GetIndex()].archetype);
            }
            if (has_construct_signals_) [[unlikely]] {
                Notify(construct_signals_, id, e);
            }
            return;
        }
        AddDenseTag(e, id);
        if (has_change_trackers_) [[unlikely]] {
            RecordComponentChange(id, e.GetIndex(), records_[e.GetIndex()].archetype);
        }
        if (has_construct_signals_) [[unlikely]] {
            Notify(construct_signals_, id, e);
        }
    }

    template<typename T>
    bool RemoveTag(Entity e) {
        static_assert(IsTag<T>::value,
                      "ekit: RemoveTag requires a type declared with EKIT_TAG(T).");
        if (!IsAlive(e)) return false;
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (!IsTagId(id)) {
            throw EkitException("ekit: RemoveTag requires a component registered with RegisterTag<T>() or RegisterSparseTag<T>().");
        }
        return Remove<T>(e);
    }

    template<typename T>
    bool HasTag(Entity e) const {
        static_assert(IsTag<T>::value,
                      "ekit: HasTag requires a type declared with EKIT_TAG(T).");
        return Has<T>(e);
    }

    template<typename T>
    void ClearTag() {
        static_assert(IsTag<T>::value,
                      "ekit: ClearTag requires a type declared with EKIT_TAG(T).");
        ClearComponent<T>();
    }

    // =====================================================================
    // Change Tracking & Removal Tracking (opt-in per component)
    // =====================================================================

    template<typename T>
    void EnableChangeTracking() {
        RequireStructuralAccess();
        const ComponentTypeId id = GetComponentTypeId<T>();
        auto& tracker = EnsureChangeTracker(id);
        const bool was_enabled = tracker.track_changes;
        tracker.track_changes = true;
        tracker.track_removals = true;
        has_change_trackers_ = true;
        if (!was_enabled) {
            // Stamp all currently live instances at the next version so consumers
            // starting from version 0 see existing state on their first pass.
            const ChangeVersion ver = NextChangeVersion();
            if (IsSparseId(id)) {
                for (EntityId idx : sparse_storages_[id]->Entities()) {
                    tracker.RecordChange(idx, records_[idx].archetype, ver);
                }
            } else {
                for (std::size_t aid = 0; aid < archetypes_.size(); ++aid) {
                    if (archetypes_[aid]->ColumnIndex(id) < 0) continue;
                    for (EntityId idx : archetypes_[aid]->entities) {
                        tracker.RecordChange(idx, aid, ver);
                    }
                }
            }
        }
    }

    template<typename T>
    void EnableRemovalTracking() {
        RequireStructuralAccess();
        const ComponentTypeId id = GetComponentTypeId<T>();
        auto& tracker = EnsureChangeTracker(id);
        tracker.track_removals = true;
        has_change_trackers_ = true;
    }

    template<typename T>
    bool IsChangeTrackingEnabled() const {
        const ComponentTypeId id = ComponentTypeIdOf<T>();
        return id < change_trackers_.size() && change_trackers_[id] &&
               change_trackers_[id]->track_changes;
    }

    ChangeVersion GetChangeVersion() const noexcept {
        return versions_.change;
    }

    template<typename T>
    void MarkChanged(Entity e) {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (!HasId(e.GetIndex(), id)) {
            throw EkitException("ekit: component is not present on this entity.");
        }
        auto& tracker = RequireChangeTrackerMutable(id, ComponentNameOf<T>());
        tracker.RecordChange(e.GetIndex(), records_[e.GetIndex()].archetype, NextChangeVersion());
    }

    template<typename T>
    bool DidChange(Entity e, ChangeVersion since) const {
        const ComponentTypeId id = GetComponentTypeId<T>();
        const auto& tracker = RequireChangeTracker(id, ComponentNameOf<T>());
        if (!IsAlive(e) || !HasId(e.GetIndex(), id)) {
            return false;
        }
        return tracker.EntityVersion(e.GetIndex()) > since;
    }

    // Scoped write handle: marks T changed and emits OnUpdate<T> upon destruction.
    template<typename T>
    ComponentEditGuard<T> Edit(Entity e) {
        T& ref = Get<T>(e);
        return ComponentEditGuard<T>(*this, e, ComponentTypeIdOf<T>(), &ref);
    }

    template<typename T>
    std::vector<Entity> Removed(ChangeVersion since) const {
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (id >= change_trackers_.size() || !change_trackers_[id] ||
            !change_trackers_[id]->track_removals) {
            throw EkitException(std::string("ekit: removal tracking is not enabled for '") +
                                ComponentNameOf<T>() +
                                "'. Call world.EnableChangeTracking<" + ComponentNameOf<T>() +
                                ">() or world.EnableRemovalTracking<" + ComponentNameOf<T>() +
                                ">() first.");
        }
        std::vector<Entity> result;
        for (const auto& rec : change_trackers_[id]->removals) {
            if (rec.version > since) {
                result.push_back(rec.entity);
            }
        }
        return result;
    }

    template<typename T>
    void ClearRemovalLog() {
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (id < change_trackers_.size() && change_trackers_[id]) {
            change_trackers_[id]->removals.clear();
        }
    }

    void PruneRemovalLog(ChangeVersion through_version) {
        for (auto& tracker : change_trackers_) {
            if (tracker) {
                tracker->PruneRemovals(through_version);
            }
        }
    }

    // =====================================================================
    // Enableable Components
    // =====================================================================

    template<typename T>
    void SetEnabled(Entity e, bool enabled) {
        static_assert(IsEnableable<T>::value,
                      "ekit: SetEnabled requires a component marked with EKIT_ENABLEABLE().");
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        const EntityId index = e.GetIndex();
        if (!HasId(index, id)) {
            throw EkitException("ekit: component is not present on this entity.");
        }
        EnableBitSet& bits = *enable_bitsets_[id];
        const bool current = bits.Test(index);
        if (current == enabled) return;
        bits.Set(index, enabled);
        if (enabled) bits.DecrementDisabled();
        else bits.IncrementDisabled();
        if (has_change_trackers_) [[unlikely]] {
            RecordComponentChange(id, index, records_[index].archetype);
        }
    }

    template<typename T>
    void Enable(Entity e) {
        SetEnabled<T>(e, true);
    }

    template<typename T>
    void Disable(Entity e) {
        SetEnabled<T>(e, false);
    }

    template<typename T>
    bool IsEnabled(Entity e) const {
        static_assert(IsEnableable<T>::value,
                      "ekit: IsEnabled requires a component marked with EKIT_ENABLEABLE().");
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (!IsAlive(e) || !HasId(e.GetIndex(), id)) {
            return false;
        }
        return enable_bitsets_[id]->Test(e.GetIndex());
    }

    // =====================================================================
    // Resources (World-level singletons, explicitly registered)
    // =====================================================================

    template<typename T, typename... Args>
    T& RegisterResource(Args&&... args) {
        static_assert(IsResource<T>::value,
                      "ekit: T is not declared as a resource. Add 'EKIT_RESOURCE(T)' inside T "
                      "or specialize ekit::IsResource<T>.");
        static_assert(std::is_same_v<T, std::remove_cvref_t<T>>,
                      "ekit: register the unqualified resource type.");
        RequireStructuralAccess();

        auto& slot = detail::ResourceTypeIdSlot<T>();
        ResourceTypeId id = slot.load(std::memory_order_acquire);
        if (id == kInvalidResourceTypeId) {
            const ResourceTypeId assigned = detail::NextResourceTypeId().fetch_add(1);
            ResourceTypeId expected = kInvalidResourceTypeId;
            if (slot.compare_exchange_strong(expected, assigned, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                id = assigned;
            } else {
                id = expected;
            }
        }
        if (id >= resource_storages_.size()) {
            resource_storages_.resize(static_cast<std::size_t>(id) + 1);
        }
        if (!resource_storages_[id]) {
            auto storage = std::make_unique<ResourceStorage<T>>();
            storage->Emplace(std::forward<Args>(args)...);
            resource_storages_[id] = std::move(storage);
            ++resource_count_;
            ++versions_.registration;
            return static_cast<ResourceStorage<T>*>(resource_storages_[id].get())->Get();
        }
        auto* storage = static_cast<ResourceStorage<T>*>(resource_storages_[id].get());
        if constexpr (sizeof...(Args) > 0) {
            return storage->Emplace(std::forward<Args>(args)...);
        } else {
            if (!storage->HasValue()) {
                return storage->Emplace();
            }
            return storage->Get();
        }
    }

    template<typename T>
    ResourceTypeId GetResourceTypeId() const {
        static_assert(IsResource<std::remove_const_t<T>>::value,
                      "ekit: T is not declared as a resource. Add 'EKIT_RESOURCE(T)'.");
        const ResourceTypeId id = ResourceTypeIdOf<T>();
        if (id == kInvalidResourceTypeId || id >= resource_storages_.size() || !resource_storages_[id]) {
            throw EkitException(std::string("ekit: resource '") + ResourceNameOf<T>() +
                                "' is not registered in this World. Call world.RegisterResource<" +
                                ResourceNameOf<T>() + ">() first.");
        }
        return id;
    }

    template<typename T>
    bool IsResourceRegistered() const {
        const ResourceTypeId id = ResourceTypeIdOf<T>();
        return id != kInvalidResourceTypeId && id < resource_storages_.size() &&
               resource_storages_[id] != nullptr;
    }

    template<typename T>
    bool HasResource() const {
        const ResourceTypeId id = ResourceTypeIdOf<T>();
        return id != kInvalidResourceTypeId && id < resource_storages_.size() &&
               resource_storages_[id] != nullptr && resource_storages_[id]->HasValue();
    }

    template<typename T>
    T& GetResource() {
        const ResourceTypeId id = GetResourceTypeId<T>();
        return static_cast<ResourceStorage<std::remove_const_t<T>>*>(resource_storages_[id].get())->Get();
    }

    template<typename T>
    const T& GetResource() const {
        const ResourceTypeId id = GetResourceTypeId<T>();
        return static_cast<const ResourceStorage<std::remove_const_t<T>>*>(resource_storages_[id].get())->Get();
    }

    template<typename T>
    T* TryGetResource() {
        const ResourceTypeId id = ResourceTypeIdOf<T>();
        if (id == kInvalidResourceTypeId || id >= resource_storages_.size() || !resource_storages_[id]) {
            return nullptr;
        }
        return static_cast<ResourceStorage<std::remove_const_t<T>>*>(resource_storages_[id].get())->TryGet();
    }

    template<typename T>
    const T* TryGetResource() const {
        const ResourceTypeId id = ResourceTypeIdOf<T>();
        if (id == kInvalidResourceTypeId || id >= resource_storages_.size() || !resource_storages_[id]) {
            return nullptr;
        }
        return static_cast<const ResourceStorage<std::remove_const_t<T>>*>(resource_storages_[id].get())->TryGet();
    }

    template<typename T, typename... Args>
    T& SetResource(Args&&... args) {
        const ResourceTypeId id = GetResourceTypeId<T>();
        return static_cast<ResourceStorage<T>*>(resource_storages_[id].get())
            ->Emplace(std::forward<Args>(args)...);
    }

    template<typename T>
    bool RemoveResource() {
        const ResourceTypeId id = GetResourceTypeId<T>();
        if (!resource_storages_[id]->HasValue()) {
            return false;
        }
        resource_storages_[id]->Reset();
        return true;
    }

    const char* GetResourceName(ResourceTypeId id) const {
        if (id < resource_storages_.size() && resource_storages_[id]) {
            return resource_storages_[id]->GetTypeName();
        }
        return "<unknown resource>";
    }

    // =====================================================================
    // World Statistics
    // =====================================================================

    WorldStatistics GetStatistics() const {
        WorldStatistics stats;
        stats.alive_entities = alive_count_;
        stats.registered_components = storage_count_ - tag_count_;
        stats.registered_tags = tag_count_;
        stats.registered_resources = resource_count_;
        stats.archetypes = archetypes_.size();
        for (const auto& s : sparse_storages_) {
            if (s) ++stats.sparse_pools;
        }
        if (query_cache_ready_.load(std::memory_order_acquire) && query_cache_) {
            std::shared_lock<std::shared_mutex> lock(query_cache_->mutex);
            stats.cached_queries = query_cache_->plans.size();
        }
        stats.structural_changes = versions_.structural;
        stats.change_version = versions_.change;
        return stats;
    }

    MemoryStatistics GetMemoryStatistics() const {
        MemoryStatistics stats;
        std::size_t used = 0;

        // 1. Entity tables & name maps
        const std::size_t entity_reserved =
            records_.capacity() * sizeof(EntityRecord) +
            free_list_.capacity() * sizeof(EntityId) +
            entity_sparse_mask_.capacity() * sizeof(std::uint64_t);
        const std::size_t entity_used =
            records_.size() * sizeof(EntityRecord) +
            free_list_.size() * sizeof(EntityId) +
            entity_sparse_mask_.size() * sizeof(std::uint64_t);
        std::size_t name_reserved =
            name_to_entity_.bucket_count() * sizeof(void*) +
            entity_to_name_.bucket_count() * sizeof(void*);
        std::size_t name_used = 0;
        for (const auto& [nm, _] : name_to_entity_) {
            const std::size_t heap_cap = nm.capacity() > sizeof(std::string) ? nm.capacity() : 0;
            const std::size_t heap_used = nm.capacity() > sizeof(std::string) ? nm.size() : 0;
            name_reserved += sizeof(std::string) + heap_cap + sizeof(Entity);
            name_used += sizeof(std::string) + heap_used + sizeof(Entity);
        }
        for (const auto& [_, nm] : entity_to_name_) {
            const std::size_t heap_cap = nm.capacity() > sizeof(std::string) ? nm.capacity() : 0;
            const std::size_t heap_used = nm.capacity() > sizeof(std::string) ? nm.size() : 0;
            name_reserved += sizeof(EntityId) + sizeof(std::string) + heap_cap;
            name_used += sizeof(EntityId) + sizeof(std::string) + heap_used;
        }
        stats.entity_memory = entity_reserved + name_reserved;
        used += entity_used + (std::min)(name_used, name_reserved);

        // 2. Dense component columns & archetype metadata
        std::size_t dense_used = 0;
        std::size_t meta_reserved =
            archetypes_.capacity() * sizeof(std::unique_ptr<Archetype>) +
            component_infos_.capacity() * sizeof(ComponentInfo) +
            component_kinds_.capacity() * sizeof(StorageKind) +
            dense_column_ptrs_.capacity() * sizeof(std::vector<std::byte*>) +
            transition_scratch_.capacity() * sizeof(ComponentTypeId) +
            sparse_storages_.capacity() * sizeof(std::unique_ptr<IComponentStorage>) +
            enable_bitsets_.capacity() * sizeof(std::unique_ptr<EnableBitSet>) +
            change_trackers_.capacity() * sizeof(std::unique_ptr<ComponentChangeTracker>) +
            resource_storages_.capacity() * sizeof(std::unique_ptr<IResourceStorage>);
        std::size_t meta_used =
            archetypes_.size() * sizeof(std::unique_ptr<Archetype>) +
            component_infos_.size() * sizeof(ComponentInfo) +
            component_kinds_.size() * sizeof(StorageKind) +
            dense_column_ptrs_.size() * sizeof(std::vector<std::byte*>) +
            transition_scratch_.size() * sizeof(ComponentTypeId) +
            sparse_storages_.size() * sizeof(std::unique_ptr<IComponentStorage>) +
            enable_bitsets_.size() * sizeof(std::unique_ptr<EnableBitSet>) +
            change_trackers_.size() * sizeof(std::unique_ptr<ComponentChangeTracker>) +
            resource_storages_.size() * sizeof(std::unique_ptr<IResourceStorage>);
        for (const auto& ptr_row : dense_column_ptrs_) {
            meta_reserved += ptr_row.capacity() * sizeof(std::byte*);
            meta_used += ptr_row.size() * sizeof(std::byte*);
        }

        for (const auto& a : archetypes_) {
            if (!a) continue;
            meta_reserved += sizeof(Archetype) +
                             a->types.capacity() * sizeof(ComponentTypeId) +
                             a->col_of_type.capacity() * sizeof(std::int16_t) +
                             a->sizes.capacity() * sizeof(std::size_t) +
                             a->aligns.capacity() * sizeof(std::size_t) +
                             a->entities.capacity() * sizeof(EntityId) +
                             a->columns.capacity() * sizeof(AlignedBytes) +
                             a->add_plans.capacity() * sizeof(std::unique_ptr<Archetype::TransitionPlan>) +
                             a->remove_plans.capacity() * sizeof(std::unique_ptr<Archetype::TransitionPlan>);
            meta_used += sizeof(Archetype) +
                         a->types.size() * sizeof(ComponentTypeId) +
                         a->col_of_type.size() * sizeof(std::int16_t) +
                         a->sizes.size() * sizeof(std::size_t) +
                         a->aligns.size() * sizeof(std::size_t) +
                         a->entities.size() * sizeof(EntityId) +
                         a->columns.size() * sizeof(AlignedBytes) +
                         a->add_plans.size() * sizeof(std::unique_ptr<Archetype::TransitionPlan>) +
                         a->remove_plans.size() * sizeof(std::unique_ptr<Archetype::TransitionPlan>);
            for (const auto& p : a->add_plans) {
                if (!p) continue;
                meta_reserved += sizeof(Archetype::TransitionPlan) +
                                 p->copies.capacity() * sizeof(Archetype::ColumnCopy);
                meta_used += sizeof(Archetype::TransitionPlan) +
                             p->copies.size() * sizeof(Archetype::ColumnCopy);
            }
            for (const auto& p : a->remove_plans) {
                if (!p) continue;
                meta_reserved += sizeof(Archetype::TransitionPlan) +
                                 p->copies.capacity() * sizeof(Archetype::ColumnCopy);
                meta_used += sizeof(Archetype::TransitionPlan) +
                             p->copies.size() * sizeof(Archetype::ColumnCopy);
            }
            for (const auto& col : a->columns) {
                stats.dense_component_memory += col.Capacity();
                dense_used += col.Size();
            }
        }
        for (const auto& bs : enable_bitsets_) {
            if (!bs) continue;
            meta_reserved += bs->MemoryBytes();
            meta_used += bs->UsedMemoryBytes();
        }
        for (const auto& tr : change_trackers_) {
            if (!tr) continue;
            meta_reserved += tr->MemoryBytes();
            meta_used += tr->UsedMemoryBytes();
        }
        stats.archetype_metadata_memory = meta_reserved;
        used += dense_used + (std::min)(meta_used, meta_reserved);

        // 3. Sparse component storages
        std::size_t sparse_used = 0;
        for (std::size_t cid = 0; cid < sparse_storages_.size(); ++cid) {
            const auto& s = sparse_storages_[cid];
            if (!s) continue;
            const std::size_t mem = s->MemoryBytes();
            stats.sparse_component_memory += mem;
            const std::size_t elem_size =
                cid < component_infos_.size() ? component_infos_[cid].size : 0;
            const std::size_t sparse_slot_bytes =
                IsSparseTagId(static_cast<ComponentTypeId>(cid)) ? sizeof(std::uint32_t)
                                                                 : sizeof(std::uint64_t);
            const std::size_t live =
                s->Size() * (elem_size + sizeof(EntityId) + sparse_slot_bytes);
            sparse_used += (std::min)(live, mem);
        }
        used += sparse_used;

        // 4. Query cache
        std::size_t qcache_reserved = 0;
        std::size_t qcache_used = 0;
        if (query_cache_ready_.load(std::memory_order_acquire) && query_cache_) {
            std::shared_lock<std::shared_mutex> lock(query_cache_->mutex);
            qcache_reserved += sizeof(QueryCache) +
                               query_cache_->columns.capacity() * sizeof(std::vector<std::int16_t>);
            qcache_used += sizeof(QueryCache) +
                           query_cache_->columns.size() * sizeof(std::vector<std::int16_t>);
            for (const auto& row : query_cache_->columns) {
                qcache_reserved += row.capacity() * sizeof(std::int16_t);
                qcache_used += row.size() * sizeof(std::int16_t);
            }
            for (const auto& plan : query_cache_->plans) {
                qcache_reserved += sizeof(QueryCache::Plan) +
                                   plan.dense_required.capacity() * sizeof(ComponentTypeId) +
                                   plan.dense_excluded.capacity() * sizeof(ComponentTypeId) +
                                   plan.dense_any_groups.capacity() * sizeof(std::vector<ComponentTypeId>) +
                                   plan.matches.capacity() * sizeof(std::uint8_t) +
                                   plan.matched_aids.capacity() * sizeof(std::size_t);
                qcache_used += sizeof(QueryCache::Plan) +
                               plan.dense_required.size() * sizeof(ComponentTypeId) +
                               plan.dense_excluded.size() * sizeof(ComponentTypeId) +
                               plan.dense_any_groups.size() * sizeof(std::vector<ComponentTypeId>) +
                               plan.matches.size() * sizeof(std::uint8_t) +
                               plan.matched_aids.size() * sizeof(std::size_t);
                for (const auto& grp : plan.dense_any_groups) {
                    qcache_reserved += grp.capacity() * sizeof(ComponentTypeId);
                    qcache_used += grp.size() * sizeof(ComponentTypeId);
                }
            }
        }
        stats.query_cache_memory = qcache_reserved;
        used += (std::min)(qcache_used, qcache_reserved);

        // 5. Event bus & deferred event queues
        std::size_t event_reserved = bus_ ? bus_->MemoryBytes() : 0;
        std::size_t event_used = bus_ ? bus_->UsedMemoryBytes() : 0;
        {
            std::lock_guard<std::mutex> lock(deferred_events_mutex_);
            event_reserved += deferred_events_.bucket_count() * sizeof(void*);
            for (const auto& [_, q] : deferred_events_) {
                if (!q) continue;
                event_reserved += q->MemoryBytes();
                event_used += q->UsedMemoryBytes();
            }
        }
        stats.event_memory = event_reserved;
        used += (std::min)(event_used, event_reserved);

        stats.reserved_memory = stats.TotalCategoryBytes();
        stats.used_memory = (std::min)(used, stats.reserved_memory);
        stats.unused_capacity = stats.reserved_memory - stats.used_memory;

        if (const auto* tracker =
                dynamic_cast<const TrackingMemoryResource*>(config_.memory_resource)) {
            stats.active_allocations = tracker->ActiveAllocations();
            stats.total_allocations = tracker->TotalAllocations();
        }
        return stats;
    }

    ValidationReport Validate() const;
    ValidationReport ValidateEntity(Entity e) const;
    template<typename T>
    ValidationReport ValidateStorage() const;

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
        const std::size_t aid = EmptyArchetypeId();
        Archetype& empty = *archetypes_[aid];
        const std::size_t row = empty.entities.size();
        if (!free_list_.empty()) {
            const EntityId index = free_list_.back();
            const Entity entity(index, records_[index].entity.GetGeneration());
            empty.entities.push_back(index);
            free_list_.pop_back();
            records_[index] = EntityRecord{entity, static_cast<std::uint32_t>(aid),
                                           static_cast<std::uint32_t>(row)};
            ++alive_count_;
            ++versions_.structural;
            return entity;
        }

        const std::size_t size = records_.size();
        if (size > (std::numeric_limits<EntityId>::max)() || size == records_.max_size()) [[unlikely]] {
            throw EkitException("ekit: entity slots exhausted.");
        }
        const Entity entity(static_cast<EntityId>(size), 1);
        const std::size_t prev_mask_size = entity_sparse_mask_.size();
        try {
            records_.push_back(EntityRecord{entity, static_cast<std::uint32_t>(aid),
                                            static_cast<std::uint32_t>(row)});
            if (sparse_words_ == 1) {
                entity_sparse_mask_.push_back(0);
            } else if (sparse_words_ > 1) [[unlikely]] {
                entity_sparse_mask_.resize(SparseMaskSize(size + 1, sparse_words_), 0);
            }
            empty.entities.push_back(entity.GetIndex());
        } catch (...) {
            records_.resize(size);
            entity_sparse_mask_.resize(prev_mask_size);
            throw;
        }
        ++alive_count_;
        ++versions_.structural;
        return entity;
    }

    // Creates `out.size()` entities in one reservation pass directly into the
    // empty archetype. Strong exception safety: if allocation fails, no entity
    // is created.
    void CreateMany(std::span<Entity> out) {
        RequireStructuralAccess();
        const std::size_t count = out.size();
        if (count == 0) {
            return;
        }
        const auto aid = EmptyArchetypeId();
        AllocateEntitySlots(aid, out);
    }

    std::vector<Entity> CreateMany(std::size_t count) {
        std::vector<Entity> result(count);
        CreateMany(std::span<Entity>(result));
        return result;
    }

    // Creates one entity and initializes all supplied components in a single
    // dense archetype placement (no intermediate migrations).
    template<typename... Ts>
    Entity CreateWith(Ts&&... components) {
        static_assert(sizeof...(Ts) > 0, "ekit: CreateWith requires at least one component.");
        static_assert((IsComponent<std::decay_t<Ts>>::value && ...),
                      "ekit: every type passed to CreateWith must be declared as a component.");
        static_assert(detail::AreDistinct<std::decay_t<Ts>...>::value,
                      "ekit: CreateWith cannot accept duplicate component types.");
        RequireStructuralAccess();

        const std::array<ComponentTypeId, sizeof...(Ts)> ids = {
            GetComponentTypeId<std::decay_t<Ts>>()...
        };
        transition_scratch_.clear();
        for (ComponentTypeId id : ids) {
            if (!IsSparseId(id)) {
                transition_scratch_.push_back(id);
            }
        }
        std::sort(transition_scratch_.begin(), transition_scratch_.end());
        const std::size_t target_aid =
            transition_scratch_.empty() ? EmptyArchetypeId() : GetOrCreateArchetype(transition_scratch_);

        std::array<Entity, 1> slot_buf{Entity::Null};
        AllocateEntitySlots(target_aid, slot_buf);
        const Entity entity = slot_buf[0];

        const EntityId index = entity.GetIndex();
        Archetype& target = *archetypes_[target_aid];
        const std::size_t row = records_[index].row;

        std::array<ComponentTypeId, sizeof...(Ts)> added_sparse{};
        std::size_t added_sparse_count = 0;
        try {
            std::size_t arg_idx = 0;
            auto install = [&](auto&& value) {
                using Comp = std::decay_t<decltype(value)>;
                const ComponentTypeId id = ids[arg_idx++];
                if (IsSparseId(id)) {
                    SparseStorageAt<Comp>(id).Emplace(entity, std::forward<decltype(value)>(value));
                    SetSparseBit(index, id);
                    added_sparse[added_sparse_count++] = id;
                } else {
                    const std::size_t col = static_cast<std::size_t>(target.ColumnIndex(id));
                    Comp tmp(std::forward<decltype(value)>(value));
                    target.Write<Comp>(col, row, tmp);
                }
            };
            (install(std::forward<Ts>(components)), ...);
        } catch (...) {
            for (std::size_t i = 0; i < added_sparse_count; ++i) {
                const ComponentTypeId sid = added_sparse[i];
                sparse_storages_[sid]->TryRemove(index);
                ClearSparseBit(index, sid);
            }
            EraseFromArchetype(target_aid, row);
            const auto generation = static_cast<EntityGeneration>(entity.GetGeneration() + 1);
            records_[index].entity = Entity(0, generation);
            --alive_count_;
            if (generation != 0) {
                free_list_.push_back(index);
            }
            throw;
        }

        for (ComponentTypeId id : ids) {
            if (IsEnableableId(id)) {
                InitEnableableOnInsert(id, index);
            }
            if (has_change_trackers_) [[unlikely]] {
                RecordComponentChange(id, index, target_aid);
            }
            if (has_construct_signals_) [[unlikely]] {
                Notify(construct_signals_, id, entity);
            }
        }
        return entity;
    }

    // Batch-creates `out.size()` entities directly into the target dense
    // archetype, default-initializes all Ts..., and invokes `init` per entity.
    template<typename... Ts, typename F>
    void CreateManyWith(std::span<Entity> out, F&& init) {
        static_assert(sizeof...(Ts) > 0, "ekit: CreateManyWith requires at least one component.");
        static_assert((IsComponent<std::remove_cvref_t<Ts>>::value && ...),
                      "ekit: every type passed to CreateManyWith must be declared as a component.");
        static_assert(detail::AreDistinct<std::remove_cvref_t<Ts>...>::value,
                      "ekit: CreateManyWith cannot accept duplicate component types.");
        static_assert((std::is_default_constructible_v<std::remove_cvref_t<Ts>> && ...),
                      "ekit: CreateManyWith requires default-constructible components.");
        RequireStructuralAccess();

        const std::array<ComponentTypeId, sizeof...(Ts)> ids = {
            GetComponentTypeId<std::remove_cvref_t<Ts>>()...
        };
        std::vector<ComponentTypeId> dense_ids;
        dense_ids.reserve(sizeof...(Ts));
        for (ComponentTypeId id : ids) {
            if (!IsSparseId(id)) {
                dense_ids.push_back(id);
            }
        }
        std::sort(dense_ids.begin(), dense_ids.end());
        const std::size_t target_aid =
            dense_ids.empty() ? EmptyArchetypeId() : GetOrCreateArchetype(dense_ids);

        const std::size_t count = out.size();
        if (count == 0) {
            return;
        }

        const std::size_t reused = (std::min)(count, free_list_.size());
        const std::size_t new_entity_capacity = records_.size() + (count - reused);
        auto reserve_sparse = [&]<typename Comp>(std::type_identity<Comp>) {
            const ComponentTypeId id = GetComponentTypeId<Comp>();
            if (IsSparseId(id)) {
                auto& storage = SparseStorageAt<Comp>(id);
                storage.Reserve(storage.Size() + count, new_entity_capacity);
            }
        };
        (reserve_sparse(std::type_identity<std::remove_cvref_t<Ts>>{}), ...);

        const std::size_t start_row = archetypes_[target_aid]->RowCount();
        AllocateEntitySlots(target_aid, out);
        Archetype& target = *archetypes_[target_aid];

        auto get_col = [&]<typename Comp>(std::type_identity<Comp>) -> std::ptrdiff_t {
            const ComponentTypeId id = GetComponentTypeId<Comp>();
            return IsSparseId(id) ? -1 : target.ColumnIndex(id);
        };
        const std::array<std::ptrdiff_t, sizeof...(Ts)> dense_cols = {
            get_col(std::type_identity<std::remove_cvref_t<Ts>>{})...
        };

        for (std::size_t i = 0; i < count; ++i) {
            const Entity e = out[i];
            const EntityId index = e.GetIndex();
            const std::size_t row = start_row + i;

            std::size_t k = 0;
            auto init_comp = [&]<typename Comp>(std::type_identity<Comp>) -> Comp& {
                const std::size_t slot = k++;
                const ComponentTypeId id = ids[slot];
                if (dense_cols[slot] < 0) {
                    Comp& ref = SparseStorageAt<Comp>(id).Emplace(e);
                    SetSparseBit(index, id);
                    return ref;
                }
                Comp* ptr = target.Column<Comp>(static_cast<std::size_t>(dense_cols[slot])) + row;
                *ptr = Comp{};
                return *ptr;
            };

            auto refs = std::tuple<std::remove_cvref_t<Ts>&...>{
                init_comp(std::type_identity<std::remove_cvref_t<Ts>>{})...
            };

            std::apply([&](auto&... args) {
                if constexpr (std::is_invocable_v<F&, Entity, std::remove_cvref_t<Ts>&...>) {
                    init(e, args...);
                } else if constexpr (std::is_invocable_v<F&, std::remove_cvref_t<Ts>&...>) {
                    init(args...);
                } else {
                    static_assert(detail::AlwaysFalse<F>::value,
                                  "ekit: CreateManyWith initializer must accept (Entity, Ts&...) or (Ts&...).");
                }
            }, refs);

            for (ComponentTypeId id : ids) {
                if (IsEnableableId(id)) {
                    InitEnableableOnInsert(id, index);
                }
                if (has_change_trackers_) [[unlikely]] {
                    RecordComponentChange(id, index, target_aid);
                }
                if (has_construct_signals_) [[unlikely]] {
                    Notify(construct_signals_, id, e);
                }
            }
        }
    }

    template<typename... Ts, typename F>
    std::vector<Entity> CreateManyWith(std::size_t count, F&& init) {
        std::vector<Entity> result(count);
        CreateManyWith<Ts...>(std::span<Entity>(result), std::forward<F>(init));
        return result;
    }

    template<typename... Ts>
    std::vector<Entity> CreateManyWith(std::size_t count) {
        return CreateManyWith<Ts...>(count, [](std::remove_cvref_t<Ts>&...) {});
    }

    Entity Create(std::string_view name) {
        const bool reused = !free_list_.empty();
        const Entity e = Create();
        try {
            SetName(e, name);
        } catch (...) {
            const EntityId idx = e.GetIndex();
            EraseFromArchetype(empty_archetype_id_, records_[idx].row);
            if (reused) {
                records_[idx].entity = Entity(0, e.GetGeneration());
                free_list_.push_back(idx); // Create just popped this slot
            } else {
                records_.pop_back();
                if (sparse_words_ != 0) {
                    entity_sparse_mask_.resize(entity_sparse_mask_.size() - sparse_words_);
                }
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
        const EntityId index = e.GetIndex();
        if (has_destroy_signals_ && bus_->HasDestroyListeners()) [[unlikely]] {
            NotifyDestroy(e);
        }

        const std::size_t aid = records_[index].archetype;
        if (has_change_trackers_) [[unlikely]] {
            for (ComponentTypeId id : archetypes_[aid]->types) {
                RecordComponentRemoval(id, e);
            }
            ForEachSparseId<false>(index, [&](ComponentTypeId id) {
                RecordComponentRemoval(id, e);
            });
        }
        if (has_enableable_components_) [[unlikely]] {
            for (ComponentTypeId id : archetypes_[aid]->types) {
                ClearEnableableOnRemove(id, index);
            }
            ForEachSparseId<false>(index, [&](ComponentTypeId id) {
                ClearEnableableOnRemove(id, index);
            });
        }

        // A throwing sparse move must not leave an alive entity without a row.
        if (sparse_words_ != 0) {
            ForEachSparseId<true>(index, [&](ComponentTypeId id) {
                sparse_storages_[id]->TryRemove(index);
            });
        }

        if (!entity_to_name_.empty()) {
            if (auto it = entity_to_name_.find(index); it != entity_to_name_.end()) {
                name_to_entity_.erase(it->second);
                entity_to_name_.erase(it);
            }
        }

        EraseFromArchetype(records_[index].archetype, records_[index].row);

        const auto generation = static_cast<EntityGeneration>(e.GetGeneration() + 1);
        // Keep the next generation for reuse, but clear the index in the stored
        // handle so no handle for this slot can compare equal while it is dead.
        records_[index].entity = Entity(0, generation);
        --alive_count_;
        ++versions_.structural;
        if (generation != 0) {
            free_list_.push_back(index);
        }
    }

    void DestroyMany(std::span<const Entity> targets) {
        RequireStructuralAccess();
        if (targets.empty()) {
            return;
        }
        free_list_.reserve(free_list_.size() + (std::min)(targets.size(), alive_count_));
        for (Entity e : targets) {
            Destroy(e);
        }
    }

    bool IsAlive(Entity e) const noexcept {
        const EntityId idx = e.GetIndex();
        return idx != 0 && idx < records_.size() && records_[idx].entity == e;
    }

    std::size_t GetAliveEntityCount() const noexcept {
        return alive_count_;
    }

    Entity GetEntity(EntityId index) const noexcept {
        if (index < records_.size()) {
            const Entity e = records_[index].entity;
            if (e.GetIndex() != 0) return e;
        }
        return Entity::Null;
    }

    template<typename F>
    void ForEachEntity(F&& f) const {
        VisitGuard guard(*this);
        for (std::size_t i = 1; i < records_.size(); ++i) {
            const Entity e = records_[i].entity;
            if (e.GetIndex() != 0) {
                f(e);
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

    // Clears the entity's name from both name lookup maps. Safe no-op if dead or unnamed.
    bool ClearName(Entity e) {
        if (!IsAlive(e)) {
            return false;
        }
        if (auto it = entity_to_name_.find(e.GetIndex()); it != entity_to_name_.end()) {
            name_to_entity_.erase(it->second);
            entity_to_name_.erase(it);
            return true;
        }
        return false;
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

    // Adds multiple components to an existing entity in a single dense
    // archetype transition.
    template<typename... Ts>
    std::tuple<std::decay_t<Ts>&...> AddRange(Entity e, Ts&&... components) {
        static_assert(sizeof...(Ts) > 0, "ekit: AddRange requires at least one component.");
        static_assert((IsComponent<std::decay_t<Ts>>::value && ...),
                      "ekit: every type passed to AddRange must be declared as a component.");
        static_assert(detail::AreDistinct<std::decay_t<Ts>...>::value,
                      "ekit: AddRange cannot accept duplicate component types.");
        RequireAlive(e);
        RequireStructuralAccess();

        const EntityId index = e.GetIndex();
        const std::array<ComponentTypeId, sizeof...(Ts)> ids = {
            GetComponentTypeId<std::decay_t<Ts>>()...
        };
        for (ComponentTypeId id : ids) {
            if (HasId(index, id)) {
                throw EkitException("ekit: component already present on this entity.");
            }
        }

        std::array<ComponentTypeId, sizeof...(Ts)> added_sparse{};
        std::size_t added_sparse_count = 0;
        std::array<ComponentTypeId, sizeof...(Ts)> new_dense_ids{};
        std::size_t new_dense_count = 0;

        auto values = std::tuple<std::decay_t<Ts>...>(std::forward<Ts>(components)...);

        try {
            std::size_t k = 0;
            std::apply([&](auto&... val) {
                auto handle = [&](auto& v) {
                    using Comp = std::decay_t<decltype(v)>;
                    const ComponentTypeId id = ids[k++];
                    if (IsSparseId(id)) {
                        SparseStorageAt<Comp>(id).Emplace(e, std::move(v));
                        SetSparseBit(index, id);
                        added_sparse[added_sparse_count++] = id;
                    } else {
                        new_dense_ids[new_dense_count++] = id;
                    }
                };
                (handle(val), ...);
            }, values);

            if (new_dense_count != 0) {
                const std::size_t from_aid = records_[index].archetype;
                const std::size_t from_row = records_[index].row;
                Archetype& from = *archetypes_[from_aid];

                transition_scratch_.assign(from.types.begin(), from.types.end());
                transition_scratch_.insert(transition_scratch_.end(),
                                           new_dense_ids.begin(),
                                           new_dense_ids.begin() + new_dense_count);
                std::sort(transition_scratch_.begin(), transition_scratch_.end());
                const std::size_t to_aid = GetOrCreateArchetype(transition_scratch_);
                Archetype& to = *archetypes_[to_aid];

                if (has_change_trackers_) [[unlikely]] {
                    RecordCarriedArchetypeChanges(from, to_aid, index);
                }
                PushArchetypeRowUninitialized(to_aid, index);
                const std::size_t to_row = to.RowCount() - 1;
                for (std::size_t col = 0; col < from.types.size(); ++col) {
                    const std::size_t sz = from.sizes[col];
                    if (sz == 0) continue;
                    const std::ptrdiff_t dst = to.ColumnIndex(from.types[col]);
                    detail::CopyBytesFast(
                        to.columns[static_cast<std::size_t>(dst)].Data() + to_row * sz,
                        from.columns[col].Data() + from_row * sz,
                        sz);
                }

                std::size_t wk = 0;
                std::apply([&](const auto&... val) {
                    auto write_dense = [&](const auto& v) {
                        using Comp = std::decay_t<decltype(v)>;
                        const ComponentTypeId id = ids[wk++];
                        if constexpr (std::is_trivially_copyable_v<Comp> && !StableSparse<Comp>::value) {
                            if (!IsSparseId(id) && !IsTagId(id)) {
                                const std::size_t dst = static_cast<std::size_t>(to.ColumnIndex(id));
                                to.Write<Comp>(dst, to_row, v);
                            }
                        }
                    };
                    (write_dense(val), ...);
                }, values);

                EraseFromArchetype(from_aid, from_row);
                records_[index].archetype = static_cast<std::uint32_t>(to_aid);
                records_[index].row = static_cast<std::uint32_t>(to_row);
            }
        } catch (...) {
            for (std::size_t i = 0; i < added_sparse_count; ++i) {
                const ComponentTypeId sid = added_sparse[i];
                sparse_storages_[sid]->TryRemove(index);
                ClearSparseBit(index, sid);
            }
            throw;
        }

        ++versions_.structural;
        const std::size_t cur_aid = records_[index].archetype;
        for (ComponentTypeId id : ids) {
            if (IsEnableableId(id)) {
                InitEnableableOnInsert(id, index);
            }
            if (has_change_trackers_) [[unlikely]] {
                RecordComponentChange(id, index, cur_aid);
            }
            if (has_construct_signals_) [[unlikely]] {
                Notify(construct_signals_, id, e);
            }
        }

        auto get_ref = [&]<typename Comp>(std::type_identity<Comp>) -> Comp& {
            return Get<Comp>(e);
        };
        return std::tuple<std::decay_t<Ts>&...>{get_ref(std::type_identity<std::decay_t<Ts>>{})...};
    }

    // Removes multiple components from an entity in a single dense archetype
    // transition. Returns the number of components that were present and removed.
    template<typename... Ts>
    std::size_t RemoveRange(Entity e) {
        static_assert(sizeof...(Ts) > 0, "ekit: RemoveRange requires at least one component.");
        static_assert((IsComponent<std::remove_cvref_t<Ts>>::value && ...),
                      "ekit: every type passed to RemoveRange must be declared as a component.");
        static_assert(detail::AreDistinct<std::remove_cvref_t<Ts>...>::value,
                      "ekit: RemoveRange cannot accept duplicate component types.");
        if (!IsAlive(e)) {
            return 0;
        }
        const std::array<ComponentTypeId, sizeof...(Ts)> ids = {
            GetComponentTypeId<std::remove_cvref_t<Ts>>()...
        };
        RequireStructuralAccess();

        const EntityId index = e.GetIndex();
        std::array<ComponentTypeId, sizeof...(Ts)> present_dense{};
        std::size_t present_dense_count = 0;
        std::array<ComponentTypeId, sizeof...(Ts)> present_sparse{};
        std::size_t present_sparse_count = 0;
        for (ComponentTypeId id : ids) {
            if (!HasId(index, id)) continue;
            if (IsSparseId(id)) present_sparse[present_sparse_count++] = id;
            else present_dense[present_dense_count++] = id;
        }
        const std::size_t total_removed = present_dense_count + present_sparse_count;
        if (total_removed == 0) {
            return 0;
        }

        // Notify destroy observers while every component on the entity is still readable.
        if (has_destroy_signals_) [[unlikely]] {
            for (ComponentTypeId id : ids) {
                if (HasId(index, id) && destroy_signals_.Has(id)) {
                    Notify(destroy_signals_, id, e);
                }
            }
        }

        for (std::size_t i = 0; i < present_sparse_count; ++i) {
            const ComponentTypeId id = present_sparse[i];
            if (has_change_trackers_) [[unlikely]] RecordComponentRemoval(id, e);
            if (has_enableable_components_) [[unlikely]] ClearEnableableOnRemove(id, index);
            sparse_storages_[id]->TryRemove(index);
            ClearSparseBit(index, id);
        }

        if (present_dense_count != 0) {
            if (has_change_trackers_ || has_enableable_components_) [[unlikely]] {
                for (std::size_t i = 0; i < present_dense_count; ++i) {
                    RecordComponentRemoval(present_dense[i], e);
                    ClearEnableableOnRemove(present_dense[i], index);
                }
            }
            const std::size_t from_aid = records_[index].archetype;
            const std::size_t from_row = records_[index].row;
            Archetype& from = *archetypes_[from_aid];

            transition_scratch_.clear();
            for (ComponentTypeId t : from.types) {
                if (std::find(present_dense.begin(), present_dense.begin() + present_dense_count, t) ==
                    present_dense.begin() + present_dense_count) {
                    transition_scratch_.push_back(t);
                }
            }
            const std::size_t to_aid = GetOrCreateArchetype(transition_scratch_);
            Archetype& to = *archetypes_[to_aid];

            if (has_change_trackers_) [[unlikely]] {
                RecordCarriedArchetypeChanges(to, to_aid, index);
            }
            PushArchetypeRowUninitialized(to_aid, index);
            const std::size_t to_row = to.RowCount() - 1;
            for (std::size_t col = 0; col < to.types.size(); ++col) {
                const std::size_t sz = to.sizes[col];
                if (sz == 0) continue;
                const std::ptrdiff_t src = from.ColumnIndex(to.types[col]);
                detail::CopyBytesFast(
                    to.columns[col].Data() + to_row * sz,
                    from.columns[static_cast<std::size_t>(src)].Data() + from_row * sz,
                    sz);
            }
            EraseFromArchetype(from_aid, from_row);
            records_[index].archetype = static_cast<std::uint32_t>(to_aid);
            records_[index].row = static_cast<std::uint32_t>(to_row);
        }

        ++versions_.structural;
        return total_removed;
    }

    template<typename T, typename... Args>
    T& Set(Entity e, Args&&... args) {
        RequireAlive(e);
        const ComponentTypeId id = GetComponentTypeId<T>();
        const StorageKind kind = component_kinds_[id];
        if constexpr (std::is_trivially_copyable_v<T> && !StableSparse<T>::value) {
            if (kind == StorageKind::Dense) {
                const EntityRecord& rec = records_[e.GetIndex()];
                std::byte* ptr = dense_column_ptrs_[id][rec.archetype];
                if (ptr != nullptr) {
                    T value{std::forward<Args>(args)...};
                    std::byte* dst = ptr + static_cast<std::size_t>(rec.row) * sizeof(T);
                    std::memcpy(dst, &value, sizeof(T));
                    if (has_change_trackers_) [[unlikely]] {
                        RecordComponentChange(id, e.GetIndex(), rec.archetype);
                    }
                    if (has_update_signals_) [[unlikely]] {
                        Notify(update_signals_, id, e);
                    }
                    return *reinterpret_cast<T*>(dst);
                }
                return Insert<T>(e, id, std::forward<Args>(args)...);
            }
        }
        if (kind == StorageKind::Sparse) {
            auto& storage = SparseStorageAt<T>(id);
            if (T* existing = storage.TryGet(e)) {
                if constexpr (std::is_move_assignable_v<T>) {
                    *existing = T(std::forward<Args>(args)...);
                } else {
                    static_assert(std::is_move_assignable_v<T>,
                                  "ekit: Set and AddOrReplace need assignment. Use Add and Patch for immovable components.");
                }
                if (has_change_trackers_) [[unlikely]] {
                    RecordComponentChange(id, e.GetIndex(), records_[e.GetIndex()].archetype);
                }
                if (has_update_signals_) [[unlikely]] {
                    Notify(update_signals_, id, e);
                }
                return *existing;
            }
            return Insert<T>(e, id, std::forward<Args>(args)...);
        }
        throw EkitException("ekit: zero-size tag has no component data; use AddTag<T>(entity).");
    }

    template<typename T, typename... Args>
    T& AddOrReplace(Entity e, Args&&... args) {
        return Set<T>(e, std::forward<Args>(args)...);
    }

    template<typename T>
    bool Has(Entity e) const {
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = ComponentTypeIdOf<Raw>();
        if (id < component_kinds_.size()) [[likely]] {
            const StorageKind kind = component_kinds_[id];
            if (kind == StorageKind::Sparse) {
                return SparseStorageAt<Raw>(id).Contains(e);
            }
            if (kind == StorageKind::Dense) {
                const EntityId idx = e.GetIndex();
                if (idx == 0 || idx >= records_.size()) return false;
                const EntityRecord& rec = records_[idx];
                return rec.entity == e && dense_column_ptrs_[id][rec.archetype] != nullptr;
            }
            if (kind == StorageKind::Tag) {
                const EntityId idx = e.GetIndex();
                if (idx == 0 || idx >= records_.size()) return false;
                const EntityRecord& rec = records_[idx];
                return rec.entity == e && archetypes_[rec.archetype]->ColumnIndex(id) >= 0;
            }
            if (kind == StorageKind::SparseTag) {
                const EntityId idx = e.GetIndex();
                if (idx == 0 || idx >= records_.size()) return false;
                if (records_[idx].entity != e) return false;
                const auto word = static_cast<std::size_t>(idx) * sparse_words_ + id / 64;
                return (entity_sparse_mask_[word] & (std::uint64_t{1} << (id % 64))) != 0;
            }
        }
        if (!IsAlive(e)) {
            return false;
        }
        ThrowUnregistered(ComponentNameOf<Raw>());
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
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = ComponentTypeIdOf<Raw>();
        if (id < component_kinds_.size()) [[likely]] {
            const StorageKind kind = component_kinds_[id];
            if (kind == StorageKind::Dense) {
                const EntityId idx = e.GetIndex();
                if (idx != 0 && idx < records_.size()) [[likely]] {
                    const EntityRecord& rec = records_[idx];
                    if (rec.entity == e) [[likely]] {
                        std::byte* ptr = dense_column_ptrs_[id][rec.archetype];
                        if (ptr != nullptr) [[likely]] {
                            return reinterpret_cast<T*>(ptr)[rec.row];
                        }
                        ThrowComponentNotPresent();
                    }
                }
                ThrowDeadEntity();
            }
            if (kind == StorageKind::Sparse) {
                if (auto* ptr = SparseStorageAt<T>(id).TryGet(e)) [[likely]] {
                    return *ptr;
                }
                RequireAlive(e);
                ThrowComponentNotPresent();
            }
            if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
                RequireAlive(e);
                ThrowTagNoData();
            }
        }
        RequireAlive(e);
        ThrowUnregistered(ComponentNameOf<Raw>());
    }

    template<typename T>
    const T& Get(Entity e) const {
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = ComponentTypeIdOf<Raw>();
        if (id < component_kinds_.size()) [[likely]] {
            const StorageKind kind = component_kinds_[id];
            if (kind == StorageKind::Dense) {
                const EntityId idx = e.GetIndex();
                if (idx != 0 && idx < records_.size()) [[likely]] {
                    const EntityRecord& rec = records_[idx];
                    if (rec.entity == e) [[likely]] {
                        const std::byte* ptr = dense_column_ptrs_[id][rec.archetype];
                        if (ptr != nullptr) [[likely]] {
                            return reinterpret_cast<const T*>(ptr)[rec.row];
                        }
                        ThrowComponentNotPresent();
                    }
                }
                ThrowDeadEntity();
            }
            if (kind == StorageKind::Sparse) {
                if (const auto* ptr = SparseStorageAt<Raw>(id).TryGet(e)) [[likely]] {
                    return *ptr;
                }
                RequireAlive(e);
                ThrowComponentNotPresent();
            }
            if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
                RequireAlive(e);
                ThrowTagNoData();
            }
        }
        RequireAlive(e);
        ThrowUnregistered(ComponentNameOf<Raw>());
    }

    template<typename T>
    T* TryGet(Entity e) {
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = ComponentTypeIdOf<Raw>();
        if (id < component_kinds_.size()) [[likely]] {
            const StorageKind kind = component_kinds_[id];
            if (kind == StorageKind::Dense) {
                const EntityId idx = e.GetIndex();
                if (idx == 0 || idx >= records_.size()) return nullptr;
                const EntityRecord& rec = records_[idx];
                if (rec.entity != e) return nullptr;
                std::byte* ptr = dense_column_ptrs_[id][rec.archetype];
                return ptr != nullptr ? reinterpret_cast<T*>(ptr) + rec.row : nullptr;
            }
            if (kind == StorageKind::Sparse) {
                return SparseStorageAt<T>(id).TryGet(e);
            }
            if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
                if (!IsAlive(e)) return nullptr;
                ThrowTagNoData();
            }
        }
        if (!IsAlive(e)) return nullptr;
        ThrowUnregistered(ComponentNameOf<Raw>());
    }

    template<typename T>
    const T* TryGet(Entity e) const {
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = ComponentTypeIdOf<Raw>();
        if (id < component_kinds_.size()) [[likely]] {
            const StorageKind kind = component_kinds_[id];
            if (kind == StorageKind::Dense) {
                const EntityId idx = e.GetIndex();
                if (idx == 0 || idx >= records_.size()) return nullptr;
                const EntityRecord& rec = records_[idx];
                if (rec.entity != e) return nullptr;
                const std::byte* ptr = dense_column_ptrs_[id][rec.archetype];
                return ptr != nullptr ? reinterpret_cast<const T*>(ptr) + rec.row : nullptr;
            }
            if (kind == StorageKind::Sparse) {
                return SparseStorageAt<Raw>(id).TryGet(e);
            }
            if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
                if (!IsAlive(e)) return nullptr;
                ThrowTagNoData();
            }
        }
        if (!IsAlive(e)) return nullptr;
        ThrowUnregistered(ComponentNameOf<Raw>());
    }

    // Unity DOTS-style cached component lookup handle (validates registration
    // and rejects tags once at creation time).
    template<typename T>
    ComponentLookup<T> GetComponentLookup() {
        using Raw = std::remove_const_t<T>;
        static_assert(std::is_same_v<Raw, std::remove_cvref_t<T>>,
                      "ekit: GetComponentLookup<T> requires an unqualified or const component type.");
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = GetComponentTypeId<Raw>();
        const StorageKind kind = component_kinds_[id];
        if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
            ThrowTagNoData();
        }
        if (kind == StorageKind::Sparse) {
            return ComponentLookup<T>(this, id, &SparseStorageAt<T>(id));
        }
        return ComponentLookup<T>(this, id, nullptr);
    }

    template<typename T>
    ComponentLookup<const std::remove_const_t<T>> GetComponentLookup() const {
        using Raw = std::remove_const_t<T>;
        static_assert(std::is_same_v<Raw, std::remove_cvref_t<T>>,
                      "ekit: GetComponentLookup<T> requires an unqualified or const component type.");
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        const ComponentTypeId id = GetComponentTypeId<Raw>();
        const StorageKind kind = component_kinds_[id];
        if (kind == StorageKind::Tag || kind == StorageKind::SparseTag) {
            ThrowTagNoData();
        }
        if (kind == StorageKind::Sparse) {
            return ComponentLookup<const Raw>(this, id, &SparseStorageAt<Raw>(id));
        }
        return ComponentLookup<const Raw>(this, id, nullptr);
    }

    template<typename T>
    bool Remove(Entity e) {
        using Raw = std::remove_const_t<T>;
        static_assert(IsComponent<Raw>::value,
                      "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T)'.");
        if (!IsAlive(e)) {
            return false;
        }
        const ComponentTypeId id = GetComponentTypeId<Raw>();
        RequireStructuralAccess();
        const StorageKind kind = component_kinds_[id];
        if (kind == StorageKind::Sparse || kind == StorageKind::SparseTag) {
            const EntityId idx = e.GetIndex();
            if (has_destroy_signals_ && destroy_signals_.Has(id) && HasId(idx, id)) [[unlikely]] {
                Notify(destroy_signals_, id, e);
            }
            if (sparse_storages_[id]->TryRemove(idx)) {
                if (has_change_trackers_) [[unlikely]] {
                    RecordComponentRemoval(id, e);
                }
                if (has_enableable_components_) [[unlikely]] {
                    ClearEnableableOnRemove(id, idx);
                }
                ClearSparseBit(idx, id);
                ++versions_.structural;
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
        const ComponentTypeId id = ComponentTypeIdOf<T>();
        if (has_change_trackers_) [[unlikely]] {
            RecordComponentChange(id, e.GetIndex(), records_[e.GetIndex()].archetype);
        }
        if (has_update_signals_) [[unlikely]] {
            Notify(update_signals_, id, e);
        }
    }

    template<typename T>
    void ClearComponent() {
        if (!IsComponentRegistered<T>()) {
            return;
        }
        const ComponentTypeId id = GetComponentTypeId<T>();
        RequireStructuralAccess();
        if (IsSparseId(id)) {
            auto& storage = *sparse_storages_[id];
            if (has_destroy_signals_ && destroy_signals_.Has(id)) {
                for (auto index : storage.Entities()) {
                    Notify(destroy_signals_, id, records_[index].entity);
                }
            }
            if (has_change_trackers_) {
                for (auto index : storage.Entities()) {
                    RecordComponentRemoval(id, records_[index].entity);
                }
            }
            if (IsEnableableId(id)) {
                enable_bitsets_[id]->Clear();
            }
            // Clear only active holders when coverage is low; otherwise sweep.
            if (sparse_words_ != 0) {
                const std::size_t w = static_cast<std::size_t>(id) / 64;
                const std::uint64_t bit = std::uint64_t{1} << (id % 64);
                const auto& holders = storage.Entities();
                if (holders.size() * 2 < records_.size()) {
                    for (EntityId idx : holders) {
                        entity_sparse_mask_[static_cast<std::size_t>(idx) * sparse_words_ + w] &= ~bit;
                    }
                } else {
                    for (std::size_t i = 0; i < records_.size(); ++i) {
                        entity_sparse_mask_[i * sparse_words_ + w] &= ~bit;
                    }
                }
            }
            storage.Clear();
            ++versions_.structural;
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
            RemoveDense(records_[idx].entity, id);
        }
    }

    void ClearAll() {
        RequireStructuralAccess();
        free_list_.reserve(records_.size() - 1);
        if (has_destroy_signals_ && bus_->HasDestroyListeners()) {
            ForEachEntity([&](Entity e) { NotifyDestroy(e); });
        }
        if (has_change_trackers_) {
            ForEachEntity([&](Entity e) {
                const EntityId idx = e.GetIndex();
                for (ComponentTypeId id : archetypes_[records_[idx].archetype]->types) {
                    RecordComponentRemoval(id, e);
                }
                ForEachSparseId<false>(idx, [&](ComponentTypeId id) {
                    RecordComponentRemoval(id, e);
                });
            });
        }
        if (has_enableable_components_) {
            for (auto& bs : enable_bitsets_) {
                if (bs) bs->Clear();
            }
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
        for (std::size_t i = records_.size() - 1; i > 0; --i) {
            const Entity cur = records_[i].entity;
            auto generation = cur.GetGeneration();
            if (cur.GetIndex() != 0) {
                generation = static_cast<EntityGeneration>(generation + 1);
                records_[i].entity = Entity(0, generation);
            }
            if (generation != 0) {
                free_list_.push_back(static_cast<EntityId>(i));
            }
        }
        alive_count_ = 0;
        name_to_entity_.clear();
        entity_to_name_.clear();
        std::fill(entity_sparse_mask_.begin(), entity_sparse_mask_.end(), 0);
        ++versions_.structural;
    }

    template<typename T>
    void TrimExcess() {
        RequireStructuralAccess();
        const ComponentTypeId id = GetComponentTypeId<T>();
        if (IsSparseId(id)) {
            sparse_storages_[id]->TrimExcess();
            return;
        }
        const bool is_dense = component_kinds_[id] == StorageKind::Dense;
        for (std::size_t aid = 0; aid < archetypes_.size(); ++aid) {
            auto& a = archetypes_[aid];
            const std::ptrdiff_t col = a->ColumnIndex(id);
            if (col >= 0) {
                const auto ucol = static_cast<std::size_t>(col);
                if (a->columns[ucol].TrimExcess() && is_dense) {
                    dense_column_ptrs_[id][aid] = a->columns[ucol].Data();
                }
            }
        }
    }

    void TrimExcess() {
        RequireStructuralAccess();
        for (std::size_t aid = 0; aid < archetypes_.size(); ++aid) {
            ColumnPtrSyncGuard guard{this, aid, !archetypes_[aid]->columns.empty()};
            const bool changed = archetypes_[aid]->TrimExcess();
            guard.armed = false;
            if (changed) {
                SyncArchetypeColumnPtrs(aid);
            }
        }
        for (auto& s : sparse_storages_) {
            if (s) {
                s->TrimExcess();
            }
        }
    }

    template<typename T>
    StorageStatistics GetStorageStatistics() const {
        StorageStatistics stats;
        const ComponentTypeId id = ComponentTypeIdOf<T>();
        if (id == kInvalidComponentTypeId || id >= component_kinds_.size() ||
            component_kinds_[id] == StorageKind::Unregistered) {
            return stats;
        }
        stats.kind = component_kinds_[id];
        if (IsSparseId(id)) {
            const auto& s = *sparse_storages_[id];
            stats.count = s.Size();
            stats.capacity = s.Capacity();
            stats.memory_bytes = s.MemoryBytes();
            return stats;
        }
        const std::size_t elem_size = component_infos_[id].size;
        for (const auto& a : archetypes_) {
            const std::ptrdiff_t col = a->ColumnIndex(id);
            if (col < 0) continue;
            stats.count += a->RowCount();
            const std::size_t bytes = a->columns[static_cast<std::size_t>(col)].Capacity();
            stats.memory_bytes += bytes;
            if (elem_size != 0) {
                stats.capacity += bytes / elem_size;
            }
        }
        return stats;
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

    template<typename... Ts, typename F>
    void ForEachParallel(ThreadPool& pool, F&& func) const {
        Query<Ts...>().ForEachParallel(pool, std::forward<F>(func));
    }

    template<typename... Ts, typename F>
    void ForEachParallel(ThreadPool& pool, F&& func, ParallelOptions options) {
        Query<Ts...>().ForEachParallel(pool, std::forward<F>(func), options);
    }

    template<typename... Ts, typename F>
    void ForEachParallel(ThreadPool& pool, F&& func, ParallelOptions options) const {
        Query<Ts...>().ForEachParallel(pool, std::forward<F>(func), options);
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

    template<typename... Ts>
    bool Any() const {
        return Query<Ts...>().Any();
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

    template<typename T, typename F>
    ScopedEventSubscription SubscribeScoped(F&& handler) {
        return ScopedEventSubscription(Subscribe<T>(std::forward<F>(handler)));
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

    // Thread-safe deferred event queue: enqueue from any thread, flush on main thread.
    template<typename T, typename... Args>
    void Enqueue(Args&&... args) {
        auto& q = GetOrCreateDeferredQueue<T>();
        q.Enqueue(std::forward<Args>(args)...);
    }

    template<typename T>
    void FlushEvents() {
        const std::size_t event_id = detail::TypeIdOf<T>();
        detail::IDeferredEventQueue* q = nullptr;
        {
            std::lock_guard<std::mutex> lock(deferred_events_mutex_);
            if (auto it = deferred_events_.find(event_id); it != deferred_events_.end()) {
                q = it->second.get();
            }
        }
        if (q) {
            q->Flush(*bus_);
        }
    }

    void FlushAllEvents() {
        std::vector<detail::IDeferredEventQueue*> queues;
        {
            std::lock_guard<std::mutex> lock(deferred_events_mutex_);
            queues.reserve(deferred_events_.size());
            for (auto& [_, q] : deferred_events_) {
                queues.push_back(q.get());
            }
        }
        for (auto* q : queues) {
            q->Flush(*bus_);
        }
    }

    template<typename T>
    std::size_t GetPendingEventCount() const {
        const std::size_t event_id = detail::TypeIdOf<T>();
        std::lock_guard<std::mutex> lock(deferred_events_mutex_);
        if (auto it = deferred_events_.find(event_id); it != deferred_events_.end()) {
            return it->second->Size();
        }
        return 0;
    }

    // Reactive observer builder: world.Observe<T>().OnAdd().OnUpdate().OnRemove()
    template<typename T>
    ObserverBuilder<T> Observe() {
        (void)GetComponentTypeId<T>();
        return ObserverBuilder<T>(*this);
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
    const WorldVersions& Versions() const noexcept { return versions_; }
    std::size_t EntityArchetype(EntityId index) const noexcept { return records_[index].archetype; }
    std::size_t EntityRow(EntityId index) const noexcept { return records_[index].row; }
    Entity EntityAtUnchecked(EntityId index) const noexcept { return records_[index].entity; }
    const std::vector<EntityId>& FreeList() const noexcept { return free_list_; }
    std::size_t EntitySlotCount() const noexcept { return records_.size(); }
    const std::vector<std::vector<std::byte*>>& DenseColumnPtrs() const noexcept {
        return dense_column_ptrs_;
    }

    void ReserveEntities(std::size_t capacity) {
        RequireStructuralAccess();
        if (capacity >= records_.max_size() || capacity > (std::numeric_limits<EntityId>::max)()) {
            throw EkitException("ekit: entity capacity is too large.");
        }
        const auto mask_size = SparseMaskSize(capacity + 1, sparse_words_);
        records_.reserve(capacity + 1);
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
        GetSparseStorage<T>().Reserve(capacity, records_.capacity());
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
        ReserveArchetypeRows(GetOrCreateArchetype(ids), capacity);
    }

    // Whether a given component id uses sparse storage (including SparseTag).
    bool IsSparseId(ComponentTypeId id) const {
        return id < component_kinds_.size() &&
               (component_kinds_[id] == StorageKind::Sparse ||
                component_kinds_[id] == StorageKind::SparseTag);
    }

    bool IsTagId(ComponentTypeId id) const {
        return id < component_kinds_.size() &&
               (component_kinds_[id] == StorageKind::Tag ||
                component_kinds_[id] == StorageKind::SparseTag);
    }

    bool IsSparseTagId(ComponentTypeId id) const {
        return id < component_kinds_.size() && component_kinds_[id] == StorageKind::SparseTag;
    }

    bool IsDenseLayoutId(ComponentTypeId id) const {
        return id < component_kinds_.size() &&
               (component_kinds_[id] == StorageKind::Dense ||
                component_kinds_[id] == StorageKind::Tag);
    }

    bool IsEnableableId(ComponentTypeId id) const {
        return id < enable_bitsets_.size() && enable_bitsets_[id] != nullptr;
    }

    const EnableBitSet* GetEnableBitSet(ComponentTypeId id) const {
        return id < enable_bitsets_.size() ? enable_bitsets_[id].get() : nullptr;
    }

    const ComponentChangeTracker& RequireChangeTracker(ComponentTypeId id, const char* name) const {
        if (id >= change_trackers_.size() || !change_trackers_[id] ||
            !change_trackers_[id]->track_changes) {
            throw EkitException(std::string("ekit: change tracking is not enabled for '") + name +
                                "'. Call world.EnableChangeTracking<" + name + ">() first.");
        }
        return *change_trackers_[id];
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
        // Populated eagerly when the cache snapshot is built so reads are lock-free.
        std::vector<std::vector<std::int16_t>> columns;

        // One plan per distinct (dense required, dense excluded, dense any groups)
        // signature: matches[aid] == 1 when archetype `aid` satisfies the signature,
        // and matched_aids lists all matching archetype ids compactly.
        struct Plan {
            std::vector<ComponentTypeId> dense_required;
            std::vector<ComponentTypeId> dense_excluded;
            std::vector<std::vector<ComponentTypeId>> dense_any_groups;
            std::vector<std::uint8_t> matches;
            std::vector<std::size_t> matched_aids;
        };
        // deque: element addresses stay stable while new plans are appended.
        mutable std::deque<Plan> plans;
        mutable std::shared_mutex mutex;

        const std::vector<std::int16_t>& ColumnIndices(
            ComponentTypeId id, const std::vector<std::unique_ptr<Archetype>>& /*archetypes*/) const {
            return columns[id];
        }

        const Plan& GetPlan(
            std::span<const ComponentTypeId> dense_required,
            std::span<const ComponentTypeId> dense_excluded,
            const std::vector<std::vector<ComponentTypeId>>& dense_any_groups,
            const std::vector<std::unique_ptr<Archetype>>& archetypes) const {
            {
                std::shared_lock<std::shared_mutex> lock(mutex);
                if (const Plan* found = Find(dense_required, dense_excluded, dense_any_groups)) {
                    return *found;
                }
            }
            std::unique_lock<std::shared_mutex> lock(mutex);
            if (const Plan* found = Find(dense_required, dense_excluded, dense_any_groups)) {
                return *found;
            }
            Plan plan;
            plan.dense_required.assign(dense_required.begin(), dense_required.end());
            plan.dense_excluded.assign(dense_excluded.begin(), dense_excluded.end());
            plan.dense_any_groups = dense_any_groups;
            plan.matches.reserve(archetypes.size());
            for (std::size_t aid = 0; aid < archetypes.size(); ++aid) {
                const auto& a = *archetypes[aid];
                bool ok = detail::ArchetypeContainsAll(a, dense_required) &&
                          !detail::ArchetypeContainsAny(a, dense_excluded);
                if (ok) {
                    for (const auto& group : dense_any_groups) {
                        if (!detail::ArchetypeContainsAny(a, group)) {
                            ok = false;
                            break;
                        }
                    }
                }
                plan.matches.push_back(ok ? 1 : 0);
                if (ok) {
                    plan.matched_aids.push_back(aid);
                }
            }
            plans.push_back(std::move(plan));
            return plans.back();
        }

    private:
        const Plan* Find(std::span<const ComponentTypeId> dense_required,
                         std::span<const ComponentTypeId> dense_excluded,
                         const std::vector<std::vector<ComponentTypeId>>& dense_any_groups) const {
            for (const Plan& plan : plans) {
                if (plan.dense_required.size() == dense_required.size() &&
                    plan.dense_excluded.size() == dense_excluded.size() &&
                    plan.dense_any_groups.size() == dense_any_groups.size() &&
                    std::equal(plan.dense_required.begin(), plan.dense_required.end(),
                               dense_required.begin()) &&
                    std::equal(plan.dense_excluded.begin(), plan.dense_excluded.end(),
                               dense_excluded.begin()) &&
                    plan.dense_any_groups == dense_any_groups) {
                    return &plan;
                }
            }
            return nullptr;
        }
    };

    // Returns the shared cache for the current storage version, rebuilding it
    // when archetypes / components changed. Warm reads avoid mutex locking.
    std::shared_ptr<const QueryCache> AcquireQueryCache() const {
        if (!query_cache_ready_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(query_cache_mutex_);
            if (!query_cache_ready_.load(std::memory_order_relaxed)) {
                auto fresh = std::make_shared<QueryCache>();
                fresh->version = storage_version_;
                const std::size_t comp_count = component_infos_.size();
                const std::size_t arch_count = archetypes_.size();
                fresh->columns.resize(comp_count);
                for (std::size_t cid = 0; cid < comp_count; ++cid) {
                    auto& row = fresh->columns[cid];
                    row.resize(arch_count, -1);
                    if (IsDenseLayoutId(static_cast<ComponentTypeId>(cid))) {
                        for (std::size_t aid = 0; aid < arch_count; ++aid) {
                            row[aid] = static_cast<std::int16_t>(
                                archetypes_[aid]->ColumnIndex(static_cast<ComponentTypeId>(cid)));
                        }
                    }
                }
                query_cache_ = std::move(fresh);
                query_cache_ready_.store(true, std::memory_order_release);
            }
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
        static_assert(std::is_invocable_v<Handler&, World&, Entity> ||
                          std::is_invocable_v<Handler&, Entity>,
                      "ekit: lifecycle handlers must accept (World&, Entity) or (Entity).");
        const auto [index, generation] = [&]() {
            if constexpr (std::is_invocable_v<Handler&, World&, Entity>) {
                return bus_->Subscribe(event_id,
                    [this, fn = std::forward<F>(handler)](const void* data) mutable {
                        const auto e = *static_cast<const Entity*>(data);
                        std::invoke(fn, *this, e);
                    });
            } else {
                return bus_->Subscribe(event_id,
                    [fn = std::forward<F>(handler)](const void* data) mutable {
                        const auto e = *static_cast<const Entity*>(data);
                        std::invoke(fn, e);
                    });
            }
        }();
        signals.any_connected = true;
        if (&signals == &construct_signals_) has_construct_signals_ = true;
        else if (&signals == &update_signals_) has_update_signals_ = true;
        else if (&signals == &destroy_signals_) has_destroy_signals_ = true;
        return EventSubscription(bus_, event_id, index, generation);
    }

    void Notify(const Signals& signals, ComponentTypeId id, Entity e) {
        if (!signals.any_connected) [[likely]] return;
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
        for (auto id : archetypes_[records_[index].archetype]->types) {
            Notify(destroy_signals_, id, e);
        }
        ForEachSparseId<false>(index, [&](ComponentTypeId id) { Notify(destroy_signals_, id, e); });
    }

    bool HasId(EntityId index, ComponentTypeId id) const {
        const StorageKind kind = component_kinds_[id];
        if (kind == StorageKind::Dense) {
            return dense_column_ptrs_[id][records_[index].archetype] != nullptr;
        }
        if (kind == StorageKind::Tag) {
            return archetypes_[records_[index].archetype]->ColumnIndex(id) >= 0;
        }
        const auto word = static_cast<std::size_t>(index) * sparse_words_ + id / 64;
        return (entity_sparse_mask_[word] & (std::uint64_t{1} << (id % 64))) != 0;
    }

    template<typename T, typename... Args>
    T& Insert(Entity e, ComponentTypeId id, Args&&... args) {
        RequireStructuralAccess();
        const StorageKind kind = component_kinds_[id];
        if constexpr (std::is_trivially_copyable_v<T> && !StableSparse<T>::value) {
            if (kind == StorageKind::Dense) {
                T& result = AddDense<T>(e, id, std::forward<Args>(args)...);
                if constexpr (IsEnableable<T>::value) {
                    InitEnableableOnInsert(id, e.GetIndex());
                }
                if (has_change_trackers_) [[unlikely]] {
                    RecordComponentChange(id, e.GetIndex(), records_[e.GetIndex()].archetype);
                }
                if (has_construct_signals_) [[unlikely]] {
                    Notify(construct_signals_, id, e);
                }
                return result;
            }
        }
        if (kind == StorageKind::Sparse) {
            const EntityId idx = e.GetIndex();
            T& result = SparseStorageAt<T>(id).Emplace(e, std::forward<Args>(args)...);
            SetSparseBit(idx, id);
            if constexpr (IsEnableable<T>::value) {
                InitEnableableOnInsert(id, idx);
            }
            ++versions_.structural;
            if (has_change_trackers_) [[unlikely]] {
                RecordComponentChange(id, idx, records_[idx].archetype);
            }
            if (has_construct_signals_) [[unlikely]] {
                Notify(construct_signals_, id, e);
            }
            return result;
        }
        throw EkitException("ekit: zero-size tag cannot be inserted via Add<T>; use AddTag<T>(entity).");
    }

    [[noreturn]] static void ThrowUnregistered(const char* name) {
        throw EkitException("ekit: component '" + std::string(name) +
                            "' is not registered in this World. Call world.RegisterComponent<" +
                            name + ">() first.");
    }

    [[noreturn]] static void ThrowDeadEntity() {
        throw EkitException("ekit: invalid or dead entity passed to World operation.");
    }

    [[noreturn]] static void ThrowComponentNotPresent() {
        throw EkitException("ekit: component is not present on this entity.");
    }

    [[noreturn]] static void ThrowTagNoData() {
        throw EkitException("ekit: zero-size tag has no component data; use HasTag<T>(entity).");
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
        std::unique_ptr<EnableBitSet> enable_bitset;
        if constexpr (IsEnableable<T>::value) {
            if (static_cast<std::size_t>(id) >= enable_bitsets_.size()) {
                enable_bitsets_.resize(static_cast<std::size_t>(id) + 1);
            }
            enable_bitset = std::make_unique<EnableBitSet>();
        }
        if constexpr (Kind == StorageKind::Dense) {
            if (static_cast<std::size_t>(id) >= dense_column_ptrs_.size()) {
                dense_column_ptrs_.resize(static_cast<std::size_t>(id) + 1);
            }
            dense_column_ptrs_[id].assign(archetypes_.size(), nullptr);
        } else if constexpr (Kind == StorageKind::Sparse) {
            if (static_cast<std::size_t>(id) >= sparse_storages_.size()) {
                sparse_storages_.resize(static_cast<std::size_t>(id) + 1);
            }
            auto storage = std::make_unique<ComponentStorage<T>>();
            GrowSparseMask(static_cast<std::size_t>(id) / 64 + 1);
            sparse_storages_[id] = std::move(storage);
        } else if constexpr (Kind == StorageKind::SparseTag) {
            if (static_cast<std::size_t>(id) >= sparse_storages_.size()) {
                sparse_storages_.resize(static_cast<std::size_t>(id) + 1);
            }
            auto storage = std::make_unique<TagStorage<T>>();
            GrowSparseMask(static_cast<std::size_t>(id) / 64 + 1);
            sparse_storages_[id] = std::move(storage);
        }
        if constexpr (IsEnableable<T>::value) {
            enable_bitsets_[id] = std::move(enable_bitset);
            has_enableable_components_ = true;
        }
        if constexpr (Kind == StorageKind::Tag || Kind == StorageKind::SparseTag) {
            component_infos_[id] = ComponentInfo{0, 1, ComponentNameOf<T>()};
            ++tag_count_;
        } else {
            component_infos_[id] = ComponentInfo{sizeof(T), alignof(T), ComponentNameOf<T>()};
        }
        component_kinds_[id] = Kind;
        ++storage_count_;
        ++versions_.registration;
        InvalidateQueryCache();
        return id;
    }

    template<typename T>
    class DeferredEventQueue final : public detail::IDeferredEventQueue {
    public:
        template<typename... Args>
        void Enqueue(Args&&... args) {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.emplace_back(std::forward<Args>(args)...);
        }

        void Flush(detail::EventBus& bus) override {
            std::vector<T> batch;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                batch.swap(pending_);
            }
            const std::size_t event_id = detail::TypeIdOf<T>();
            for (const T& ev : batch) {
                bus.Emit(event_id, &ev);
            }
        }

        std::size_t Size() const override {
            std::lock_guard<std::mutex> lock(mutex_);
            return pending_.size();
        }

        void Clear() override {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.clear();
        }

        std::size_t MemoryBytes() const override {
            std::lock_guard<std::mutex> lock(mutex_);
            return sizeof(*this) + pending_.capacity() * sizeof(T);
        }

        std::size_t UsedMemoryBytes() const override {
            std::lock_guard<std::mutex> lock(mutex_);
            return sizeof(*this) + pending_.size() * sizeof(T);
        }

    private:
        mutable std::mutex mutex_;
        std::vector<T> pending_;
    };

    template<typename T>
    DeferredEventQueue<T>& GetOrCreateDeferredQueue() {
        const std::size_t event_id = detail::TypeIdOf<T>();
        std::lock_guard<std::mutex> lock(deferred_events_mutex_);
        auto& slot = deferred_events_[event_id];
        if (!slot) {
            slot = std::make_unique<DeferredEventQueue<T>>();
        }
        return *static_cast<DeferredEventQueue<T>*>(slot.get());
    }

    ChangeVersion NextChangeVersion() noexcept {
        return ++versions_.change;
    }

    ComponentChangeTracker& EnsureChangeTracker(ComponentTypeId id) {
        if (static_cast<std::size_t>(id) >= change_trackers_.size()) {
            change_trackers_.resize(static_cast<std::size_t>(id) + 1);
        }
        if (!change_trackers_[id]) {
            change_trackers_[id] = std::make_unique<ComponentChangeTracker>();
        }
        return *change_trackers_[id];
    }

    ComponentChangeTracker& RequireChangeTrackerMutable(ComponentTypeId id, const char* name) {
        if (id >= change_trackers_.size() || !change_trackers_[id] ||
            !change_trackers_[id]->track_changes) {
            throw EkitException(std::string("ekit: change tracking is not enabled for '") + name +
                                "'. Call world.EnableChangeTracking<" + name + ">() first.");
        }
        return *change_trackers_[id];
    }

    void RecordComponentChange(ComponentTypeId id, EntityId index, std::size_t aid) {
        if (!has_change_trackers_) return;
        if (id < change_trackers_.size() && change_trackers_[id] &&
            change_trackers_[id]->track_changes) {
            change_trackers_[id]->RecordChange(index, aid, NextChangeVersion());
        }
    }

    void RecordComponentRemoval(ComponentTypeId id, Entity e) {
        if (!has_change_trackers_) return;
        if (id < change_trackers_.size() && change_trackers_[id] &&
            change_trackers_[id]->track_removals) {
            change_trackers_[id]->RecordRemoval(e, NextChangeVersion());
        }
    }

    void RecordCarriedArchetypeChanges(const Archetype& carried, std::size_t to_aid, EntityId index) {
        if (!has_change_trackers_) return;
        for (ComponentTypeId cid : carried.types) {
            if (cid < change_trackers_.size() && change_trackers_[cid] &&
                change_trackers_[cid]->track_changes) {
                change_trackers_[cid]->RecordArchetypeVersion(
                    to_aid, change_trackers_[cid]->EntityVersion(index));
            }
        }
    }

    void InitEnableableOnInsert(ComponentTypeId id, EntityId index) {
        enable_bitsets_[id]->Set(index, true);
    }

    void ClearEnableableOnRemove(ComponentTypeId id, EntityId index) {
        if (!has_enableable_components_) return;
        if (id < enable_bitsets_.size() && enable_bitsets_[id]) {
            EnableBitSet& bits = *enable_bitsets_[id];
            if (!bits.Test(index)) {
                bits.DecrementDisabled();
            } else {
                bits.Set(index, false);
            }
        }
    }

    void AddDenseTag(Entity e, ComponentTypeId id) {
        const EntityId index = e.GetIndex();
        const std::size_t from_aid = records_[index].archetype;
        const std::size_t from_row = records_[index].row;
        Archetype& from = *archetypes_[from_aid];
        const Archetype::TransitionPlan& plan = AddPlan(from, id);
        Archetype& to = *archetypes_[plan.target_aid];

        if (has_change_trackers_) [[unlikely]] {
            RecordCarriedArchetypeChanges(from, plan.target_aid, index);
        }
        PushArchetypeRowUninitialized(plan.target_aid, index);
        const std::size_t to_row = to.RowCount() - 1;
        for (const auto& copy : plan.copies) {
            detail::CopyBytesFast(
                to.columns[copy.dst_col].Data() + to_row * copy.size,
                from.columns[copy.src_col].Data() + from_row * copy.size,
                copy.size);
        }
        EraseFromArchetype(from_aid, from_row);
        records_[index].archetype = static_cast<std::uint32_t>(plan.target_aid);
        records_[index].row = static_cast<std::uint32_t>(to_row);
        ++versions_.structural;
    }

    // Allocates `out.size()` entity slots directly into archetype `target_aid`
    // in a single reservation pass. Strong exception safety.
    void AllocateEntitySlots(std::size_t target_aid, std::span<Entity> out) {
        const std::size_t count = out.size();
        const std::size_t reused = (std::min)(count, free_list_.size());
        const std::size_t fresh = count - reused;
        const std::size_t old_size = records_.size();
        constexpr std::size_t kMaxEntityId = (std::numeric_limits<EntityId>::max)();
        if (fresh != 0 &&
            (old_size > kMaxEntityId ||
             (fresh - 1) > kMaxEntityId - old_size ||
             fresh >= records_.max_size() - old_size)) {
            throw EkitException("ekit: entity slots exhausted.");
        }
        const std::size_t new_size = old_size + fresh;
        const std::size_t new_mask_size = SparseMaskSize(new_size, sparse_words_);
        Archetype& target = *archetypes_[target_aid];

        // Reserve all backing storage before mutating any state.
        records_.reserve(new_size);
        if (sparse_words_ != 0) {
            entity_sparse_mask_.reserve(new_mask_size);
        }
        ReserveArchetypeRows(target_aid, target.RowCount() + count);

        std::size_t out_idx = 0;
        for (std::size_t i = 0; i < reused; ++i) {
            const EntityId index = free_list_.back();
            free_list_.pop_back();
            const Entity entity(index, records_[index].entity.GetGeneration());
            const std::size_t row = target.RowCount();
            target.entities.push_back(index);
            records_[index] = EntityRecord{entity, static_cast<std::uint32_t>(target_aid),
                                           static_cast<std::uint32_t>(row)};
            out[out_idx++] = entity;
        }

        for (std::size_t i = 0; i < fresh; ++i) {
            const EntityId index = static_cast<EntityId>(old_size + i);
            const Entity entity(index, 1);
            const std::size_t row = target.RowCount();
            target.entities.push_back(index);
            records_.push_back(EntityRecord{entity, static_cast<std::uint32_t>(target_aid),
                                            static_cast<std::uint32_t>(row)});
            out[out_idx++] = entity;
        }
        if (fresh != 0 && sparse_words_ != 0) {
            entity_sparse_mask_.resize(new_mask_size, 0);
        }
        const std::size_t final_rows = target.RowCount();
        for (std::size_t k = 0; k < target.columns.size(); ++k) {
            if (target.sizes[k] != 0) {
                target.columns[k].Resize(final_rows * target.sizes[k]);
            }
        }
        alive_count_ += count;
        ++versions_.structural;
    }

    // Add a DENSE component (moves the entity between archetypes using cached TransitionPlan).
    template<typename T, typename... Args>
    T& AddDense(Entity e, ComponentTypeId id, Args&&... args) {
        const EntityId index = e.GetIndex();
        const EntityRecord& rec = records_[index];
        const std::size_t from_aid = rec.archetype;
        const std::size_t from_row = rec.row;
        Archetype& from = *archetypes_[from_aid];

        // Check cached add_plans[id] first: when populated, `from` is known not to contain `id`.
        const Archetype::TransitionPlan* plan_ptr =
            (static_cast<std::size_t>(id) < from.add_plans.size()) ? from.add_plans[id].get() : nullptr;
        if (plan_ptr == nullptr) [[unlikely]] {
            if (from.ColumnIndex(id) >= 0) {
                throw EkitException("ekit: component already present on this entity.");
            }
        }

        // Construct before mutating target archetype so a throwing constructor
        // leaves both archetypes intact.
        T value{std::forward<Args>(args)...};

        const Archetype::TransitionPlan& plan =
            (plan_ptr != nullptr) ? *plan_ptr : AddPlan(from, id);
        Archetype& to = *archetypes_[plan.target_aid];

        if (has_change_trackers_) [[unlikely]] {
            RecordCarriedArchetypeChanges(from, plan.target_aid, index);
        }
        PushArchetypeRowUninitialized(plan.target_aid, index);
        const std::size_t to_row = to.RowCount() - 1;
        for (const auto& copy : plan.copies) {
            detail::CopyBytesFast(
                to.columns[copy.dst_col].Data() + to_row * copy.size,
                from.columns[copy.src_col].Data() + from_row * copy.size,
                copy.size);
        }
        to.Write<T>(plan.added_col, to_row, value);

        EraseFromArchetype(from_aid, from_row);
        records_[index].archetype = static_cast<std::uint32_t>(plan.target_aid);
        records_[index].row = static_cast<std::uint32_t>(to_row);
        ++versions_.structural;
        return to.Column<T>(plan.added_col)[to_row];
    }

    bool RemoveDense(Entity e, ComponentTypeId id) {
        const EntityId index = e.GetIndex();
        const EntityRecord& rec = records_[index];
        const std::size_t from_aid = rec.archetype;
        const std::size_t from_row = rec.row;
        Archetype& from = *archetypes_[from_aid];

        // Check cached remove_plans[id] first: when populated, `from` is known to contain `id`.
        const Archetype::TransitionPlan* plan_ptr =
            (static_cast<std::size_t>(id) < from.remove_plans.size()) ? from.remove_plans[id].get() : nullptr;
        if (plan_ptr == nullptr) [[unlikely]] {
            if (from.ColumnIndex(id) < 0) {
                return false;
            }
        }

        const Archetype::TransitionPlan& plan =
            (plan_ptr != nullptr) ? *plan_ptr : RemovePlan(from, id);
        Archetype& to = *archetypes_[plan.target_aid];

        if (has_destroy_signals_) [[unlikely]] {
            Notify(destroy_signals_, id, e);
        }
        if (has_change_trackers_) [[unlikely]] {
            RecordComponentRemoval(id, e);
            RecordCarriedArchetypeChanges(to, plan.target_aid, index);
        }
        if (has_enableable_components_) [[unlikely]] {
            ClearEnableableOnRemove(id, index);
        }
        PushArchetypeRowUninitialized(plan.target_aid, index);
        const std::size_t to_row = to.RowCount() - 1;
        for (const auto& copy : plan.copies) {
            detail::CopyBytesFast(
                to.columns[copy.dst_col].Data() + to_row * copy.size,
                from.columns[copy.src_col].Data() + from_row * copy.size,
                copy.size);
        }

        EraseFromArchetype(from_aid, from_row);
        records_[index].archetype = static_cast<std::uint32_t>(plan.target_aid);
        records_[index].row = static_cast<std::uint32_t>(to_row);
        ++versions_.structural;
        return true;
    }

    // Cached transition plan reached from `from` by adding component `id`.
    const Archetype::TransitionPlan& AddPlan(Archetype& from, ComponentTypeId id) {
        if (static_cast<std::size_t>(id) < from.add_plans.size() && from.add_plans[id]) {
            return *from.add_plans[id];
        }
        std::vector<ComponentTypeId> target_types = from.types;
        target_types.push_back(id);
        std::sort(target_types.begin(), target_types.end());
        const std::size_t to_aid = GetOrCreateArchetype(target_types);
        const Archetype& to = *archetypes_[to_aid];

        auto plan = std::make_unique<Archetype::TransitionPlan>();
        plan->target_aid = to_aid;
        plan->added_col = static_cast<std::size_t>(to.ColumnIndex(id));
        plan->copies.reserve(from.types.size());
        for (std::size_t k = 0; k < from.types.size(); ++k) {
            if (from.sizes[k] == 0) continue; // skip zero-size tags
            plan->copies.push_back(Archetype::ColumnCopy{
                k, static_cast<std::size_t>(to.ColumnIndex(from.types[k])), from.sizes[k]});
        }
        if (static_cast<std::size_t>(id) >= from.add_plans.size()) {
            from.add_plans.resize(static_cast<std::size_t>(id) + 1);
        }
        from.add_plans[id] = std::move(plan);
        return *from.add_plans[id];
    }

    // Cached transition plan reached from `from` by removing component `id`.
    const Archetype::TransitionPlan& RemovePlan(Archetype& from, ComponentTypeId id) {
        if (static_cast<std::size_t>(id) < from.remove_plans.size() && from.remove_plans[id]) {
            return *from.remove_plans[id];
        }
        std::vector<ComponentTypeId> target_types;
        target_types.reserve(from.types.size());
        for (ComponentTypeId t : from.types) {
            if (t != id) {
                target_types.push_back(t);
            }
        }
        const std::size_t to_aid = GetOrCreateArchetype(target_types);
        const Archetype& to = *archetypes_[to_aid];

        auto plan = std::make_unique<Archetype::TransitionPlan>();
        plan->target_aid = to_aid;
        plan->copies.reserve(target_types.size());
        for (std::size_t k = 0; k < from.types.size(); ++k) {
            if (from.types[k] == id || from.sizes[k] == 0) continue; // skip removed & zero-size tags
            plan->copies.push_back(Archetype::ColumnCopy{
                k, static_cast<std::size_t>(to.ColumnIndex(from.types[k])), from.sizes[k]});
        }
        if (static_cast<std::size_t>(id) >= from.remove_plans.size()) {
            from.remove_plans.resize(static_cast<std::size_t>(id) + 1);
        }
        from.remove_plans[id] = std::move(plan);
        return *from.remove_plans[id];
    }

    std::size_t EmptyArchetypeId() {
        if (empty_archetype_id_ == detail::kNpos) [[unlikely]] {
            empty_archetype_id_ = GetOrCreateArchetype({});
        }
        return empty_archetype_id_;
    }

    std::size_t GetOrCreateArchetype(const std::vector<ComponentTypeId>& types) {
        auto it = archetype_index_.find(types);
        if (it != archetype_index_.end()) {
            return it->second;
        }
        if (archetypes_.size() > (std::numeric_limits<std::uint32_t>::max)()) {
            throw EkitException("ekit: archetype count exceeded.");
        }
        auto a = std::make_unique<Archetype>();
        a->types = types;
        a->BuildColumnLookup();
        a->sizes.reserve(types.size());
        a->aligns.reserve(types.size());
        for (ComponentTypeId id : types) {
            a->sizes.push_back(component_infos_[id].size);
            a->aligns.push_back(component_infos_[id].align);
            a->columns.emplace_back(component_infos_[id].align, column_memory_resource_);
        }
        const std::size_t id = archetypes_.size();
        archetypes_.push_back(std::move(a));
        std::size_t pushed_ptrs = 0;
        try {
            archetype_index_.emplace(types, id);
            for (std::size_t cid = 0; cid < dense_column_ptrs_.size(); ++cid) {
                if (cid < component_kinds_.size() && component_kinds_[cid] == StorageKind::Dense) {
                    dense_column_ptrs_[cid].push_back(nullptr);
                    ++pushed_ptrs;
                }
            }
        } catch (...) {
            std::size_t undone = 0;
            for (std::size_t cid = 0; cid < dense_column_ptrs_.size() && undone < pushed_ptrs; ++cid) {
                if (cid < component_kinds_.size() && component_kinds_[cid] == StorageKind::Dense) {
                    dense_column_ptrs_[cid].pop_back();
                    ++undone;
                }
            }
            archetype_index_.erase(types);
            archetypes_.pop_back();
            throw;
        }
        ++versions_.archetype;
        InvalidateQueryCache();
        return id;
    }

    void SyncArchetypeColumnPtrs(std::size_t aid) noexcept {
        Archetype& a = *archetypes_[aid];
        const std::size_t col_count = a.types.size();
        for (std::size_t k = 0; k < col_count; ++k) {
            const ComponentTypeId cid = a.types[k];
            if (component_kinds_[cid] == StorageKind::Dense) {
                dense_column_ptrs_[cid][aid] = a.columns[k].Data();
            }
        }
    }

    struct ColumnPtrSyncGuard {
        World* world;
        std::size_t aid;
        bool armed;
        ~ColumnPtrSyncGuard() {
            if (armed) [[unlikely]] {
                world->SyncArchetypeColumnPtrs(aid);
            }
        }
    };

    void PushArchetypeRowUninitialized(std::size_t aid, EntityId entity) {
        Archetype& a = *archetypes_[aid];
        ColumnPtrSyncGuard guard{this, aid, !a.columns.empty()};
        const bool changed = a.PushRowUninitialized(entity);
        guard.armed = false;
        if (changed) [[unlikely]] {
            SyncArchetypeColumnPtrs(aid);
        }
    }

    void ReserveArchetypeRows(std::size_t aid, std::size_t capacity) {
        Archetype& a = *archetypes_[aid];
        ColumnPtrSyncGuard guard{this, aid, !a.columns.empty()};
        const bool changed = a.Reserve(capacity);
        guard.armed = false;
        if (changed) [[unlikely]] {
            SyncArchetypeColumnPtrs(aid);
        }
    }

    void InvalidateQueryCache() noexcept {
        ++storage_version_;
        query_cache_ready_.store(false, std::memory_order_relaxed);
    }

    void EraseFromArchetype(std::size_t aid, std::size_t row) noexcept {
        Archetype& a = *archetypes_[aid];
        a.RemoveRow(row);
        if (row < a.RowCount()) {
            const EntityId moved = a.entities[row];
            records_[moved].row = static_cast<std::uint32_t>(row);
        }
    }

    void RequireAlive(Entity e) const {
        if (!IsAlive(e)) {
            ThrowDeadEntity();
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
        const std::size_t count = records_.size();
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
    WorldConfig config_ = WorldConfig{}.Normalized();
    std::pmr::memory_resource* column_memory_resource_ = nullptr;
    mutable std::atomic<std::size_t> active_visits_{0};
    Signals construct_signals_, update_signals_, destroy_signals_;
    bool has_construct_signals_ = false;
    bool has_update_signals_ = false;
    bool has_destroy_signals_ = false;
    std::vector<ComponentInfo> component_infos_{ComponentInfo{}};
    std::vector<StorageKind> component_kinds_{StorageKind::Unregistered};
    // Flat [component_id][archetype_id] -> raw column data pointer for Dense components.
    std::vector<std::vector<std::byte*>> dense_column_ptrs_;
    std::size_t storage_count_ = 0;
    std::size_t tag_count_ = 0;
    std::size_t resource_count_ = 0;
    std::size_t storage_version_ = 0;
    WorldVersions versions_{};

    std::vector<std::unique_ptr<EnableBitSet>> enable_bitsets_;
    bool has_enableable_components_ = false;
    std::vector<std::unique_ptr<ComponentChangeTracker>> change_trackers_;
    bool has_change_trackers_ = false;
    std::vector<std::unique_ptr<IResourceStorage>> resource_storages_;
    mutable std::mutex deferred_events_mutex_;
    std::unordered_map<std::size_t, std::unique_ptr<detail::IDeferredEventQueue>> deferred_events_;

    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::size_t empty_archetype_id_ = detail::kNpos;
    std::map<std::vector<ComponentTypeId>, std::size_t> archetype_index_;
    std::vector<ComponentTypeId> transition_scratch_;
    std::vector<std::unique_ptr<IComponentStorage>> sparse_storages_;

    std::size_t sparse_words_ = 0;
    std::vector<std::uint64_t> entity_sparse_mask_;

    std::vector<EntityRecord> records_{EntityRecord{}};
    std::vector<EntityId> free_list_;
    std::size_t alive_count_ = 0;

    std::unordered_map<std::string, Entity> name_to_entity_;
    std::unordered_map<EntityId, std::string> entity_to_name_;

    std::shared_ptr<detail::EventBus> bus_ = std::make_shared<detail::EventBus>();
    mutable std::shared_ptr<QueryCache> query_cache_;
    mutable std::atomic<bool> query_cache_ready_{false};
    mutable std::mutex query_cache_mutex_;
};

template<typename T>
inline T& ComponentLookup<T>::Get(Entity e) const {
    if (sparse_storage_ != nullptr) {
        if (T* ptr = sparse_storage_->TryGet(e)) [[likely]] {
            return *ptr;
        }
        world_->RequireAlive(e);
        World::ThrowComponentNotPresent();
    }
    if (world_ == nullptr) [[unlikely]] {
        throw EkitException("ekit: ComponentLookup is not bound to a World.");
    }
    const EntityId idx = e.GetIndex();
    if (idx != 0 && idx < world_->records_.size()) [[likely]] {
        const World::EntityRecord& rec = world_->records_[idx];
        if (rec.entity == e) [[likely]] {
            auto* ptr = world_->dense_column_ptrs_[id_][rec.archetype];
            if (ptr != nullptr) [[likely]] {
                return reinterpret_cast<T*>(ptr)[rec.row];
            }
            World::ThrowComponentNotPresent();
        }
    }
    World::ThrowDeadEntity();
}

template<typename T>
inline T* ComponentLookup<T>::TryGet(Entity e) const noexcept {
    if (sparse_storage_ != nullptr) {
        return sparse_storage_->TryGet(e);
    }
    if (world_ == nullptr) [[unlikely]] {
        return nullptr;
    }
    const EntityId idx = e.GetIndex();
    if (idx == 0 || idx >= world_->records_.size()) return nullptr;
    const World::EntityRecord& rec = world_->records_[idx];
    if (rec.entity != e) return nullptr;
    auto* ptr = world_->dense_column_ptrs_[id_][rec.archetype];
    return ptr != nullptr ? reinterpret_cast<T*>(ptr) + rec.row : nullptr;
}

template<typename T>
inline bool ComponentLookup<T>::Has(Entity e) const noexcept {
    if (sparse_storage_ != nullptr) {
        return sparse_storage_->Contains(e);
    }
    if (world_ == nullptr) [[unlikely]] {
        return false;
    }
    const EntityId idx = e.GetIndex();
    if (idx == 0 || idx >= world_->records_.size()) return false;
    const World::EntityRecord& rec = world_->records_[idx];
    return rec.entity == e && world_->dense_column_ptrs_[id_][rec.archetype] != nullptr;
}

inline ValidationReport World::Validate() const {
    return WorldValidator::Validate(*this);
}

inline ValidationReport World::ValidateEntity(Entity e) const {
    return WorldValidator::ValidateEntity(*this, e);
}

template<typename T>
inline ValidationReport World::ValidateStorage() const {
    return WorldValidator::ValidateStorage<T>(*this);
}

inline void EventSubscription::Unsubscribe() noexcept {
    if (auto bus = bus_.lock()) {
        bus->Unsubscribe(event_id_, index_, generation_);
    }
    bus_.reset();
    index_ = detail::kNpos;
}

template<typename T>
inline ComponentEditGuard<T>::~ComponentEditGuard() {
    if (world_ != nullptr && world_->IsAlive(entity_) && world_->HasId(entity_.GetIndex(), id_)) {
        world_->RecordComponentChange(id_, entity_.GetIndex(), world_->EntityArchetype(entity_.GetIndex()));
        world_->Notify(world_->update_signals_, id_, entity_);
    }
}

template<typename T>
inline ObserverBuilder<T>& ObserverBuilder<T>::OnAdd() & {
    auto state = state_;
    AddSubscription(world_->OnConstruct<T>([state](Entity e) { state->Push(e); }));
    return *this;
}

template<typename T>
inline ObserverBuilder<T>& ObserverBuilder<T>::OnUpdate() & {
    auto state = state_;
    AddSubscription(world_->OnUpdate<T>([state](Entity e) { state->Push(e); }));
    return *this;
}

template<typename T>
inline ObserverBuilder<T>& ObserverBuilder<T>::OnRemove() & {
    auto state = state_;
    AddSubscription(world_->OnDestroy<T>([state](Entity e) { state->Push(e); }));
    return *this;
}

} // namespace ekit
