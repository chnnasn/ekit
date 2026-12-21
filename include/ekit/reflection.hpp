#pragma once
// ekit - reflection.hpp
//
// Explicit, zero-overhead runtime reflection, StableTypeId, and SchemaVersion
// metadata for components and tags. Opt-in via ReflectionRegistry::Reflect<T>().
//
// Example:
//   ekit::ReflectionRegistry registry;
//   registry.Reflect<Transform>("game.Transform")
//       .StableId(ekit::HashStableTypeName("game.Transform"))
//       .SchemaVersion(2)
//       .Field("x", &Transform::x).Range(-1000.0, 1000.0).Tooltip("World X position")
//       .Field("y", &Transform::y).Range(-1000.0, 1000.0);

#include "core.hpp"
#include "entity.hpp"
#include "component.hpp"
#include "world.hpp"

#include <any>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ekit {

// ---------------------------------------------------------------------------
// Stable Type Identifiers & Schema Versioning
// ---------------------------------------------------------------------------

// Persistent, cross-session / cross-platform identifier for a component type.
// Unlike ComponentTypeId (which is assigned dynamically per process), a
// StableTypeId stays constant across builds and runs for serialization/tooling.
using StableTypeId = std::uint64_t;

// Schema version of a reflected / serializable component layout.
using SchemaVersion = std::uint32_t;

inline constexpr StableTypeId kInvalidStableTypeId = 0;

// Sentinel offset reported when a field's byte offset cannot be computed
// safely (e.g., owning type is not nothrow-default-constructible).
inline constexpr std::size_t kUnknownFieldOffset = static_cast<std::size_t>(-1);

// Compile-time 64-bit FNV-1a hash for deriving deterministic StableTypeIds
// from explicit type names.
constexpr StableTypeId HashStableTypeName(std::string_view name) noexcept {
    constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
    constexpr std::uint64_t kFnvPrime = 1099511628211ull;
    std::uint64_t hash = kFnvOffsetBasis;
    for (char c : name) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
        hash *= kFnvPrime;
    }
    return hash;
}

// ---------------------------------------------------------------------------
// Property Metadata
// ---------------------------------------------------------------------------

enum class PropertyKind : std::uint8_t {
    Bool,
    Int32,
    Int64,
    UInt32,
    UInt64,
    Float,
    Double,
    String,
    Entity,
    Custom
};

namespace detail {

template<typename FieldT>
constexpr PropertyKind DeducePropertyKind() noexcept {
    using Base = std::remove_cvref_t<FieldT>;
    if constexpr (std::is_same_v<Base, bool>) {
        return PropertyKind::Bool;
    } else if constexpr (std::is_same_v<Base, float>) {
        return PropertyKind::Float;
    } else if constexpr (std::is_same_v<Base, double>) {
        return PropertyKind::Double;
    } else if constexpr (std::is_same_v<Base, std::string>) {
        return PropertyKind::String;
    } else if constexpr (std::is_same_v<Base, ekit::Entity>) {
        return PropertyKind::Entity;
    } else if constexpr (std::is_integral_v<Base> && std::is_signed_v<Base> && sizeof(Base) == 4) {
        return PropertyKind::Int32;
    } else if constexpr (std::is_integral_v<Base> && std::is_signed_v<Base> && sizeof(Base) == 8) {
        return PropertyKind::Int64;
    } else if constexpr (std::is_integral_v<Base> && std::is_unsigned_v<Base> && sizeof(Base) == 4) {
        return PropertyKind::UInt32;
    } else if constexpr (std::is_integral_v<Base> && std::is_unsigned_v<Base> && sizeof(Base) == 8) {
        return PropertyKind::UInt64;
    } else {
        return PropertyKind::Custom;
    }
}

template<typename T>
inline constexpr bool IsNumericClampable_v =
    std::is_arithmetic_v<std::remove_cvref_t<T>> && !std::is_same_v<std::remove_cvref_t<T>, bool>;

template<typename T, typename FieldT>
inline std::size_t ComputeMemberOffset(FieldT T::* member) noexcept {
    if constexpr (std::is_nothrow_default_constructible_v<T>) {
        const T sample{};
        const auto* base = reinterpret_cast<const std::byte*>(std::addressof(sample));
        const auto* field = reinterpret_cast<const std::byte*>(std::addressof(sample.*member));
        return static_cast<std::size_t>(field - base);
    } else {
        (void)member;
        return kUnknownFieldOffset;
    }
}

// Exact double-to-integral range bounds avoiding UB and >2^53 precision loss.
template<typename IntT>
struct IntegerRangeBounds {
    bool empty = false;
    bool below_type_min = false;
    bool above_type_max = false;
    IntT lo = (std::numeric_limits<IntT>::min)();
    IntT hi = (std::numeric_limits<IntT>::max)();
};

template<typename IntT>
inline IntegerRangeBounds<IntT> ComputeIntegerRangeBounds(double min_val, double max_val) noexcept {
    static_assert(std::is_integral_v<IntT> && !std::is_same_v<IntT, bool>);
    IntegerRangeBounds<IntT> b;
    constexpr IntT kTypeMin = (std::numeric_limits<IntT>::min)();
    constexpr IntT kTypeMax = (std::numeric_limits<IntT>::max)();

    if constexpr (std::is_signed_v<IntT> && sizeof(IntT) == 8) {
        // Exact IEEE 754 powers of two: -2^63 and +2^63.
        constexpr double kMinExact = -9223372036854775808.0;
        constexpr double kMaxPlusOne = 9223372036854775808.0;

        if (max_val < kMinExact) {
            b.empty = true;
            b.below_type_min = true;
            return b;
        }
        if (min_val >= kMaxPlusOne) {
            b.empty = true;
            b.above_type_max = true;
            return b;
        }
        b.lo = (min_val <= kMinExact) ? kTypeMin : static_cast<IntT>(std::ceil(min_val));
        b.hi = (max_val >= kMaxPlusOne) ? kTypeMax : static_cast<IntT>(std::floor(max_val));
    } else if constexpr (std::is_unsigned_v<IntT> && sizeof(IntT) == 8) {
        // Exact IEEE 754 power of two: +2^64.
        constexpr double kMaxPlusOne = 18446744073709551616.0;

        if (max_val < 0.0) {
            b.empty = true;
            b.below_type_min = true;
            return b;
        }
        if (min_val >= kMaxPlusOne) {
            b.empty = true;
            b.above_type_max = true;
            return b;
        }
        b.lo = (min_val <= 0.0) ? IntT{0} : static_cast<IntT>(std::ceil(min_val));
        b.hi = (max_val >= kMaxPlusOne) ? kTypeMax : static_cast<IntT>(std::floor(max_val));
    } else {
        // <= 32-bit integers are represented exactly in IEEE 754 double.
        const double type_min_d = static_cast<double>(kTypeMin);
        const double type_max_d = static_cast<double>(kTypeMax);

        if (max_val < type_min_d) {
            b.empty = true;
            b.below_type_min = true;
            return b;
        }
        if (min_val > type_max_d) {
            b.empty = true;
            b.above_type_max = true;
            return b;
        }
        b.lo = (min_val <= type_min_d) ? kTypeMin : static_cast<IntT>(std::ceil(min_val));
        b.hi = (max_val >= type_max_d) ? kTypeMax : static_cast<IntT>(std::floor(max_val));
    }

    if (b.lo > b.hi) {
        b.empty = true;
    }
    return b;
}

template<typename FieldT>
inline bool IsNumericInRange(const FieldT& value, double min_val, double max_val) noexcept {
    using Base = std::remove_cvref_t<FieldT>;
    if (std::isnan(min_val) || std::isnan(max_val) || min_val > max_val) {
        return false;
    }
    if constexpr (std::is_floating_point_v<Base>) {
        const double v = static_cast<double>(value);
        if (std::isnan(v)) {
            return false;
        }
        return v >= min_val && v <= max_val;
    } else if constexpr (std::is_integral_v<Base> && !std::is_same_v<Base, bool>) {
        const auto bounds = ComputeIntegerRangeBounds<Base>(min_val, max_val);
        if (bounds.empty) {
            return false;
        }
        return value >= bounds.lo && value <= bounds.hi;
    } else {
        return true;
    }
}

template<typename FieldT>
inline bool ClampNumericToRange(FieldT& value, double min_val, double max_val) noexcept {
    using Base = std::remove_cvref_t<FieldT>;
    if (std::isnan(min_val) || std::isnan(max_val) || min_val > max_val) {
        return false;
    }
    if constexpr (std::is_floating_point_v<Base>) {
        const double v = static_cast<double>(value);
        if (std::isnan(v)) {
            return false;
        }
        double clamped = v;
        if (clamped < min_val) clamped = min_val;
        if (clamped > max_val) clamped = max_val;
        if constexpr (std::is_same_v<Base, float>) {
            constexpr double kFloatLowest = static_cast<double>((std::numeric_limits<float>::lowest)());
            constexpr double kFloatMax = static_cast<double>((std::numeric_limits<float>::max)());
            if (clamped < kFloatLowest) clamped = kFloatLowest;
            if (clamped > kFloatMax) clamped = kFloatMax;
        }
        value = static_cast<Base>(clamped);
        return true;
    } else if constexpr (std::is_integral_v<Base> && !std::is_same_v<Base, bool>) {
        const auto bounds = ComputeIntegerRangeBounds<Base>(min_val, max_val);
        if (bounds.empty) {
            if (bounds.below_type_min) {
                value = (std::numeric_limits<Base>::min)();
                return true;
            }
            if (bounds.above_type_max) {
                value = (std::numeric_limits<Base>::max)();
                return true;
            }
            // No integer exists in fractional interval (e.g. [0.2, 0.8]).
            return false;
        }
        if (value < bounds.lo) {
            value = bounds.lo;
        } else if (value > bounds.hi) {
            value = bounds.hi;
        }
        return true;
    } else {
        return true;
    }
}

} // namespace detail

struct PropertyConstraints {
    bool has_range = false;
    double min_value = 0.0;
    double max_value = 0.0;
    bool read_only = false;
    std::string tooltip;
};

struct PropertyInfo {
    std::string name;
    PropertyKind kind = PropertyKind::Custom;
    std::size_t offset = kUnknownFieldOffset;
    std::size_t size = 0;
    std::type_index field_type = std::type_index(typeid(void));
    PropertyConstraints constraints{};

    // Type-erased runtime accessors wired by ReflectionBuilder::Field().
    std::function<std::any(const void*)> getter;
    std::function<bool(void*, const std::any&, const PropertyConstraints&, bool)> setter;
    std::function<bool(const std::any&, const PropertyConstraints&)> validator;

    // Reads the property value as std::any from a pointer to the owning component.
    std::any Get(const void* component_ptr) const {
        if (!component_ptr) {
            throw std::invalid_argument("ekit: PropertyInfo::Get received a null component pointer.");
        }
        if (!getter) {
            throw std::logic_error("ekit: property '" + name + "' is not readable via std::any.");
        }
        return getter(component_ptr);
    }

    // Writes the property value from std::any into a pointer to the owning component.
    // Returns false if read-only, null pointer, type mismatch, NaN, or out of range
    // (when clamp_to_range is false). When clamp_to_range is true and has_range
    // is set, numeric values are clamped safely to [min_value, max_value].
    bool Set(void* component_ptr, const std::any& value, bool clamp_to_range = true) const {
        if (!component_ptr || constraints.read_only || !setter || !value.has_value()) {
            return false;
        }
        return setter(component_ptr, value, constraints, clamp_to_range);
    }

    // Validates whether `value` matches the property's type and range constraints.
    bool Validate(const std::any& value) const {
        if (!validator || !value.has_value()) {
            return false;
        }
        return validator(value, constraints);
    }

    // Typed range check helper (exact for 64-bit integers and rejects NaN).
    template<typename FieldT>
    bool IsValueInRange(const FieldT& value) const noexcept {
        if (!constraints.has_range) {
            if constexpr (std::is_floating_point_v<std::remove_cvref_t<FieldT>>) {
                return !std::isnan(value);
            } else {
                return true;
            }
        }
        if constexpr (detail::IsNumericClampable_v<FieldT>) {
            return detail::IsNumericInRange(value, constraints.min_value, constraints.max_value);
        } else {
            return true;
        }
    }

    // Typed read helper. Returns std::nullopt on null pointer or type mismatch.
    template<typename FieldT>
    std::optional<FieldT> TryGet(const void* component_ptr) const {
        using Base = std::remove_cvref_t<FieldT>;
        if (!component_ptr || !getter || field_type != std::type_index(typeid(Base))) {
            return std::nullopt;
        }
        std::any val = getter(component_ptr);
        if (auto* typed = std::any_cast<Base>(&val)) {
            return *typed;
        }
        return std::nullopt;
    }

    // Typed write helper. Honors read_only and range constraints.
    template<typename FieldT>
    bool TrySet(void* component_ptr, const FieldT& value, bool clamp_to_range = true) const {
        using Base = std::remove_cvref_t<FieldT>;
        if (!component_ptr || constraints.read_only || !setter ||
            field_type != std::type_index(typeid(Base))) {
            return false;
        }
        return setter(component_ptr, std::any(static_cast<const Base&>(value)), constraints, clamp_to_range);
    }
};

// ---------------------------------------------------------------------------
// Reflected Type Info
// ---------------------------------------------------------------------------

struct ReflectedTypeInfo {
    ComponentTypeId runtime_id = kInvalidComponentTypeId;
    StableTypeId stable_id = kInvalidStableTypeId;
    SchemaVersion schema_version = 1;
    std::string name;
    std::size_t size = 0;
    std::size_t alignment = 0;
    bool is_tag = false;
    std::type_index type_index = std::type_index(typeid(void));
    std::vector<PropertyInfo> properties;

    const PropertyInfo* FindProperty(std::string_view prop_name) const noexcept {
        for (const auto& prop : properties) {
            if (prop.name == prop_name) {
                return &prop;
            }
        }
        return nullptr;
    }
};

// ---------------------------------------------------------------------------
// ReflectionRegistry & Fluent ReflectionBuilder<T>
// ---------------------------------------------------------------------------

class ReflectionRegistry;

template<typename T>
class ReflectionBuilder {
public:
    ReflectionBuilder& StableId(StableTypeId id);
    ReflectionBuilder& SchemaVersion(::ekit::SchemaVersion ver);

    template<typename FieldT>
    ReflectionBuilder& Field(std::string name, FieldT T::* member);

    ReflectionBuilder& Range(double min_val, double max_val);
    ReflectionBuilder& ReadOnly(bool ro = true);
    ReflectionBuilder& Tooltip(std::string tip);

    const ReflectedTypeInfo& Info() const noexcept;

private:
    friend class ReflectionRegistry;
    ReflectionBuilder(ReflectionRegistry& registry, std::size_t entry_index) noexcept
        : registry_(&registry), entry_index_(entry_index) {}

    PropertyInfo& RequireLastProperty(const char* modifier_name);

    ReflectionRegistry* registry_ = nullptr;
    std::size_t entry_index_ = 0;
};

class ReflectionRegistry {
public:
    ReflectionRegistry() = default;

    // Registers or updates reflection metadata for component or tag type T.
    // Throws std::logic_error if the derived StableTypeId collides with another type.
    template<typename T>
    ReflectionBuilder<T> Reflect(std::string_view explicit_name = {}) {
        static_assert(IsComponent<std::remove_cvref_t<T>>::value || IsTag<std::remove_cvref_t<T>>::value,
                      "ekit: ReflectionRegistry::Reflect<T>() requires a component or tag declared "
                      "with EKIT_COMPONENT(T) or EKIT_TAG(T).");
        static_assert(std::is_same_v<T, std::remove_cvref_t<T>>,
                      "ekit: pass an unqualified component or tag type to Reflect<T>().");

        const std::type_index tid(typeid(T));
        const std::string resolved_name =
            explicit_name.empty() ? std::string(ComponentNameOf<T>()) : std::string(explicit_name);

        if (auto it = type_to_index_.find(tid); it != type_to_index_.end()) {
            const std::size_t idx = it->second;
            auto& info = types_[idx];
            SyncEntryRuntimeId(idx);
            if (!explicit_name.empty() && explicit_name != info.name) {
                if (!ops_[idx].has_explicit_stable_id) {
                    const StableTypeId new_stable = HashStableTypeName(resolved_name);
                    UpdateStableId(idx, new_stable, /*is_explicit=*/false);
                }
                info.name = resolved_name;
            }
            return ReflectionBuilder<T>(*this, idx);
        }

        const StableTypeId default_stable_id = HashStableTypeName(resolved_name);
        if (default_stable_id == kInvalidStableTypeId) {
            throw std::logic_error("ekit: derived StableTypeId cannot be zero (kInvalidStableTypeId).");
        }
        if (auto sit = stable_to_index_.find(default_stable_id); sit != stable_to_index_.end()) {
            const auto& existing = types_[sit->second];
            throw std::logic_error("ekit: StableTypeId collision between '" + resolved_name +
                                   "' and already reflected type '" + existing.name +
                                   "' (id=" + std::to_string(default_stable_id) + ").");
        }

        ReflectedTypeInfo info;
        info.runtime_id = ComponentTypeIdOf<T>();
        info.stable_id = default_stable_id;
        info.schema_version = 1;
        info.name = resolved_name;
        info.size = IsTag<T>::value ? 0 : sizeof(T);
        info.alignment = IsTag<T>::value ? 1 : alignof(T);
        info.is_tag = IsTag<T>::value;
        info.type_index = tid;

        TypeOps ops;
        ops.runtime_id_fn = &ComponentTypeIdOf<T>;
        ops.mark_changed_if_tracked = [](World& w, Entity e) {
            if (w.IsComponentRegistered<T>() && w.IsChangeTrackingEnabled<T>() && w.Has<T>(e)) {
                w.MarkChanged<T>(e);
            }
        };
        if constexpr (IsTag<T>::value) {
            ops.has_on_entity = [](const World& w, Entity e) -> bool {
                return w.IsComponentRegistered<T>() && w.HasTag<T>(e);
            };
            ops.try_get_const = [](const World&, Entity) -> const void* { return nullptr; };
            ops.try_get_mut = [](World&, Entity) -> void* { return nullptr; };
        } else {
            ops.has_on_entity = [](const World& w, Entity e) -> bool {
                return w.IsComponentRegistered<T>() && w.Has<T>(e);
            };
            ops.try_get_const = [](const World& w, Entity e) -> const void* {
                if (!w.IsComponentRegistered<T>()) return nullptr;
                return static_cast<const void*>(w.TryGet<T>(e));
            };
            ops.try_get_mut = [](World& w, Entity e) -> void* {
                if (!w.IsComponentRegistered<T>()) return nullptr;
                return static_cast<void*>(w.TryGet<T>(e));
            };
        }

        const std::size_t idx = types_.size();
        types_.push_back(std::move(info));
        try {
            ops_.push_back(std::move(ops));
            type_to_index_.emplace(tid, idx);
            stable_to_index_.emplace(default_stable_id, idx);
        } catch (...) {
            if (ops_.size() > idx) ops_.pop_back();
            type_to_index_.erase(tid);
            stable_to_index_.erase(default_stable_id);
            types_.pop_back();
            throw;
        }
        return ReflectionBuilder<T>(*this, idx);
    }

    template<typename T>
    const ReflectedTypeInfo* FindByType() const noexcept {
        const std::type_index tid(typeid(std::remove_cvref_t<T>));
        auto it = type_to_index_.find(tid);
        if (it == type_to_index_.end()) {
            return nullptr;
        }
        SyncEntryRuntimeId(it->second);
        return &types_[it->second];
    }

    const ReflectedTypeInfo* FindByRuntimeId(ComponentTypeId id) const noexcept {
        if (id == kInvalidComponentTypeId) {
            return nullptr;
        }
        for (std::size_t i = 0; i < types_.size(); ++i) {
            if (SyncEntryRuntimeId(i) == id) {
                return &types_[i];
            }
        }
        return nullptr;
    }

    const ReflectedTypeInfo* FindByStableId(StableTypeId id) const noexcept {
        auto it = stable_to_index_.find(id);
        if (it == stable_to_index_.end()) {
            return nullptr;
        }
        SyncEntryRuntimeId(it->second);
        return &types_[it->second];
    }

    const std::deque<ReflectedTypeInfo>& AllTypes() const noexcept {
        return types_;
    }

    std::size_t TypeCount() const noexcept {
        return types_.size();
    }

    // Refreshes cached runtime_id fields for types registered with a World after Reflect<T>().
    void SyncRuntimeIds() const noexcept {
        for (std::size_t i = 0; i < types_.size(); ++i) {
            (void)SyncEntryRuntimeId(i);
        }
    }

    // Marks the component identified by `stable_id` as changed on `e` if change
    // tracking is enabled in `world`. Useful for editors mutating fields via reflection.
    void MarkChanged(World& world, Entity e, StableTypeId stable_id) const {
        if (!world.IsAlive(e)) {
            return;
        }
        if (auto it = stable_to_index_.find(stable_id); it != stable_to_index_.end()) {
            if (ops_[it->second].mark_changed_if_tracked) {
                ops_[it->second].mark_changed_if_tracked(world, e);
            }
        }
    }

    // Iterates all reflected components/tags present on `e`.
    // Callback accepts (const ReflectedTypeInfo&, const void*) or (const ReflectedTypeInfo&).
    // For zero-size tags, the data pointer is nullptr.
    template<typename Fn>
    void InspectEntity(const World& world, Entity e, Fn&& callback) const {
        if (!world.IsAlive(e)) {
            return;
        }
        for (std::size_t i = 0; i < types_.size(); ++i) {
            if (!ops_[i].has_on_entity || !ops_[i].has_on_entity(world, e)) {
                continue;
            }
            (void)SyncEntryRuntimeId(i);
            if constexpr (std::is_invocable_v<Fn&, const ReflectedTypeInfo&, const void*>) {
                const void* ptr = ops_[i].try_get_const ? ops_[i].try_get_const(world, e) : nullptr;
                std::invoke(callback, types_[i], ptr);
            } else if constexpr (std::is_invocable_v<Fn&, const ReflectedTypeInfo&>) {
                std::invoke(callback, types_[i]);
            } else {
                static_assert(detail::AlwaysFalse<Fn>::value,
                              "ekit: InspectEntity callback must accept "
                              "(const ReflectedTypeInfo&, const void*) or (const ReflectedTypeInfo&).");
            }
        }
    }

    // Mutable entity inspection for editor property panels.
    // Callback accepts (const ReflectedTypeInfo&, void*). Data pointer is nullptr for tags.
    // If the callback returns a bool-convertible value and returns true, the
    // component is automatically marked changed (when change tracking is enabled)
    // so incremental DeltaSnapshots observe editor mutations.
    template<typename Fn>
    void InspectEntityMutable(World& world, Entity e, Fn&& callback) const {
        static_assert(std::is_invocable_v<Fn&, const ReflectedTypeInfo&, void*>,
                      "ekit: InspectEntityMutable callback must accept (const ReflectedTypeInfo&, void*).");
        if (!world.IsAlive(e)) {
            return;
        }
        using Ret = std::invoke_result_t<Fn&, const ReflectedTypeInfo&, void*>;
        for (std::size_t i = 0; i < types_.size(); ++i) {
            if (!ops_[i].has_on_entity || !ops_[i].has_on_entity(world, e)) {
                continue;
            }
            (void)SyncEntryRuntimeId(i);
            void* ptr = ops_[i].try_get_mut ? ops_[i].try_get_mut(world, e) : nullptr;
            if constexpr (!std::is_void_v<Ret> && std::is_convertible_v<Ret, bool>) {
                if (static_cast<bool>(std::invoke(callback, types_[i], ptr))) {
                    if (ops_[i].mark_changed_if_tracked) {
                        ops_[i].mark_changed_if_tracked(world, e);
                    }
                }
            } else {
                std::invoke(callback, types_[i], ptr);
            }
        }
    }

private:
    template<typename T>
    friend class ReflectionBuilder;

    struct TypeOps {
        ComponentTypeId (*runtime_id_fn)() noexcept = nullptr;
        bool has_explicit_stable_id = false;
        std::function<bool(const World&, Entity)> has_on_entity;
        std::function<const void*(const World&, Entity)> try_get_const;
        std::function<void*(World&, Entity)> try_get_mut;
        std::function<void(World&, Entity)> mark_changed_if_tracked;
    };

    ReflectedTypeInfo& EntryAt(std::size_t idx) noexcept { return types_[idx]; }
    const ReflectedTypeInfo& EntryAt(std::size_t idx) const noexcept { return types_[idx]; }

    ComponentTypeId SyncEntryRuntimeId(std::size_t idx) const noexcept {
        std::atomic_ref<ComponentTypeId> slot(types_[idx].runtime_id);
        ComponentTypeId cached = slot.load(std::memory_order_acquire);
        if (cached == kInvalidComponentTypeId && ops_[idx].runtime_id_fn) {
            const ComponentTypeId live = ops_[idx].runtime_id_fn();
            if (live != kInvalidComponentTypeId) {
                slot.store(live, std::memory_order_release);
                return live;
            }
        }
        return cached;
    }

    void UpdateStableId(std::size_t entry_index, StableTypeId new_id, bool is_explicit) {
        if (new_id == kInvalidStableTypeId) {
            throw std::logic_error("ekit: StableTypeId cannot be zero (kInvalidStableTypeId).");
        }
        auto& info = types_[entry_index];
        if (info.stable_id == new_id) {
            if (is_explicit) {
                ops_[entry_index].has_explicit_stable_id = true;
            }
            return;
        }
        if (auto it = stable_to_index_.find(new_id); it != stable_to_index_.end() && it->second != entry_index) {
            const auto& other = types_[it->second];
            throw std::logic_error("ekit: StableTypeId collision: '" + info.name +
                                   "' cannot claim id=" + std::to_string(new_id) +
                                   " already owned by '" + other.name + "'.");
        }
        const StableTypeId old_id = info.stable_id;
        stable_to_index_.emplace(new_id, entry_index);
        stable_to_index_.erase(old_id);
        info.stable_id = new_id;
        if (is_explicit) {
            ops_[entry_index].has_explicit_stable_id = true;
        }
    }

    mutable std::deque<ReflectedTypeInfo> types_;
    std::deque<TypeOps> ops_;
    std::unordered_map<std::type_index, std::size_t> type_to_index_;
    std::unordered_map<StableTypeId, std::size_t> stable_to_index_;
};

// ---------------------------------------------------------------------------
// ReflectionBuilder<T> Out-of-Line Member Definitions
// ---------------------------------------------------------------------------

template<typename T>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::StableId(StableTypeId id) {
    registry_->UpdateStableId(entry_index_, id, /*is_explicit=*/true);
    return *this;
}

template<typename T>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::SchemaVersion(::ekit::SchemaVersion ver) {
    if (ver == 0) {
        throw std::invalid_argument("ekit: SchemaVersion must be >= 1.");
    }
    registry_->EntryAt(entry_index_).schema_version = ver;
    return *this;
}

template<typename T>
template<typename FieldT>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::Field(std::string name, FieldT T::* member) {
    static_assert(!IsTag<T>::value, "ekit: zero-size tags cannot have reflected data fields.");
    if (name.empty()) {
        throw std::invalid_argument("ekit: reflected field name cannot be empty.");
    }
    if (member == nullptr) {
        throw std::invalid_argument("ekit: ReflectionBuilder::Field received a null member pointer.");
    }
    auto& info = registry_->EntryAt(entry_index_);
    if (info.FindProperty(name) != nullptr) {
        throw std::logic_error("ekit: duplicate reflected property '" + name +
                               "' on type '" + info.name + "'.");
    }

    using BaseField = std::remove_cvref_t<FieldT>;
    PropertyInfo prop;
    prop.name = std::move(name);
    prop.kind = detail::DeducePropertyKind<BaseField>();
    prop.offset = detail::ComputeMemberOffset(member);
    prop.size = sizeof(BaseField);
    prop.field_type = std::type_index(typeid(BaseField));
    if constexpr (std::is_const_v<FieldT>) {
        prop.constraints.read_only = true;
    }

    if constexpr (std::is_copy_constructible_v<BaseField>) {
        prop.getter = [member](const void* comp_ptr) -> std::any {
            const auto* obj = static_cast<const T*>(comp_ptr);
            return std::any(obj->*member);
        };
    }

    if constexpr (std::is_copy_assignable_v<BaseField> && !std::is_const_v<FieldT>) {
        prop.setter = [member](void* comp_ptr,
                               const std::any& val,
                               const PropertyConstraints& constraints,
                               bool clamp_to_range) -> bool {
            const auto* typed = std::any_cast<BaseField>(&val);
            if (!typed) {
                return false;
            }
            BaseField adjusted = *typed;
            if constexpr (std::is_floating_point_v<BaseField>) {
                if (std::isnan(adjusted)) {
                    return false;
                }
            }
            if (constraints.has_range) {
                if constexpr (detail::IsNumericClampable_v<BaseField>) {
                    if (!detail::IsNumericInRange(adjusted, constraints.min_value, constraints.max_value)) {
                        if (!clamp_to_range) {
                            return false;
                        }
                        if (!detail::ClampNumericToRange(adjusted, constraints.min_value, constraints.max_value)) {
                            return false;
                        }
                    }
                } else {
                    (void)clamp_to_range;
                }
            } else {
                (void)clamp_to_range;
            }
            auto* obj = static_cast<T*>(comp_ptr);
            obj->*member = adjusted;
            return true;
        };
    }

    prop.validator = [](const std::any& val, const PropertyConstraints& constraints) -> bool {
        const auto* typed = std::any_cast<BaseField>(&val);
        if (!typed) {
            return false;
        }
        if constexpr (std::is_floating_point_v<BaseField>) {
            if (std::isnan(*typed)) {
                return false;
            }
        }
        if (constraints.has_range) {
            if constexpr (detail::IsNumericClampable_v<BaseField>) {
                return detail::IsNumericInRange(*typed, constraints.min_value, constraints.max_value);
            }
        }
        return true;
    };

    info.properties.push_back(std::move(prop));
    return *this;
}

template<typename T>
inline PropertyInfo& ReflectionBuilder<T>::RequireLastProperty(const char* modifier_name) {
    auto& props = registry_->EntryAt(entry_index_).properties;
    if (props.empty()) {
        throw std::logic_error(std::string("ekit: ReflectionBuilder::") + modifier_name +
                               "() requires calling Field(...) first.");
    }
    return props.back();
}

template<typename T>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::Range(double min_val, double max_val) {
    if (std::isnan(min_val) || std::isnan(max_val) || min_val > max_val) {
        throw std::invalid_argument(
            "ekit: ReflectionBuilder::Range requires non-NaN bounds with min_value <= max_value.");
    }
    auto& prop = RequireLastProperty("Range");
    prop.constraints.has_range = true;
    prop.constraints.min_value = min_val;
    prop.constraints.max_value = max_val;
    return *this;
}

template<typename T>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::ReadOnly(bool ro) {
    auto& prop = RequireLastProperty("ReadOnly");
    prop.constraints.read_only = ro;
    return *this;
}

template<typename T>
inline ReflectionBuilder<T>& ReflectionBuilder<T>::Tooltip(std::string tip) {
    auto& prop = RequireLastProperty("Tooltip");
    prop.constraints.tooltip = std::move(tip);
    return *this;
}

template<typename T>
inline const ReflectedTypeInfo& ReflectionBuilder<T>::Info() const noexcept {
    return registry_->EntryAt(entry_index_);
}

} // namespace ekit
