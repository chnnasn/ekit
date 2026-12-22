#pragma once
// ekit - concepts.hpp
//
// C++20 concepts and compile-time validation helpers providing clear,
// actionable diagnostics for components, tags, resources, and systems.

#include "core.hpp"
#include "component.hpp"

#include <concepts>
#include <type_traits>

namespace ekit {

class World;
class ThreadPool;

// ---------------------------------------------------------------------------
// Core ECS Type Concepts
// ---------------------------------------------------------------------------

// True when T has been explicitly declared via EKIT_COMPONENT(T) or an
// explicit specialization of ekit::IsComponent<T>.
template<typename T>
concept Component = IsComponent<std::remove_cvref_t<T>>::value;

// True when T has been explicitly declared via EKIT_TAG(T) (or IsTag<T>) and
// is an empty zero-size struct (matching World::RegisterTag / RegisterSparseTag).
template<typename T>
concept TagComponent =
    IsTag<std::remove_cvref_t<T>>::value &&
    std::is_empty_v<std::remove_cvref_t<T>>;

// True when T is either a declared Component or a declared TagComponent.
template<typename T>
concept ComponentOrTag = Component<T> || TagComponent<T>;

// True when T is a declared Component eligible for dense SoA archetype storage
// (matching World::RegisterComponent<T>()).
template<typename T>
concept DenseComponent =
    Component<T> &&
    !StableSparse<std::remove_cvref_t<T>>::value &&
    std::is_trivially_copyable_v<std::remove_cvref_t<T>>;

// True when T is a declared Component eligible for sparse storage
// (matching World::RegisterSparseComponent<T>()).
template<typename T>
concept SparseComponent =
    Component<T> &&
    (StableSparse<std::remove_cvref_t<T>>::value ||
     std::is_move_assignable_v<std::remove_cvref_t<T>>);

// True when T has opted into per-entity enable/disable state via EKIT_ENABLEABLE().
template<typename T>
concept EnableableComponent = IsEnableable<std::remove_cvref_t<T>>::value;

// True when T has been explicitly declared as a World-level resource via EKIT_RESOURCE(T).
template<typename T>
concept ResourceType = IsResource<std::remove_cvref_t<T>>::value;

// ---------------------------------------------------------------------------
// System Concepts (aligned 1:1 with Scheduler::AddSystem)
// ---------------------------------------------------------------------------

namespace detail {

template<typename T>
inline constexpr bool kIsCleanComponentArg =
    !std::is_reference_v<T> &&
    !std::is_volatile_v<T> &&
    IsComponent<std::remove_const_t<T>>::value;

template<typename T>
inline constexpr bool kIsCleanRequireArg =
    !std::is_reference_v<T> &&
    !std::is_volatile_v<T> &&
    (IsComponent<std::remove_const_t<T>>::value || IsTag<std::remove_const_t<T>>::value);

template<typename T>
inline constexpr bool kIsCleanResourceArg =
    !std::is_reference_v<T> &&
    !std::is_volatile_v<T> &&
    IsResource<std::remove_const_t<T>>::value;

template<typename List>
struct ConceptValidComponentList : std::false_type {};

template<typename... Ts>
struct ConceptValidComponentList<TypeList<Ts...>>
    : std::bool_constant<(kIsCleanComponentArg<Ts> && ...)> {};

template<typename List>
struct ConceptValidResourceList : std::false_type {};

template<typename... Ts>
struct ConceptValidResourceList<TypeList<Ts...>>
    : std::bool_constant<(kIsCleanResourceArg<Ts> && ...)> {};

template<typename G>
inline constexpr bool kConceptValidGroupType =
    !std::is_reference_v<G> &&
    std::is_class_v<std::remove_cv_t<G>> &&
    !IsTypeList<std::remove_cv_t<G>>::value;

template<typename List>
struct ConceptValidSystemOrderList : std::false_type {};

template<typename... Ts>
struct ConceptValidSystemOrderList<TypeList<Ts...>>
    : std::bool_constant<((!std::is_reference_v<Ts> &&
                           std::is_class_v<std::remove_cv_t<Ts>> &&
                           !IsTypeList<std::remove_cv_t<Ts>>::value) && ...)> {};

template<typename List>
struct ConceptValidRequireForUpdateList : std::false_type {};

template<typename... Ts>
struct ConceptValidRequireForUpdateList<TypeList<Ts...>>
    : std::bool_constant<(kIsCleanRequireArg<Ts> && ...)> {};

template<typename S, typename = void>
struct ConceptReads { using type = TypeList<>; };
template<typename S>
struct ConceptReads<S, std::void_t<typename S::Reads>> { using type = typename S::Reads; };

template<typename S, typename = void>
struct ConceptWrites { using type = TypeList<>; };
template<typename S>
struct ConceptWrites<S, std::void_t<typename S::Writes>> { using type = typename S::Writes; };

template<typename S, typename = void>
struct ConceptReadResources { using type = TypeList<>; };
template<typename S>
struct ConceptReadResources<S, std::void_t<typename S::ReadResources>> {
    using type = typename S::ReadResources;
};

template<typename S, typename = void>
struct ConceptWriteResources { using type = TypeList<>; };
template<typename S>
struct ConceptWriteResources<S, std::void_t<typename S::WriteResources>> {
    using type = typename S::WriteResources;
};

struct ConceptDefaultGroupTag {};

template<typename S, typename = void>
struct ConceptSystemGroup { using type = ConceptDefaultGroupTag; };
template<typename S>
struct ConceptSystemGroup<S, std::void_t<typename S::UpdateInGroup>> {
    using type = typename S::UpdateInGroup;
};

template<typename S, typename = void>
struct ConceptUpdateBefore { using type = TypeList<>; };
template<typename S>
struct ConceptUpdateBefore<S, std::void_t<typename S::UpdateBefore>> {
    using type = typename S::UpdateBefore;
};

template<typename S, typename = void>
struct ConceptUpdateAfter { using type = TypeList<>; };
template<typename S>
struct ConceptUpdateAfter<S, std::void_t<typename S::UpdateAfter>> {
    using type = typename S::UpdateAfter;
};

template<typename S, typename = void>
struct ConceptRequireForUpdate { using type = TypeList<>; };
template<typename S>
struct ConceptRequireForUpdate<S, std::void_t<typename S::RequireForUpdate>> {
    using type = typename S::RequireForUpdate;
};

template<typename S>
inline constexpr bool kHasValidSystemDependencies =
    (requires { typename S::Reads; } || requires { typename S::Writes; } ||
     requires { typename S::ReadResources; } || requires { typename S::WriteResources; }) &&
    !(requires { typename S::Read; } || requires { typename S::Write; } ||
      requires { typename S::ReadResource; } || requires { typename S::WriteResource; }) &&
    ConceptValidComponentList<typename ConceptReads<S>::type>::value &&
    ConceptValidComponentList<typename ConceptWrites<S>::type>::value &&
    ConceptValidResourceList<typename ConceptReadResources<S>::type>::value &&
    ConceptValidResourceList<typename ConceptWriteResources<S>::type>::value;

template<typename S>
inline constexpr bool kHasValidSystemGroup =
    kConceptValidGroupType<typename ConceptSystemGroup<S>::type>;

template<typename S>
inline constexpr bool kHasValidSystemBefore =
    ConceptValidSystemOrderList<typename ConceptUpdateBefore<S>::type>::value;

template<typename S>
inline constexpr bool kHasValidSystemAfter =
    ConceptValidSystemOrderList<typename ConceptUpdateAfter<S>::type>::value;

template<typename S>
inline constexpr bool kHasValidSystemRequire =
    ConceptValidRequireForUpdateList<typename ConceptRequireForUpdate<S>::type>::value;

} // namespace detail

// True when S is a valid schedulable system with Execute(World&) or
// Execute(World&, ThreadPool&), explicit Reads/Writes (or ReadResources/WriteResources)
// TypeList declarations, and valid optional UpdateInGroup / UpdateBefore / UpdateAfter / RequireForUpdate.
template<typename S>
concept SystemType =
    (requires(std::remove_cvref_t<S>& s, World& w) { s.Execute(w); } ||
     requires(std::remove_cvref_t<S>& s, World& w, ThreadPool& p) { s.Execute(w, p); }) &&
    detail::kHasValidSystemDependencies<std::remove_cvref_t<S>> &&
    detail::kHasValidSystemGroup<std::remove_cvref_t<S>> &&
    detail::kHasValidSystemBefore<std::remove_cvref_t<S>> &&
    detail::kHasValidSystemAfter<std::remove_cvref_t<S>> &&
    detail::kHasValidSystemRequire<std::remove_cvref_t<S>>;

// Optional system lifecycle hooks (zero overhead when absent).
template<typename S>
concept HasOnCreate = requires(std::remove_cvref_t<S>& s, World& w) { s.OnCreate(w); };

template<typename S>
concept HasOnStart = requires(std::remove_cvref_t<S>& s, World& w) { s.OnStart(w); };

template<typename S>
concept HasOnStop = requires(std::remove_cvref_t<S>& s, World& w) { s.OnStop(w); };

template<typename S>
concept HasOnDestroy = requires(std::remove_cvref_t<S>& s, World& w) { s.OnDestroy(w); };

// ---------------------------------------------------------------------------
// Compile-Time Diagnostic Helpers
// ---------------------------------------------------------------------------

template<typename T>
constexpr void ValidateComponentDeclaration() noexcept {
    using Raw = std::remove_cvref_t<T>;
    static_assert(Component<Raw>,
                  "ekit: T is not declared as a component. Add 'EKIT_COMPONENT(T);' inside the "
                  "struct body, or specialize ekit::IsComponent<T>.");
}

template<typename T>
constexpr void ValidateTagDeclaration() noexcept {
    using Raw = std::remove_cvref_t<T>;
    static_assert(IsTag<Raw>::value,
                  "ekit: T is not declared as a tag. Add 'EKIT_TAG(T);' inside the struct body, "
                  "or specialize ekit::IsTag<T>.");
    static_assert(std::is_empty_v<Raw>,
                  "ekit: zero-size tags must be empty structs with no data members.");
}

template<typename T>
constexpr void ValidateDenseComponent() noexcept {
    using Raw = std::remove_cvref_t<T>;
    ValidateComponentDeclaration<Raw>();
    static_assert(!StableSparse<Raw>::value,
                  "ekit: types marked with EKIT_STABLE_SPARSE_COMPONENT(T) cannot use dense "
                  "storage; call world.RegisterSparseComponent<T>() instead.");
    static_assert(std::is_trivially_copyable_v<Raw>,
                  "ekit: dense components must be trivially copyable. For owning/non-trivial "
                  "types, call world.RegisterSparseComponent<T>() instead.");
}

template<typename T>
constexpr void ValidateSparseComponent() noexcept {
    using Raw = std::remove_cvref_t<T>;
    ValidateComponentDeclaration<Raw>();
    static_assert(StableSparse<Raw>::value || std::is_move_assignable_v<Raw>,
                  "ekit: sparse components must be move-assignable, or declared with "
                  "EKIT_STABLE_SPARSE_COMPONENT(T) for non-move-assignable types.");
}

template<typename T>
constexpr void ValidateEnableableComponent() noexcept {
    using Raw = std::remove_cvref_t<T>;
    ValidateComponentDeclaration<Raw>();
    static_assert(EnableableComponent<Raw>,
                  "ekit: T is not an enableable component. Add 'EKIT_ENABLEABLE();' inside the "
                  "struct body, or specialize ekit::IsEnableable<T>.");
}

template<typename T>
constexpr void ValidateResourceDeclaration() noexcept {
    using Raw = std::remove_cvref_t<T>;
    static_assert(ResourceType<Raw>,
                  "ekit: T is not declared as a resource. Add 'EKIT_RESOURCE(T);' inside the "
                  "struct body, or specialize ekit::IsResource<T>.");
}

template<typename S>
constexpr void ValidateSystemType() noexcept {
    using Raw = std::remove_cvref_t<S>;
    static_assert(
        requires(Raw& s, World& w) { s.Execute(w); } ||
        requires(Raw& s, World& w, ThreadPool& p) { s.Execute(w, p); },
        "ekit: system type S must define 'void Execute(ekit::World&)' or "
        "'void Execute(ekit::World&, ekit::ThreadPool&)' method.");
    static_assert(
        (requires { typename Raw::Reads; } || requires { typename Raw::Writes; } ||
         requires { typename Raw::ReadResources; } || requires { typename Raw::WriteResources; }),
        "ekit: system type S must explicitly declare dependencies with "
        "'using Reads = ekit::TypeList<...>;' and/or 'using Writes = ekit::TypeList<...>;' "
        "(or ReadResources/WriteResources). Use ekit::TypeList<> for an independent system.");
    static_assert(
        !(requires { typename Raw::Read; } || requires { typename Raw::Write; } ||
          requires { typename Raw::ReadResource; } || requires { typename Raw::WriteResource; }),
        "ekit: misspelled system dependency alias detected "
        "(Read/Write/ReadResource/WriteResource). Use plural: Reads, Writes, "
        "ReadResources, WriteResources.");
    static_assert(
        detail::kHasValidSystemDependencies<Raw>,
        "ekit: system Reads/Writes must be ekit::TypeList<...> of non-reference, non-volatile "
        "declared components, and ReadResources/WriteResources must be ekit::TypeList<...> of "
        "non-reference, non-volatile declared resources.");
    static_assert(
        detail::kHasValidSystemGroup<Raw>,
        "ekit: UpdateInGroup must be a group tag struct/class type (not a TypeList or primitive).");
    static_assert(
        detail::kHasValidSystemBefore<Raw>,
        "ekit: UpdateBefore must be ekit::TypeList<SystemA, ...> of system types.");
    static_assert(
        detail::kHasValidSystemAfter<Raw>,
        "ekit: UpdateAfter must be ekit::TypeList<SystemA, ...> of system types.");
    static_assert(
        detail::kHasValidSystemRequire<Raw>,
        "ekit: RequireForUpdate must be ekit::TypeList<...> where every type satisfies "
        "ekit::IsComponent or ekit::IsTag (non-reference, non-volatile).");
    static_assert(SystemType<Raw>, "ekit: type S does not satisfy ekit::SystemType.");
}

} // namespace ekit
