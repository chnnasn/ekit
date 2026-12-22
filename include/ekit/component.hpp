#pragma once
// ekit - component.hpp
//
// Components must be explicitly declared with the
// EKIT_COMPONENT(T) macro (or an explicit specialization of ekit::IsComponent)
// and explicitly registered at runtime with world.RegisterComponent<T>().
//
// Dense storage requires trivially copyable components; sparse storage supports
// owning components. Dense storage is archetype-based: entities with the same component
// set live in one Archetype, and each component is a contiguous SoA column
// aligned by row. This lets queries hand out raw, SIMD-friendly component
// pointers for a whole batch at once (ForEachBatch).

#include "core.hpp"
#include "entity.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace ekit {

// Storage backend for a component type.
enum class StorageKind { Dense, Sparse, Tag, SparseTag, Unregistered };

struct StorageStatistics {
    StorageKind kind = StorageKind::Unregistered;
    std::size_t count = 0;
    std::size_t capacity = 0;
    std::size_t memory_bytes = 0;
};

// ---------------------------------------------------------------------------
// Component declaration
// ---------------------------------------------------------------------------

// Trait that marks a type as an ekit component. Set by the EKIT_COMPONENT(T)
// macro (which injects an IsEkitComponent member), or by an explicit
// specialization of IsComponent<T> (e.g. inside namespace ekit for foreign
// types).
template<typename T, typename = void>
struct IsComponent : std::false_type {};

// True when the type carries the marker injected by EKIT_COMPONENT(T).
template<typename T>
struct IsComponent<T, std::void_t<typename T::IsEkitComponent>> : std::true_type {};

namespace detail {

template<typename T, typename = void>
struct ComponentNameImpl {
    static const char* Get() noexcept {
        return typeid(T).name();
    }
};

template<typename T>
struct ComponentNameImpl<T, std::void_t<decltype(T::GetComponentName())>> {
    static constexpr const char* Get() noexcept {
        return T::GetComponentName();
    }
};

} // namespace detail

// Human-readable name of a component. Prefer EKIT_COMPONENT(T) so the name is
// exactly the spelling used in source code (great for editor integration).
template<typename T>
constexpr const char* ComponentNameOf() noexcept {
    return detail::ComponentNameImpl<T>::Get();
}

namespace detail {

// Process-global id slot of a component type. Component ids are shared by all
// worlds so that ComponentTypeIdOf<T>() is globally consistent. Backed by an
// atomic inline variable template (C++17) so hot paths do a single plain load
// with zero MSVC magic-static TLS guard overhead.
template<typename T>
inline std::atomic<ComponentTypeId> component_type_id_slot{kInvalidComponentTypeId};

template<typename T>
inline std::atomic<ComponentTypeId>& ComponentTypeIdSlot() noexcept {
    return component_type_id_slot<T>;
}

} // namespace detail

// Runtime id assigned by world.RegisterComponent<T>(). 0 == not registered.
// Atomic and safe to call from any thread; registration is idempotent.
template<typename T>
inline ComponentTypeId ComponentTypeIdOf() noexcept {
    return detail::component_type_id_slot<std::remove_const_t<T>>.load(std::memory_order_acquire);
}

// Declares T as an ekit component. Place INSIDE the struct body:
//
//   struct Position {
//       float x = 0.f;
//       float y = 0.f;
//       EKIT_COMPONENT(Position);
//   };
//
// The macro only injects a marker member and a name accessor, so the struct
// stays a plain POD. Because it lives inside the class, it works in any
// namespace (no explicit template specialization required).
#define EKIT_COMPONENT(Type)                                                                          \
    using IsEkitComponent = void;                                                                     \
    static constexpr const char* GetComponentName() noexcept { return #Type; }

// Opt in per type, keeping ordinary sparse reads free of a policy branch.
// External types can instead specialize StableSparse<T> to std::true_type.
template<typename T, typename = void>
struct StableSparse : std::false_type {};

template<typename T>
struct StableSparse<T, std::void_t<typename T::EkitStableSparse>> : std::true_type {};

#define EKIT_STABLE_SPARSE_COMPONENT(Type) \
    EKIT_COMPONENT(Type)                   \
    using EkitStableSparse = void

// Zero-size Tag trait & macro. Tags store pure entity membership with zero
// component byte storage. External types can specialize IsTag<T>.
template<typename T, typename = void>
struct IsTag : std::false_type {};

template<typename T>
struct IsTag<T, std::void_t<typename T::IsEkitTag>> : std::true_type {};

#define EKIT_TAG(Type)                                                                                \
    EKIT_COMPONENT(Type)                                                                              \
    using IsEkitTag = void

// Enableable component trait & macro. Opt in per component type so ordinary
// components pay zero bitset memory and zero branch overhead.
template<typename T, typename = void>
struct IsEnableable : std::false_type {};

template<typename T>
struct IsEnableable<T, std::void_t<typename T::EkitEnableable>> : std::true_type {};

#define EKIT_ENABLEABLE() using EkitEnableable = void

// World-level Resource trait & macro (distinct from components).
template<typename T, typename = void>
struct IsResource : std::false_type {};

template<typename T>
struct IsResource<T, std::void_t<typename T::IsEkitResource>> : std::true_type {};

#define EKIT_RESOURCE(Type)                                                                           \
    using IsEkitResource = void;                                                                      \
    static constexpr const char* GetResourceName() noexcept { return #Type; }

namespace detail {

template<typename T, typename = void>
struct ResourceNameImpl {
    static const char* Get() noexcept { return typeid(T).name(); }
};

template<typename T>
struct ResourceNameImpl<T, std::void_t<decltype(T::GetResourceName())>> {
    static constexpr const char* Get() noexcept { return T::GetResourceName(); }
};

template<typename T>
inline std::atomic<ResourceTypeId> resource_type_id_slot{kInvalidResourceTypeId};

template<typename T>
inline std::atomic<ResourceTypeId>& ResourceTypeIdSlot() noexcept {
    return resource_type_id_slot<T>;
}

} // namespace detail

template<typename T>
constexpr const char* ResourceNameOf() noexcept {
    return detail::ResourceNameImpl<std::remove_cvref_t<T>>::Get();
}

template<typename T>
inline ResourceTypeId ResourceTypeIdOf() noexcept {
    return detail::resource_type_id_slot<std::remove_cvref_t<T>>.load(std::memory_order_acquire);
}

// Type-erased holder for a single World-level Resource instance.
class IResourceStorage {
public:
    virtual ~IResourceStorage() = default;
    virtual bool HasValue() const noexcept = 0;
    virtual void Reset() noexcept = 0;
    virtual const char* GetTypeName() const noexcept = 0;
};

template<typename T>
class ResourceStorage final : public IResourceStorage {
public:
    bool HasValue() const noexcept override { return value_.has_value(); }
    void Reset() noexcept override { value_.reset(); }
    const char* GetTypeName() const noexcept override { return ResourceNameOf<T>(); }

    template<typename... Args>
    T& Emplace(Args&&... args) {
        return value_.emplace(std::forward<Args>(args)...);
    }

    T* TryGet() noexcept { return value_ ? &(*value_) : nullptr; }
    const T* TryGet() const noexcept { return value_ ? &(*value_) : nullptr; }

    T& Get() {
        if (!value_) {
            throw EkitException(std::string("ekit: resource '") + ResourceNameOf<T>() +
                                "' is currently not present in this World. Call world.SetResource<" +
                                ResourceNameOf<T>() + ">() first.");
        }
        return *value_;
    }

    const T& Get() const {
        if (!value_) {
            throw EkitException(std::string("ekit: resource '") + ResourceNameOf<T>() +
                                "' is currently not present in this World. Call world.SetResource<" +
                                ResourceNameOf<T>() + ">() first.");
        }
        return *value_;
    }

private:
    std::optional<T> value_;
};

// Compact entity-indexed bitset used for Enableable components (~12.2 KiB per 100k entities).
class EnableBitSet {
public:
    void Set(EntityId index, bool enabled) {
        const std::size_t word = static_cast<std::size_t>(index) / 64;
        const std::uint64_t bit = std::uint64_t{1} << (index % 64);
        if (word >= words_.size()) {
            words_.resize(word + 1, 0);
        }
        if (enabled) {
            words_[word] |= bit;
        } else {
            words_[word] &= ~bit;
        }
    }

    bool Test(EntityId index) const noexcept {
        const std::size_t word = static_cast<std::size_t>(index) / 64;
        if (word >= words_.size()) return false;
        return (words_[word] & (std::uint64_t{1} << (index % 64))) != 0;
    }

    void Clear() noexcept {
        std::fill(words_.begin(), words_.end(), 0);
        disabled_count_ = 0;
    }

    void TrimExcess() {
        while (!words_.empty() && words_.back() == 0) {
            words_.pop_back();
        }
        words_.shrink_to_fit();
    }

    std::size_t DisabledCount() const noexcept { return disabled_count_; }
    void IncrementDisabled() noexcept { ++disabled_count_; }
    void DecrementDisabled() noexcept {
        if (disabled_count_ != 0) --disabled_count_;
    }
    void ResetDisabledCount() noexcept { disabled_count_ = 0; }

    std::size_t MemoryBytes() const noexcept {
        return sizeof(*this) + words_.capacity() * sizeof(std::uint64_t);
    }
    std::size_t UsedMemoryBytes() const noexcept {
        return sizeof(*this) + words_.size() * sizeof(std::uint64_t);
    }

private:
    std::vector<std::uint64_t> words_;
    std::size_t disabled_count_ = 0;
};

// Per-component change and removal version tracker (allocated only when opted in).
struct ComponentChangeTracker {
    bool track_changes = false;
    bool track_removals = false;
    ChangeVersion max_version = 0;
    std::vector<ChangeVersion> entity_versions;
    std::vector<ChangeVersion> archetype_versions;

    struct RemovalRecord {
        Entity entity;
        ChangeVersion version;
    };
    std::vector<RemovalRecord> removals;

    void RecordChange(EntityId index, std::size_t aid, ChangeVersion version) {
        if (version > max_version) max_version = version;
        if (static_cast<std::size_t>(index) >= entity_versions.size()) {
            entity_versions.resize(static_cast<std::size_t>(index) + 1, 0);
        }
        entity_versions[index] = version;
        if (aid != detail::kNpos) {
            if (aid >= archetype_versions.size()) {
                archetype_versions.resize(aid + 1, 0);
            }
            if (version > archetype_versions[aid]) {
                archetype_versions[aid] = version;
            }
        }
    }

    void RecordArchetypeVersion(std::size_t aid, ChangeVersion version) {
        if (aid == detail::kNpos) return;
        if (aid >= archetype_versions.size()) {
            archetype_versions.resize(aid + 1, 0);
        }
        if (version > archetype_versions[aid]) {
            archetype_versions[aid] = version;
        }
    }

    ChangeVersion EntityVersion(EntityId index) const noexcept {
        if (static_cast<std::size_t>(index) >= entity_versions.size()) return 0;
        return entity_versions[index];
    }

    ChangeVersion ArchetypeVersion(std::size_t aid) const noexcept {
        if (aid >= archetype_versions.size()) return 0;
        return archetype_versions[aid];
    }

    void RecordRemoval(Entity e, ChangeVersion version) {
        if (!track_removals) return;
        removals.push_back(RemovalRecord{e, version});
    }

    void PruneRemovals(ChangeVersion through_version) {
        removals.erase(
            std::remove_if(removals.begin(), removals.end(),
                           [through_version](const RemovalRecord& r) {
                               return r.version <= through_version;
                           }),
            removals.end());
    }

    std::size_t MemoryBytes() const noexcept {
        return sizeof(*this) +
               entity_versions.capacity() * sizeof(ChangeVersion) +
               archetype_versions.capacity() * sizeof(ChangeVersion) +
               removals.capacity() * sizeof(RemovalRecord);
    }

    std::size_t UsedMemoryBytes() const noexcept {
        return sizeof(*this) +
               entity_versions.size() * sizeof(ChangeVersion) +
               archetype_versions.size() * sizeof(ChangeVersion) +
               removals.size() * sizeof(RemovalRecord);
    }
};

// ---------------------------------------------------------------------------
// Component metadata (registered at runtime)
// ---------------------------------------------------------------------------

struct ComponentInfo {
    std::size_t size = 0;   // sizeof(T); 0 == unregistered
    std::size_t align = 1;  // alignof(T)
    const char* name = "";  // ComponentNameOf<T>()
};

// ---------------------------------------------------------------------------
// Archetype storage
// ---------------------------------------------------------------------------

namespace detail {

// Fast byte copy specialized for the most common component sizes (4, 8, 16B).
// Compile-time-constant std::memcpy emits 1-2 register moves instead of a call
// into an external memcpy routine on runtime-sized archetype column copies.
inline void CopyBytesFast(std::byte* dst, const std::byte* src, std::size_t size) noexcept {
    if (size == 8) {
        std::memcpy(dst, src, 8);
    } else if (size == 4) {
        std::memcpy(dst, src, 4);
    } else if (size == 16) {
        std::memcpy(dst, src, 16);
    } else if (size != 0) {
        std::memcpy(dst, src, size);
    }
}

} // namespace detail

// Growable byte buffer with guaranteed alignment. Archetype columns use it
// instead of std::vector<std::byte> (whose data is only aligned to
// alignof(std::max_align_t)) so over-aligned components (alignas(32),
// alignas(64), explicit SIMD wrapper types) can live in dense SoA columns.
class AlignedBytes {
public:
    AlignedBytes() = default;
    explicit AlignedBytes(std::size_t align,
                          std::pmr::memory_resource* resource = nullptr) noexcept
        : align_((align == 0) ? alignof(std::max_align_t) : align),
          resource_(resource) {}

    ~AlignedBytes() {
        Release();
    }

    AlignedBytes(AlignedBytes&& other) noexcept {
        Swap(other);
    }
    AlignedBytes& operator=(AlignedBytes&& other) noexcept {
        if (this != &other) {
            Release();
            Swap(other);
        }
        return *this;
    }
    AlignedBytes(const AlignedBytes&) = delete;
    AlignedBytes& operator=(const AlignedBytes&) = delete;

    std::byte* Data() noexcept {
        return data_;
    }
    const std::byte* Data() const noexcept {
        return data_;
    }
    std::size_t Size() const noexcept {
        return size_;
    }
    std::size_t Capacity() const noexcept {
        return capacity_;
    }

    static constexpr std::size_t MaxSize() noexcept {
        return (std::numeric_limits<std::size_t>::max)();
    }

    // Grows the buffer with geometric capacity doubling so per-row appends
    // stay amortized O(1). Returns true iff the underlying data_ pointer
    // reallocated.
    bool Reserve(std::size_t capacity) {
        if (capacity <= capacity_) {
            return false;
        }
        std::size_t next = (capacity_ == 0) ? capacity : capacity_;
        while (next < capacity) {
            const std::size_t doubled = next * 2;
            if (doubled < next) { // overflow guard
                next = capacity;
                break;
            }
            next = doubled;
        }
        Reallocate(next);
        return true;
    }

    bool Resize(std::size_t size) {
        const bool changed = Reserve(size);
        if (size > size_) {
            std::memset(data_ + size_, 0, size - size_);
        }
        size_ = size;
        return changed;
    }

    // Advances size_ without zero-initializing the new bytes. Caller MUST have
    // reserved capacity >= size_ + delta and MUST overwrite the new range.
    void GrowUninitialized(std::size_t delta) noexcept {
        size_ += delta;
    }

    void Shrink(std::size_t bytes) noexcept {
        size_ -= bytes;
    }

    void Clear() noexcept {
        size_ = 0;
    }

    // Releases or shrinks excess capacity. Returns true iff data_ changed.
    bool TrimExcess() {
        if (size_ == 0) {
            if (data_ != nullptr) {
                Release();
                return true;
            }
            return false;
        }
        if (capacity_ > size_) {
            Reallocate(size_);
            return true;
        }
        return false;
    }

private:
    void Reallocate(std::size_t capacity) {
        std::byte* fresh = nullptr;
        if (resource_ != nullptr) {
            fresh = static_cast<std::byte*>(resource_->allocate(capacity, align_));
        } else {
            fresh = static_cast<std::byte*>(::operator new(capacity, std::align_val_t(align_)));
        }
        if (size_ != 0) {
            std::memcpy(fresh, data_, size_);
        }
        // Only swap the buffer: size_ must survive the reallocation, or
        // Resize would misclassify existing bytes as newly appended.
        if (data_ != nullptr) {
            if (resource_ != nullptr) {
                resource_->deallocate(data_, capacity_, align_);
            } else {
                ::operator delete(data_, std::align_val_t(align_));
            }
        }
        data_ = fresh;
        capacity_ = capacity;
    }

    void Release() noexcept {
        if (data_ != nullptr) {
            if (resource_ != nullptr) {
                resource_->deallocate(data_, capacity_, align_);
            } else {
                ::operator delete(data_, std::align_val_t(align_));
            }
            data_ = nullptr;
            capacity_ = 0;
            size_ = 0;
        }
    }

    void Swap(AlignedBytes& other) noexcept {
        std::swap(data_, other.data_);
        std::swap(size_, other.size_);
        std::swap(capacity_, other.capacity_);
        std::swap(align_, other.align_);
        std::swap(resource_, other.resource_);
    }

    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t capacity_ = 0;
    std::size_t align_ = alignof(std::max_align_t);
    std::pmr::memory_resource* resource_ = nullptr;
};

// An archetype holds every entity that shares the exact same component set.
// Each component type is a contiguous SoA column, and all columns are aligned
// by row, so a query can hand out raw component pointers for an entire batch
// at once (ForEachBatch). Components are trivially copyable, so rows are moved
// with memcpy and columns are aligned byte arrays.
class Archetype {
public:
    // Sorted component ids (ascending) of this archetype.
    std::vector<ComponentTypeId> types;

    // Flat lookup: component id -> column index (-1 == absent).
    std::vector<std::int16_t> col_of_type;

    // Size in bytes of each component type, parallel to `types`.
    std::vector<std::size_t> sizes;

    // Alignment of each column's component type, parallel to `types`.
    std::vector<std::size_t> aligns;

    // Row -> entity index.
    std::vector<EntityId> entities;

    // One byte column per component type; column k holds rows * sizes[k] bytes.
    std::vector<AlignedBytes> columns;

    // Precomputed column copy operation for an archetype transition.
    struct ColumnCopy {
        std::size_t src_col = 0;
        std::size_t dst_col = 0;
        std::size_t size = 0;
    };

    // Cached transition plan from this archetype to another archetype.
    struct TransitionPlan {
        std::size_t target_aid = detail::kNpos;
        std::size_t added_col = detail::kNpos;
        std::vector<ColumnCopy> copies;
    };

    // O(1) flat transition-plan cache indexed by ComponentTypeId.
    // Plans never go stale because archetypes are never destroyed.
    std::vector<std::unique_ptr<TransitionPlan>> add_plans;
    std::vector<std::unique_ptr<TransitionPlan>> remove_plans;

    std::size_t RowCount() const {
        return entities.size();
    }

    // Column index of a component id, or -1 when absent (O(1) flat lookup).
    std::ptrdiff_t ColumnIndex(ComponentTypeId id) const {
        if (static_cast<std::size_t>(id) >= col_of_type.size()) {
            return -1;
        }
        return static_cast<std::ptrdiff_t>(col_of_type[id]);
    }

    // Builds the O(1) type id -> column index lookup after `types` is set.
    void BuildColumnLookup() {
        std::size_t max_id = 0;
        for (ComponentTypeId id : types) {
            max_id = std::max<std::size_t>(max_id, static_cast<std::size_t>(id));
        }
        col_of_type.assign(max_id + 1, -1);
        for (std::size_t k = 0; k < types.size(); ++k) {
            col_of_type[types[k]] = static_cast<std::int16_t>(k);
        }
    }

    // Typed pointer to a component column (aligned SoA array).
    template<typename T>
    T* Column(std::size_t col) {
        return reinterpret_cast<T*>(columns[col].Data());
    }

    template<typename T>
    const T* Column(std::size_t col) const {
        return reinterpret_cast<const T*>(columns[col].Data());
    }

    // Appends an empty row (component bytes are zero-initialized).
    // Reserve column bytes first, then let push_back grow the entity vector
    // geometrically. All potentially throwing allocations precede column resize.
    // Zero-size Tag columns (sizes[k] == 0) allocate no bytes.
    // Returns true iff any column data pointer reallocated.
    bool PushRow(EntityId entity) {
        if (columns.empty()) {
            entities.push_back(entity);
            return false;
        }
        bool data_changed = false;
        for (std::size_t k = 0; k < columns.size(); ++k) {
            const std::size_t sz = sizes[k];
            if (sz != 0) {
                const std::size_t needed = columns[k].Size() + sz;
                if (needed > columns[k].Capacity()) [[unlikely]] {
                    if (columns[k].Reserve(needed)) {
                        data_changed = true;
                    }
                }
            }
        }
        entities.push_back(entity);
        for (std::size_t k = 0; k < columns.size(); ++k) {
            if (sizes[k] != 0) {
                columns[k].Resize(columns[k].Size() + sizes[k]);
            }
        }
        return data_changed;
    }

    // Appends an uninitialized row (zero std::memset; caller must initialize
    // every non-zero column immediately afterwards). Strong exception safety:
    // all potentially throwing reserves and entities.push_back happen before
    // GrowUninitialized. Returns true iff any column data pointer reallocated.
    bool PushRowUninitialized(EntityId entity) {
        if (columns.empty()) {
            entities.push_back(entity);
            return false;
        }
        bool data_changed = false;
        for (std::size_t k = 0; k < columns.size(); ++k) {
            const std::size_t sz = sizes[k];
            if (sz != 0) {
                const std::size_t needed = columns[k].Size() + sz;
                if (needed > columns[k].Capacity()) [[unlikely]] {
                    if (columns[k].Reserve(needed)) {
                        data_changed = true;
                    }
                }
            }
        }
        entities.push_back(entity);
        for (std::size_t k = 0; k < columns.size(); ++k) {
            if (sizes[k] != 0) {
                columns[k].GrowUninitialized(sizes[k]);
            }
        }
        return data_changed;
    }

    // Appends multiple zero-initialized rows in one reservation pass.
    // Returns true iff any column data pointer reallocated.
    bool PushRows(std::span<const EntityId> new_entities) {
        if (new_entities.empty()) {
            return false;
        }
        const std::size_t next_rows = entities.size() + new_entities.size();
        const bool data_changed = Reserve(next_rows);
        entities.insert(entities.end(), new_entities.begin(), new_entities.end());
        for (std::size_t k = 0; k < columns.size(); ++k) {
            if (sizes[k] != 0) {
                columns[k].Resize(next_rows * sizes[k]);
            }
        }
        return data_changed;
    }

    // Returns true iff any column data pointer reallocated.
    bool Reserve(std::size_t capacity) {
        entities.reserve(capacity);
        bool data_changed = false;
        for (std::size_t k = 0; k < columns.size(); ++k) {
            if (sizes[k] == 0) continue;
            if (capacity > AlignedBytes::MaxSize() / sizes[k]) {
                throw EkitException("ekit: archetype capacity is too large.");
            }
            if (columns[k].Reserve(capacity * sizes[k])) {
                data_changed = true;
            }
        }
        return data_changed;
    }

    // Copies row `from` into row `to` byte-wise. Both rows must exist.
    void CopyRow(std::size_t from, std::size_t to) {
        for (std::size_t k = 0; k < columns.size(); ++k) {
            const std::size_t sz = sizes[k];
            if (sz == 0) continue;
            std::byte* base = columns[k].Data();
            detail::CopyBytesFast(base + to * sz, base + from * sz, sz);
        }
    }

    // Moves the last row into `row` and pops the last row. The caller must
    // update the moved entity's location afterwards.
    void RemoveRow(std::size_t row) {
        const std::size_t last = RowCount() - 1;
        if (row != last) {
            entities[row] = entities[last];
            CopyRow(last, row);
        }
        entities.pop_back();
        for (std::size_t k = 0; k < columns.size(); ++k) {
            if (sizes[k] != 0) {
                columns[k].Shrink(sizes[k]);
            }
        }
    }

    // Writes one component value into column `col`, row `row`.
    template<typename T>
    void Write(std::size_t col, std::size_t row, const T& value) {
        std::memcpy(columns[col].Data() + row * sizeof(T), &value, sizeof(T));
    }

    void Clear() {
        entities.clear();
        for (auto& col : columns) {
            col.Clear();
        }
    }

    // Returns true iff any column data pointer changed (reallocated or released).
    bool TrimExcess() {
        entities.shrink_to_fit();
        bool data_changed = false;
        for (auto& col : columns) {
            if (col.TrimExcess()) {
                data_changed = true;
            }
        }
        return data_changed;
    }
};

// ---------------------------------------------------------------------------
// Sparse storage (alternative backend)
// ---------------------------------------------------------------------------

// Type-erased base of a sparse component storage. Dense components live in
// archetypes (SoA, fast iteration); components the user marks as sparse live
// here (fast random access + cheap structural changes).
class IComponentStorage {
public:
    virtual ~IComponentStorage() = default;
    virtual std::size_t Size() const = 0;
    virtual const std::vector<EntityId>& Entities() const = 0;
    virtual bool Contains(EntityId index) const = 0;
    virtual bool TryRemove(EntityId index) = 0;
    virtual void Clear() = 0;
    virtual void TrimExcess() = 0;
    virtual std::size_t Capacity() const = 0;
    virtual std::size_t MemoryBytes() const = 0;
    virtual std::type_index GetTypeIndex() const = 0;
    virtual const char* GetTypeName() const = 0;
};

namespace detail {

// Power-of-two pages make indexing cheap without relocating live components.
// Storage is allocated separately from object lifetime: Reserve never constructs T.
template<typename T>
class PagedComponents {
    static constexpr std::size_t PageSize = std::bit_floor((std::max)(std::size_t{1}, std::size_t{4096} / sizeof(T)));
    static constexpr unsigned PageShift = static_cast<unsigned>(std::countr_zero(PageSize));
    static constexpr std::size_t PageMask = PageSize - 1;
    struct PageDeleter {
        void operator()(T* page) const noexcept { std::allocator<T>{}.deallocate(page, PageSize); }
    };
    using Page = std::unique_ptr<T, PageDeleter>;

public:
    PagedComponents() = default;
    ~PagedComponents() { Clear(); }
    PagedComponents(const PagedComponents& other) requires std::is_copy_constructible_v<T> {
        try {
            Reserve(other.Size());
            for (std::size_t i = 0; i < other.Size(); ++i) EmplaceBack(other.At(i));
        } catch (...) {
            Clear();
            throw;
        }
    }
    PagedComponents& operator=(const PagedComponents& other) requires std::is_copy_constructible_v<T> {
        PagedComponents copy(other);
        Swap(copy);
        return *this;
    }
    PagedComponents(PagedComponents&& other) noexcept { Swap(other); }
    PagedComponents& operator=(PagedComponents&& other) noexcept {
        if (this != &other) {
            Clear();
            Swap(other);
        }
        return *this;
    }

    std::size_t Size() const { return size_; }
    std::size_t Capacity() const { return pages_.size() * PageSize; }
    std::size_t MemoryBytes() const {
        return pages_.size() * PageSize * sizeof(T) + pages_.capacity() * sizeof(Page);
    }
    T& At(std::size_t index) noexcept { return pages_[index >> PageShift].get()[index & PageMask]; }
    const T& At(std::size_t index) const noexcept { return pages_[index >> PageShift].get()[index & PageMask]; }

    void Reserve(std::size_t capacity) {
        const auto count = (capacity >> PageShift) + ((capacity & PageMask) != 0);
        pages_.reserve(count);
        while (pages_.size() < count) AddPage();
    }
    template<typename... Args>
    T& EmplaceBack(Args&&... args) {
        if ((size_ >> PageShift) == pages_.size()) AddPage();
        T* slot = pages_[size_ >> PageShift].get() + (size_ & PageMask);
        std::construct_at(slot, std::forward<Args>(args)...);
        ++size_;
        return *slot;
    }
    void PopBack() {
        --size_;
        std::destroy_at(&At(size_));
    }
    void Erase(std::size_t row) {
        if (row != size_ - 1) At(row) = std::move(At(size_ - 1));
        PopBack();
    }
    void Clear() noexcept {
        while (size_ != 0) PopBack();
        pages_.clear();
    }
    void TrimExcess() {
        const std::size_t needed = (size_ >> PageShift) + ((size_ & PageMask) != 0);
        if (pages_.size() > needed) {
            pages_.resize(needed);
        }
        pages_.shrink_to_fit();
    }

private:
    void AddPage() {
        Page page(std::allocator<T>{}.allocate(PageSize));
        pages_.push_back(std::move(page));
    }
    void Swap(PagedComponents& other) noexcept {
        pages_.swap(other.pages_);
        std::swap(size_, other.size_);
    }
    std::vector<Page> pages_;
    std::size_t size_ = 0;
};

// Live rows occupy the prefix of order_. The suffix is a free list of empty
// slots. Only indices move on erase, and recycling a slot never moves a T.
template<typename T>
class StablePagedComponents {
public:
    StablePagedComponents() = default;
    StablePagedComponents(const StablePagedComponents&) = default;
    StablePagedComponents& operator=(const StablePagedComponents&) = default;
    StablePagedComponents(StablePagedComponents&& other) noexcept
        : slots_(std::move(other.slots_)), order_(std::move(other.order_)),
          size_(std::exchange(other.size_, 0)) {}
    StablePagedComponents& operator=(StablePagedComponents&& other) noexcept {
        if (this != &other) {
            slots_ = std::move(other.slots_);
            order_ = std::move(other.order_);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    std::size_t Size() const { return size_; }
    std::size_t Capacity() const { return slots_.Capacity(); }
    std::size_t MemoryBytes() const {
        return slots_.MemoryBytes() + order_.capacity() * sizeof(std::uint32_t);
    }
    T& At(std::size_t row) noexcept { return *slots_.At(order_[row]); }
    const T& At(std::size_t row) const noexcept { return *slots_.At(order_[row]); }

    void Reserve(std::size_t capacity) {
        order_.reserve(capacity);
        slots_.Reserve(capacity);
    }

    template<typename... Args>
    T& EmplaceBack(Args&&... args) {
        if (size_ == order_.size()) {
            order_.push_back(static_cast<std::uint32_t>(size_));
            try {
                slots_.EmplaceBack();
            } catch (...) {
                order_.pop_back();
                throw;
            }
        }
        T& ref = slots_.At(order_[size_]).emplace(std::forward<Args>(args)...);
        ++size_;
        return ref;
    }

    void PopBack() { slots_.At(order_[--size_]).reset(); }
    void Erase(std::size_t row) {
        std::swap(order_[row], order_[size_ - 1]);
        PopBack();
    }
    void Clear() noexcept {
        slots_.Clear();
        order_.clear();
        size_ = 0;
    }
    void TrimExcess() {
        if (size_ == 0) {
            slots_.Clear();
            order_.clear();
            order_.shrink_to_fit();
        }
    }

private:
    PagedComponents<std::optional<T>> slots_;
    std::vector<std::uint32_t> order_;
    std::size_t size_ = 0;
};

} // namespace detail

// Sparse-set storage for zero-size tags (entity list + sparse index, zero payload bytes).
template<typename T>
class TagStorage final : public IComponentStorage {
public:
    using ValueType = T;

    std::size_t Size() const override { return entities_.size(); }
    const std::vector<EntityId>& Entities() const override { return entities_; }
    bool Contains(EntityId index) const override {
        return index < sparse_.size() && sparse_[index] != 0;
    }

    void Insert(EntityId index) {
        if (static_cast<std::size_t>(index) >= sparse_.size()) {
            sparse_.resize(static_cast<std::size_t>(index) + 1, 0);
        }
        if (sparse_[index] != 0) {
            throw EkitException("ekit: tag already present on this entity.");
        }
        const std::size_t dense_index = entities_.size();
        entities_.push_back(index);
        sparse_[index] = static_cast<std::uint32_t>(dense_index) + 1;
    }

    bool TryRemove(EntityId index) override {
        if (!Contains(index)) return false;
        const std::size_t dense_index = static_cast<std::size_t>(sparse_[index]) - 1;
        const std::size_t last = entities_.size() - 1;
        if (dense_index != last) {
            entities_[dense_index] = entities_[last];
            sparse_[entities_[dense_index]] = static_cast<std::uint32_t>(dense_index) + 1;
        }
        entities_.pop_back();
        sparse_[index] = 0;
        return true;
    }

    void Clear() override {
        if (entities_.size() * 4 < sparse_.size()) {
            for (EntityId idx : entities_) sparse_[idx] = 0;
        } else {
            std::fill(sparse_.begin(), sparse_.end(), 0);
        }
        entities_.clear();
    }

    void TrimExcess() override {
        entities_.shrink_to_fit();
        if (entities_.empty()) {
            sparse_.clear();
            sparse_.shrink_to_fit();
        } else {
            std::size_t max_index = 0;
            for (EntityId idx : entities_) {
                if (static_cast<std::size_t>(idx) > max_index) max_index = static_cast<std::size_t>(idx);
            }
            if (max_index + 1 < sparse_.size()) sparse_.resize(max_index + 1);
            sparse_.shrink_to_fit();
        }
    }

    std::size_t Capacity() const override { return entities_.capacity(); }
    std::size_t MemoryBytes() const override {
        return entities_.capacity() * sizeof(EntityId) + sparse_.capacity() * sizeof(std::uint32_t);
    }
    std::type_index GetTypeIndex() const override { return typeid(T); }
    const char* GetTypeName() const override { return ComponentNameOf<T>(); }

private:
    std::vector<EntityId> entities_;
    std::vector<std::uint32_t> sparse_;
};

// Sparse-set storage: paged components + entity array + sparse index. Appending
// preserves component references. Removal invalidates the removed and (unless
// StableSparse<T>) moved-last references. Clear invalidates all references. Removal is
// swap-and-pop (O(1)); random access is O(1) via the sparse index.
template<typename T>
class ComponentStorage final : public IComponentStorage {
public:
    using ValueType = T;

    std::size_t Size() const override {
        return components_.Size();
    }

    bool Contains(EntityId index) const override {
        return index < sparse_.size() && sparse_[index] != 0;
    }

    // Generation-verified single-load membership test (bypasses World::records_).
    bool Contains(Entity e) const noexcept {
        const EntityId idx = e.GetIndex();
        if (idx >= sparse_.size()) return false;
        const std::uint64_t entry = sparse_[idx];
        return entry != 0 && static_cast<EntityGeneration>(entry >> 32) == e.GetGeneration();
    }

    T* TryGet(EntityId index) {
        if (index >= sparse_.size()) {
            return nullptr;
        }
        const std::uint64_t entry = sparse_[index];
        if (entry == 0) {
            return nullptr;
        }
        return &components_.At(static_cast<std::size_t>(static_cast<std::uint32_t>(entry) - 1));
    }

    const T* TryGet(EntityId index) const {
        if (index >= sparse_.size()) {
            return nullptr;
        }
        const std::uint64_t entry = sparse_[index];
        if (entry == 0) {
            return nullptr;
        }
        return &components_.At(static_cast<std::size_t>(static_cast<std::uint32_t>(entry) - 1));
    }

    // Generation-verified single-load sparse lookup (bypasses World::records_).
    T* TryGet(Entity e) noexcept {
        const EntityId idx = e.GetIndex();
        if (idx >= sparse_.size()) {
            return nullptr;
        }
        const std::uint64_t entry = sparse_[idx];
        if (entry == 0 || static_cast<EntityGeneration>(entry >> 32) != e.GetGeneration()) {
            return nullptr;
        }
        return &components_.At(static_cast<std::size_t>(static_cast<std::uint32_t>(entry) - 1));
    }

    const T* TryGet(Entity e) const noexcept {
        const EntityId idx = e.GetIndex();
        if (idx >= sparse_.size()) {
            return nullptr;
        }
        const std::uint64_t entry = sparse_[idx];
        if (entry == 0 || static_cast<EntityGeneration>(entry >> 32) != e.GetGeneration()) {
            return nullptr;
        }
        return &components_.At(static_cast<std::size_t>(static_cast<std::uint32_t>(entry) - 1));
    }

    T& Get(EntityId index) {
        T* result = TryGet(index);
        if (result == nullptr) {
            throw EkitException("ekit: sparse component is not present on this entity.");
        }
        return *result;
    }

    const T& Get(EntityId index) const {
        const T* result = TryGet(index);
        if (result == nullptr) {
            throw EkitException("ekit: sparse component is not present on this entity.");
        }
        return *result;
    }

    template<typename... Args>
    T& Emplace(Entity e, Args&&... args) {
        return EmplaceImpl(e.GetIndex(), e.GetGeneration(), std::forward<Args>(args)...);
    }

    template<typename... Args>
    T& Emplace(EntityId index, Args&&... args) {
        return EmplaceImpl(index, 0, std::forward<Args>(args)...);
    }

    bool TryRemove(EntityId index) override {
        if (!Contains(index)) {
            return false;
        }
        const std::size_t dense_index =
            static_cast<std::size_t>(static_cast<std::uint32_t>(sparse_[index]) - 1);
        const std::size_t last = components_.Size() - 1;
        components_.Erase(dense_index);
        if (dense_index != last) {
            const EntityId moved = entities_[last];
            entities_[dense_index] = moved;
            sparse_[moved] = (sparse_[moved] & 0xFFFFFFFF00000000ULL) |
                             (static_cast<std::uint64_t>(dense_index) + 1);
        }
        entities_.pop_back();
        sparse_[index] = 0;
        return true;
    }

    void Clear() override {
        if (entities_.size() * 4 < sparse_.size()) {
            for (EntityId index : entities_) {
                sparse_[index] = 0;
            }
        } else {
            std::fill(sparse_.begin(), sparse_.end(), 0);
        }
        components_.Clear();
        entities_.clear();
    }

    void TrimExcess() override {
        components_.TrimExcess();
        entities_.shrink_to_fit();
        if (entities_.empty()) {
            sparse_.clear();
            sparse_.shrink_to_fit();
        } else {
            std::size_t max_index = 0;
            for (EntityId idx : entities_) {
                if (static_cast<std::size_t>(idx) > max_index) {
                    max_index = static_cast<std::size_t>(idx);
                }
            }
            if (max_index + 1 < sparse_.size()) {
                sparse_.resize(max_index + 1);
            }
            sparse_.shrink_to_fit();
        }
    }

    std::size_t Capacity() const override {
        return components_.Capacity();
    }

    std::size_t MemoryBytes() const override {
        return components_.MemoryBytes() +
               entities_.capacity() * sizeof(EntityId) +
               sparse_.capacity() * sizeof(std::uint64_t);
    }

    EntityId EntityAt(std::size_t dense_index) const {
        return entities_[dense_index];
    }

    const std::vector<EntityId>& Entities() const override { return entities_; }

    // Reserve index arrays and uninitialized component pages without moving T.
    void Reserve(std::size_t capacity, std::size_t entity_capacity) {
        entities_.reserve(capacity);
        sparse_.reserve(entity_capacity);
        components_.Reserve(capacity);
    }

    T& ComponentAt(std::size_t dense_index) {
        return components_.At(dense_index);
    }

    const T& ComponentAt(std::size_t dense_index) const {
        return components_.At(dense_index);
    }

    std::type_index GetTypeIndex() const override {
        return typeid(T);
    }

    const char* GetTypeName() const override {
        return ComponentNameOf<T>();
    }

private:
    template<typename... Args>
    T& EmplaceImpl(EntityId index, EntityGeneration generation, Args&&... args) {
        const std::size_t idx = static_cast<std::size_t>(index);
        if (idx < sparse_.size()) {
            if (sparse_[idx] != 0) {
                throw EkitException("ekit: sparse component already present on this entity.");
            }
        } else if (idx == sparse_.size()) {
            sparse_.push_back(0);
        } else {
            sparse_.resize(idx + 1, 0);
        }
        const std::size_t dense_index = components_.Size();
        T& ref = components_.EmplaceBack(std::forward<Args>(args)...);
        try {
            entities_.push_back(index);
        } catch (...) {
            components_.PopBack();
            throw;
        }
        sparse_[idx] = (static_cast<std::uint64_t>(generation) << 32) |
                       (static_cast<std::uint64_t>(dense_index) + 1);
        return ref;
    }

    std::conditional_t<StableSparse<T>::value, detail::StablePagedComponents<T>,
                       detail::PagedComponents<T>> components_;
    std::vector<EntityId> entities_;
    // Packed as (generation << 32) | (dense_index + 1); 0 when absent.
    std::vector<std::uint64_t> sparse_;
};

} // namespace ekit
