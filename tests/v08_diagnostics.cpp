// v0.8.0 diagnostics, concepts, version, config, and WorldValidator tests.
#include <ekit/ekit.hpp>
#include <ekit/version.hpp>
#include <ekit/config.hpp>
#include <ekit/concepts.hpp>
#include <ekit/diagnostics.hpp>

#include "test_framework.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ekit::Entity;
using ekit::QueryExplainPlan;
using ekit::SchedulerProfile;
using ekit::SystemProfileEntry;
using ekit::TypeList;
using ekit::ValidationReport;
using ekit::World;
using ekit::WorldValidator;

// ---------------------------------------------------------------------------
// Test Types for Concepts & Validation
// ---------------------------------------------------------------------------

struct V8Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(V8Position);
};

struct alignas(64) V8AlignedMatrix {
    float m[16]{};
    EKIT_COMPONENT(V8AlignedMatrix);
};

struct V8Label {
    std::string text;
    EKIT_COMPONENT(V8Label);
};

struct V8MoveOnly {
    std::unique_ptr<int> ptr;
    V8MoveOnly() = default;
    explicit V8MoveOnly(int v) : ptr(std::make_unique<int>(v)) {}
    V8MoveOnly(V8MoveOnly&&) noexcept = default;
    V8MoveOnly& operator=(V8MoveOnly&&) noexcept = default;
    V8MoveOnly(const V8MoveOnly&) = delete;
    V8MoveOnly& operator=(const V8MoveOnly&) = delete;
    EKIT_COMPONENT(V8MoveOnly);
};

// Move-constructible, non-move-assignable, non-stable component:
// rejected by RegisterSparseComponent<T>() unless marked EKIT_STABLE_SPARSE_COMPONENT.
struct V8MoveConstructOnly {
    const int id = 0;
    V8MoveConstructOnly() = default;
    explicit V8MoveConstructOnly(int v) : id(v) {}
    V8MoveConstructOnly(V8MoveConstructOnly&&) noexcept = default;
    V8MoveConstructOnly& operator=(V8MoveConstructOnly&&) = delete;
    V8MoveConstructOnly(const V8MoveConstructOnly&) = delete;
    V8MoveConstructOnly& operator=(const V8MoveConstructOnly&) = delete;
    EKIT_COMPONENT(V8MoveConstructOnly);
};

struct V8Immovable {
    int value = 0;
    V8Immovable() = default;
    explicit V8Immovable(int v) : value(v) {}
    V8Immovable(const V8Immovable&) = delete;
    V8Immovable& operator=(const V8Immovable&) = delete;
    V8Immovable(V8Immovable&&) = delete;
    V8Immovable& operator=(V8Immovable&&) = delete;
    EKIT_STABLE_SPARSE_COMPONENT(V8Immovable);
};

// Trivially-copyable type opted into StableSparse: must be excluded from DenseComponent.
struct V8TrivialStableSparse {
    int value = 0;
    EKIT_STABLE_SPARSE_COMPONENT(V8TrivialStableSparse);
};

struct V8DenseTag {
    EKIT_TAG(V8DenseTag);
};

struct V8SparseTag {
    EKIT_TAG(V8SparseTag);
};

// Invalid non-empty tag: fails TagComponent<T>.
struct V8NonEmptyTag {
    int payload = 0;
    EKIT_TAG(V8NonEmptyTag);
};

struct V8ExternalTagOnly {};

struct V8EnableableDense {
    int layer = 0;
    EKIT_COMPONENT(V8EnableableDense);
    EKIT_ENABLEABLE();
};

struct V8EnableableSparse {
    std::string clip = "idle";
    EKIT_COMPONENT(V8EnableableSparse);
    EKIT_ENABLEABLE();
};

struct V8Unregistered {
    int unused = 0;
    EKIT_COMPONENT(V8Unregistered);
};

struct V8TimeResource {
    float dt = 0.016f;
    EKIT_RESOURCE(V8TimeResource);
};

struct V8PlainStruct {
    int a = 0;
};

struct V8CustomGroup {};

// Systems for concept checks
struct V8ReadOnlySystem {
    using Reads = TypeList<V8Position>;
    void Execute(World&) {}
};

struct V8FullSystem {
    using Reads = TypeList<const V8Position>;
    using Writes = TypeList<V8EnableableDense>;
    using ReadResources = TypeList<const V8TimeResource>;
    using UpdateInGroup = V8CustomGroup;
    using UpdateBefore = TypeList<V8ReadOnlySystem>;
    using UpdateAfter = TypeList<>;
    using RequireForUpdate = TypeList<V8Position, V8DenseTag>;

    void OnCreate(World&) {}
    void OnStart(World&) {}
    void Execute(World&) {}
    void OnStop(World&) {}
    void OnDestroy(World&) {}
};

struct V8ResourceOnlySystem {
    using WriteResources = TypeList<V8TimeResource>;
    void Execute(World&) {}
};

struct V8IndependentSystem {
    using Reads = TypeList<>;
    using Writes = TypeList<>;
    void OnCreate(World&) {}
    void Execute(World&) {}
};

struct V8MissingExecuteSystem {
    using Reads = TypeList<V8Position>;
    using Writes = TypeList<>;
};

struct V8MissingDepsSystem {
    void Execute(World&) {}
};

struct V8TypoAliasSystem {
    using Read = TypeList<V8Position>;
    void Execute(World&) {}
};

struct V8NonTypeListReadsSystem {
    using Reads = V8Position;
    using Writes = TypeList<>;
    void Execute(World&) {}
};

struct V8UndeclaredCompReadsSystem {
    using Reads = TypeList<V8PlainStruct>;
    using Writes = TypeList<>;
    void Execute(World&) {}
};

struct V8RefCompReadsSystem {
    using Reads = TypeList<V8Position&>;
    void Execute(World&) {}
};

struct V8VolatileCompWritesSystem {
    using Writes = TypeList<volatile V8Position>;
    void Execute(World&) {}
};

struct V8RefResourceSystem {
    using ReadResources = TypeList<const V8TimeResource&>;
    void Execute(World&) {}
};

struct V8BadResourceListSystem {
    using ReadResources = TypeList<V8Position>;
    void Execute(World&) {}
};

struct V8BadGroupPrimitiveSystem {
    using Reads = TypeList<V8Position>;
    using UpdateInGroup = int;
    void Execute(World&) {}
};

struct V8BadGroupTypeListSystem {
    using Reads = TypeList<V8Position>;
    using UpdateInGroup = TypeList<V8CustomGroup>;
    void Execute(World&) {}
};

struct V8BadUpdateBeforeSystem {
    using Reads = TypeList<V8Position>;
    using UpdateBefore = V8ReadOnlySystem;
    void Execute(World&) {}
};

struct V8BadUpdateAfterPrimitiveSystem {
    using Reads = TypeList<V8Position>;
    using UpdateAfter = TypeList<int>;
    void Execute(World&) {}
};

struct V8BadRequireForUpdateSystem {
    using Reads = TypeList<V8Position>;
    using RequireForUpdate = TypeList<V8PlainStruct>;
    void Execute(World&) {}
};

} // namespace

template<>
struct ekit::IsTag<V8ExternalTagOnly> : std::true_type {};

namespace {

// ---------------------------------------------------------------------------
// Compile-time Concept Verification (positive & negative)
// ---------------------------------------------------------------------------

// Component
static_assert(ekit::Component<V8Position>);
static_assert(ekit::Component<const V8Position&>);
static_assert(ekit::Component<V8Label>);
static_assert(ekit::Component<V8DenseTag>);
static_assert(!ekit::Component<V8PlainStruct>);
static_assert(!ekit::Component<int>);
static_assert(!ekit::Component<V8TimeResource>);

// TagComponent (must be IsTag AND empty)
static_assert(ekit::TagComponent<V8DenseTag>);
static_assert(ekit::TagComponent<const V8SparseTag&>);
static_assert(ekit::TagComponent<V8ExternalTagOnly>);
static_assert(!ekit::TagComponent<V8NonEmptyTag>);
static_assert(!ekit::TagComponent<V8Position>);
static_assert(!ekit::TagComponent<V8PlainStruct>);
static_assert(!ekit::TagComponent<V8TimeResource>);

// ComponentOrTag
static_assert(ekit::ComponentOrTag<V8Position>);
static_assert(ekit::ComponentOrTag<V8DenseTag>);
static_assert(ekit::ComponentOrTag<V8ExternalTagOnly>);
static_assert(!ekit::ComponentOrTag<V8PlainStruct>);
static_assert(!ekit::ComponentOrTag<V8TimeResource>);

// DenseComponent (must be trivially copyable AND NOT StableSparse)
static_assert(ekit::DenseComponent<V8Position>);
static_assert(ekit::DenseComponent<V8AlignedMatrix>);
static_assert(ekit::DenseComponent<const V8Position&>);
static_assert(!ekit::DenseComponent<V8TrivialStableSparse>);
static_assert(!ekit::DenseComponent<V8Label>);
static_assert(!ekit::DenseComponent<V8MoveOnly>);
static_assert(!ekit::DenseComponent<V8PlainStruct>);

// SparseComponent (StableSparse OR move-assignable)
static_assert(ekit::SparseComponent<V8Position>);
static_assert(ekit::SparseComponent<V8Label>);
static_assert(ekit::SparseComponent<V8MoveOnly>);
static_assert(ekit::SparseComponent<V8Immovable>);
static_assert(ekit::SparseComponent<V8TrivialStableSparse>);
static_assert(!ekit::SparseComponent<V8MoveConstructOnly>);
static_assert(!ekit::SparseComponent<V8PlainStruct>);

// EnableableComponent
static_assert(ekit::EnableableComponent<V8EnableableDense>);
static_assert(ekit::EnableableComponent<const V8EnableableSparse&>);
static_assert(!ekit::EnableableComponent<V8Position>);
static_assert(!ekit::EnableableComponent<V8PlainStruct>);

// ResourceType
static_assert(ekit::ResourceType<V8TimeResource>);
static_assert(ekit::ResourceType<const V8TimeResource&>);
static_assert(!ekit::ResourceType<V8Position>);
static_assert(!ekit::ResourceType<V8PlainStruct>);

// SystemType (1:1 with Scheduler::AddSystem)
static_assert(ekit::SystemType<V8FullSystem>);
static_assert(ekit::SystemType<V8ReadOnlySystem>);
static_assert(ekit::SystemType<V8ResourceOnlySystem>);
static_assert(ekit::SystemType<V8IndependentSystem>);
static_assert(!ekit::SystemType<V8MissingExecuteSystem>);
static_assert(!ekit::SystemType<V8MissingDepsSystem>);
static_assert(!ekit::SystemType<V8TypoAliasSystem>);
static_assert(!ekit::SystemType<V8NonTypeListReadsSystem>);
static_assert(!ekit::SystemType<V8UndeclaredCompReadsSystem>);
static_assert(!ekit::SystemType<V8RefCompReadsSystem>);
static_assert(!ekit::SystemType<V8VolatileCompWritesSystem>);
static_assert(!ekit::SystemType<V8RefResourceSystem>);
static_assert(!ekit::SystemType<V8BadResourceListSystem>);
static_assert(!ekit::SystemType<V8BadGroupPrimitiveSystem>);
static_assert(!ekit::SystemType<V8BadGroupTypeListSystem>);
static_assert(!ekit::SystemType<V8BadUpdateBeforeSystem>);
static_assert(!ekit::SystemType<V8BadUpdateAfterPrimitiveSystem>);
static_assert(!ekit::SystemType<V8BadRequireForUpdateSystem>);
static_assert(!ekit::SystemType<V8PlainStruct>);

// Lifecycle hook concepts
static_assert(ekit::HasOnCreate<V8FullSystem>);
static_assert(ekit::HasOnStart<V8FullSystem>);
static_assert(ekit::HasOnStop<V8FullSystem>);
static_assert(ekit::HasOnDestroy<V8FullSystem>);

static_assert(ekit::HasOnCreate<V8IndependentSystem>);
static_assert(!ekit::HasOnStart<V8IndependentSystem>);
static_assert(!ekit::HasOnStop<V8IndependentSystem>);
static_assert(!ekit::HasOnDestroy<V8IndependentSystem>);

static_assert(!ekit::HasOnCreate<V8ReadOnlySystem>);
static_assert(!ekit::HasOnStart<V8ReadOnlySystem>);
static_assert(!ekit::HasOnStop<V8ReadOnlySystem>);
static_assert(!ekit::HasOnDestroy<V8ReadOnlySystem>);

// ---------------------------------------------------------------------------
// 1. version.hpp & config.hpp
// ---------------------------------------------------------------------------

TEST(v08_version_and_config) {
    CHECK_EQ(EKIT_VERSION_MAJOR, 1);
    CHECK_EQ(EKIT_VERSION_MINOR, 0);
    CHECK_EQ(EKIT_VERSION_PATCH, 0);
    CHECK(std::string_view(EKIT_VERSION_STRING) == "1.0.0");
    CHECK_EQ(EKIT_VERSION_NUMBER, 10000);

    constexpr auto ver = ekit::GetVersion();
    CHECK(ver == ekit::kVersion);
    CHECK_EQ(ver.major, 1);
    CHECK_EQ(ver.minor, 0);
    CHECK_EQ(ver.patch, 0);
    CHECK_EQ(ver.Number(), 10000);
    CHECK(std::string_view(ver.string) == "1.0.0");

    // Verify config flags and EKIT_ASSERT compile cleanly (and suppress unused warnings).
    CHECK(ekit::kEnableAsserts == (EKIT_ENABLE_ASSERTS != 0));
    CHECK(ekit::kEnableProfiling == (EKIT_ENABLE_PROFILING != 0));
    CHECK(ekit::kEnableValidation == (EKIT_ENABLE_VALIDATION != 0));
    const int assert_only_var = 42;
    EKIT_ASSERT(assert_only_var == 42, "EKIT_ASSERT must pass and silence unused warnings");
    EKIT_ASSERT(ver.Number() == 10000, "version check");
}

// ---------------------------------------------------------------------------
// 2. Concept Validation Helper Templates
// ---------------------------------------------------------------------------

TEST(v08_concept_validation_helpers) {
    ekit::ValidateComponentDeclaration<V8Position>();
    ekit::ValidateTagDeclaration<V8DenseTag>();
    ekit::ValidateDenseComponent<V8Position>();
    ekit::ValidateSparseComponent<V8Label>();
    ekit::ValidateSparseComponent<V8Immovable>();
    ekit::ValidateSparseComponent<V8TrivialStableSparse>();
    ekit::ValidateEnableableComponent<V8EnableableDense>();
    ekit::ValidateResourceDeclaration<V8TimeResource>();
    ekit::ValidateSystemType<V8FullSystem>();
    ekit::ValidateSystemType<V8IndependentSystem>();
    CHECK(true);
}

// ---------------------------------------------------------------------------
// 3. SchedulerProfile::FormatTable()
// ---------------------------------------------------------------------------

TEST(v08_scheduler_profile_format_table) {
    SchedulerProfile empty_profile;
    const std::string empty_text = empty_profile.FormatTable();
    CHECK(empty_text.find("SchedulerProfile") != std::string::npos);
    CHECK(empty_text.find("no systems recorded") != std::string::npos);

    SchedulerProfile profile;
    profile.frames = 10;
    profile.total_frame_ms = 12.5;
    profile.systems.push_back(SystemProfileEntry{"PhysicsSystem", 0.85, 8.5, 1.25, 10, 0});
    profile.systems.push_back(SystemProfileEntry{"DormantSystem", 0.0, 0.0, 0.0, 0, 10});

    const std::string table = profile.FormatTable();
    CHECK(table.find("frames=10") != std::string::npos);
    CHECK(table.find("PhysicsSystem") != std::string::npos);
    CHECK(table.find("DormantSystem") != std::string::npos);
    CHECK(table.find("0.850") != std::string::npos);
    CHECK(table.find("1.250") != std::string::npos);
    CHECK(table.find("8.500") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 4. QueryExplainPlan::Format()
// ---------------------------------------------------------------------------

TEST(v08_query_explain_plan_format) {
    QueryExplainPlan empty_plan;
    const std::string empty_text = empty_plan.Format();
    CHECK(empty_text.find("QueryExplainPlan:") != std::string::npos);
    CHECK(empty_text.find("<none>") != std::string::npos);

    QueryExplainPlan plan;
    plan.required = {"Position", "Velocity"};
    plan.excluded = {"Dead"};
    plan.any_of = {"Enemy", "Boss"};
    plan.optional = {"Label"};
    plan.changed = {"Position"};
    plan.driver = "ArchetypeScan";
    plan.matched_archetypes = 3;
    plan.candidate_entities = 250;
    plan.has_predicate = true;
    plan.has_enable_filter = true;

    const std::string formatted = plan.Format();
    CHECK(formatted.find("[Position, Velocity]") != std::string::npos);
    CHECK(formatted.find("[Dead]") != std::string::npos);
    CHECK(formatted.find("[Enemy, Boss]") != std::string::npos);
    CHECK(formatted.find("[Label]") != std::string::npos);
    CHECK(formatted.find("ArchetypeScan") != std::string::npos);
    CHECK(formatted.find("3") != std::string::npos);
    CHECK(formatted.find("250") != std::string::npos);
    CHECK(formatted.find("not evaluated") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 5. WorldValidator::Validate (comprehensive healthy World)
// ---------------------------------------------------------------------------

TEST(v08_world_validator_healthy_world) {
    World world;
    world.RegisterComponents<V8Position, V8AlignedMatrix, V8EnableableDense>();
    world.RegisterSparseComponents<V8Label, V8MoveOnly, V8Immovable, V8EnableableSparse>();
    world.RegisterTag<V8DenseTag>();
    world.RegisterSparseTag<V8SparseTag>();

    // Validate empty world first.
    {
        const ValidationReport report = WorldValidator::Validate(world);
        CHECK(report.ok);
        CHECK(static_cast<bool>(report));
        CHECK(report.issues.empty());
        CHECK(report.Format().find("OK") != std::string::npos);
    }

    // Populate diverse archetypes, sparse pools, tags, enableables, names, and churn.
    std::vector<Entity> entities;
    for (int i = 0; i < 40; ++i) {
        Entity e = (i % 5 == 0) ? world.Create("ent_" + std::to_string(i)) : world.Create();
        world.Add<V8Position>(e, static_cast<float>(i), static_cast<float>(i * 2));
        if (i % 2 == 0) {
            world.Add<V8AlignedMatrix>(e);
            world.AddTag<V8DenseTag>(e);
        }
        if (i % 3 == 0) {
            world.Add<V8Label>(e, "label_" + std::to_string(i));
            world.AddTag<V8SparseTag>(e);
        }
        if (i % 4 == 0) {
            world.Add<V8MoveOnly>(e, i);
            world.Add<V8Immovable>(e, i * 10);
        }
        world.Add<V8EnableableDense>(e, i);
        world.Add<V8EnableableSparse>(e, "run");
        if (i % 6 == 0) {
            world.Disable<V8EnableableDense>(e);
            world.Disable<V8EnableableSparse>(e);
        }
        entities.push_back(e);
    }

    // Destroy half, recycle slots, and migrate archetypes.
    for (std::size_t i = 0; i < entities.size(); i += 2) {
        world.Destroy(entities[i]);
    }
    for (int i = 0; i < 10; ++i) {
        Entity recycled = world.Create("recycled_" + std::to_string(i));
        world.Add<V8Position>(recycled, 99.f, 100.f);
        world.Add<V8Label>(recycled, "recycled");
        world.Add<V8EnableableDense>(recycled, 7);
        if (i % 2 == 0) {
            world.Disable<V8EnableableDense>(recycled);
        }
    }
    world.TrimExcess();

    const ValidationReport report = WorldValidator::Validate(world);
    CHECK(report.ok);
    CHECK(static_cast<bool>(report));
    CHECK(report.issues.empty());
}

// ---------------------------------------------------------------------------
// 6. WorldValidator::ValidateEntity & ValidateStorage<T>
// ---------------------------------------------------------------------------

TEST(v08_world_validator_entity_and_storage) {
    World world;
    world.RegisterComponents<V8Position, V8AlignedMatrix, V8EnableableDense>();
    world.RegisterSparseComponents<V8Label, V8MoveOnly, V8Immovable, V8EnableableSparse>();
    world.RegisterTag<V8DenseTag>();
    world.RegisterSparseTag<V8SparseTag>();

    Entity e1 = world.Create("hero");
    world.Add<V8Position>(e1, 1.f, 2.f);
    world.Add<V8AlignedMatrix>(e1);
    world.Add<V8Label>(e1, "Hero");
    world.Add<V8MoveOnly>(e1, 77);
    world.Add<V8Immovable>(e1, 88);
    world.Add<V8EnableableDense>(e1, 1);
    world.Add<V8EnableableSparse>(e1, "walk");
    world.AddTag<V8DenseTag>(e1);
    world.AddTag<V8SparseTag>(e1);
    world.Disable<V8EnableableDense>(e1);

    Entity e2 = world.Create("temp");
    world.Add<V8Position>(e2, 3.f, 4.f);
    world.Destroy(e2);

    // Alive entity passes
    {
        const ValidationReport r = WorldValidator::ValidateEntity(world, e1);
        CHECK(r.ok);
        CHECK(r.issues.empty());
    }

    // Null entity fails cleanly
    {
        const ValidationReport r = WorldValidator::ValidateEntity(world, Entity::Null);
        CHECK(!r.ok);
        CHECK(!static_cast<bool>(r));
        CHECK(!r.issues.empty());
        CHECK(r.Format().find("FAILED") != std::string::npos);
    }

    // Destroyed/stale entity fails cleanly
    {
        const ValidationReport r = WorldValidator::ValidateEntity(world, e2);
        CHECK(!r.ok);
        CHECK(!r.issues.empty());
        CHECK(r.issues[0].entity == e2);
    }

    // Registered storages pass (dense, aligned, enableable, sparse, move-only, stable-sparse, tags)
    CHECK(WorldValidator::ValidateStorage<V8Position>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8AlignedMatrix>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8EnableableDense>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8Label>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8MoveOnly>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8Immovable>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8EnableableSparse>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8DenseTag>(world).ok);
    CHECK(WorldValidator::ValidateStorage<V8SparseTag>(world).ok);

    // Unregistered component reports clear storage issue
    {
        const ValidationReport r = WorldValidator::ValidateStorage<V8Unregistered>(world);
        CHECK(!r.ok);
        CHECK(!r.issues.empty());
        CHECK(r.issues[0].category == "storage");
        CHECK(r.Format().find("V8Unregistered") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// 7. Query::Explain() (Dense, Sparse, Hybrid, Filters, Zero Predicate Side-Effects)
// ---------------------------------------------------------------------------

TEST(v08_query_explain_plans_and_no_predicate_eval) {
    World world;
    world.RegisterComponents<V8Position, V8AlignedMatrix, V8EnableableDense>();
    world.EnableChangeTracking<V8Position>();
    world.RegisterSparseComponents<V8Label, V8MoveOnly>();
    world.RegisterTag<V8DenseTag>();
    world.RegisterTag<V8SparseTag>();

    // Create two archetypes with V8Position (one also with V8DenseTag) and sparse pools of different sizes.
    std::vector<Entity> ents;
    for (int i = 0; i < 20; ++i) {
        Entity e = world.Create();
        world.Add<V8Position>(e, static_cast<float>(i), 0.f);
        world.Add<V8EnableableDense>(e, i);
        if (i % 2 == 0) {
            world.AddTag<V8DenseTag>(e);
        }
        if (i < 5) {
            world.Add<V8Label>(e, "small_" + std::to_string(i));
        }
        if (i < 12) {
            world.Add<V8MoveOnly>(e, i);
        }
        ents.push_back(e);
    }

    // 7a. Pure dense query with Without, WithAny, Optional (dense), Changed, Enableable,
    // and side-effecting Where.
    int pred_calls = 0;
    const auto dense_q = world.Query<V8Position, V8EnableableDense>()
                             .Without<V8SparseTag>()
                             .WithAny<V8DenseTag, V8SparseTag>()
                             .Optional<V8AlignedMatrix>()
                             .Changed<V8Position>(0)
                             .Where([&](const V8Position& p, const V8EnableableDense&, const V8AlignedMatrix*) {
                                 ++pred_calls;
                                 return p.x >= 0.f;
                             });

    const QueryExplainPlan dense_plan = dense_q.Explain();
    CHECK_EQ(pred_calls, 0); // Explain() MUST NOT evaluate user predicate
    CHECK(dense_plan.driver == "Dense Archetypes");
    CHECK_EQ(dense_plan.matched_archetypes, 1u);
    CHECK_EQ(dense_plan.candidate_entities, 10u);
    CHECK(dense_plan.has_predicate);
    CHECK(dense_plan.has_enable_filter);
    CHECK_EQ(dense_plan.required.size(), 2u);
    CHECK_EQ(dense_plan.excluded.size(), 1u);
    CHECK_EQ(dense_plan.any_of.size(), 2u);
    CHECK_EQ(dense_plan.optional.size(), 1u);
    CHECK_EQ(dense_plan.changed.size(), 1u);
    const std::string dense_fmt = dense_plan.Format();
    CHECK(dense_fmt.find("Dense Archetypes") != std::string::npos);
    CHECK(dense_fmt.find("not evaluated") != std::string::npos);

    // Running Count() afterwards actually evaluates the predicate.
    CHECK_EQ(dense_q.Count(), 10u);
    CHECK_EQ(pred_calls, 10);

    // 7b. Sparse-only query picks smallest sparse pool (V8Label: 5 vs V8MoveOnly: 12).
    const QueryExplainPlan sparse_plan = world.Query<V8MoveOnly, V8Label>().Explain();
    CHECK(sparse_plan.driver.find("Sparse Pool (V8Label)") != std::string::npos);
    CHECK_EQ(sparse_plan.matched_archetypes, 0u);
    CHECK_EQ(sparse_plan.candidate_entities, 5u);
    CHECK(!sparse_plan.has_predicate);

    // 7c. Hybrid query driven by smallest required sparse pool (V8Label: 5).
    // Three archetypes contain V8Position: [V8Position] (empty intermediate),
    // [V8Position, V8EnableableDense], and [V8Position, V8EnableableDense, V8DenseTag].
    const QueryExplainPlan hybrid_sparse_plan = world.Query<V8Position, V8Label>().Explain();
    CHECK(hybrid_sparse_plan.driver.find("Hybrid (Sparse Pool: V8Label") != std::string::npos);
    CHECK_EQ(hybrid_sparse_plan.matched_archetypes, 3u);
    CHECK_EQ(hybrid_sparse_plan.candidate_entities, 5u);

    // 7d. Hybrid query driven by dense archetypes when sparse appears only in filter/optional.
    const QueryExplainPlan hybrid_dense_plan =
        world.Query<V8Position>().Without<V8Label>().Optional<V8MoveOnly>().Explain();
    CHECK(hybrid_dense_plan.driver == "Hybrid (Dense Archetypes -> Sparse Filter)");
    CHECK_EQ(hybrid_dense_plan.matched_archetypes, 3u);
    CHECK_EQ(hybrid_dense_plan.candidate_entities, 20u);
    CHECK_EQ(hybrid_dense_plan.excluded.size(), 1u);
    CHECK_EQ(hybrid_dense_plan.optional.size(), 1u);
}

// ---------------------------------------------------------------------------
// 8. Scheduler Profiling (Serial, Parallel, RequireForUpdate Skips, Reset)
// ---------------------------------------------------------------------------

struct V8ProfileWriterSystem {
    using Writes = TypeList<V8Position>;
    int* runs = nullptr;
    void Execute(World& w) {
        if (runs) ++(*runs);
        w.Query<V8Position>().ForEach([](V8Position& p) { p.x += 1.f; });
    }
};

struct V8ProfileIndependentSystem {
    using Writes = TypeList<V8AlignedMatrix>;
    int* runs = nullptr;
    void Execute(World& w) {
        if (runs) ++(*runs);
        w.Query<V8AlignedMatrix>().ForEach([](V8AlignedMatrix& m) { m.m[0] += 1.f; });
    }
};

struct V8ProfileGatedSystem {
    using Reads = TypeList<V8Position>;
    using RequireForUpdate = TypeList<V8DenseTag>;
    int* runs = nullptr;
    void Execute(World&) {
        if (runs) ++(*runs);
    }
};

TEST(v08_scheduler_profiling_serial_and_parallel) {
    World world;
    world.RegisterComponents<V8Position, V8AlignedMatrix>();
    world.RegisterTag<V8DenseTag>();

    Entity e = world.Create();
    world.Add<V8Position>(e, 1.f, 2.f);
    world.Add<V8AlignedMatrix>(e);

    int writer_runs = 0;
    int indep_runs = 0;
    int gated_runs = 0;

    ekit::Scheduler sched(2);
    sched.AddSystem(V8ProfileWriterSystem{&writer_runs});
    sched.AddSystem(V8ProfileIndependentSystem{&indep_runs});
    sched.AddSystem(V8ProfileGatedSystem{&gated_runs});

    // Explicitly disabled profiling records nothing.
    sched.EnableProfiling(false);
    CHECK(!sched.IsProfilingEnabled());
    sched.RunSingleThreaded(world);
    sched.Run(world);
    CHECK_EQ(writer_runs, 2);
    CHECK_EQ(indep_runs, 2);
    CHECK_EQ(gated_runs, 0);
    {
        const SchedulerProfile p = sched.GetProfile();
        CHECK_EQ(p.frames, 0u);
        CHECK_EQ(p.systems.size(), 3u);
        for (const auto& s : p.systems) {
            CHECK_EQ(s.run_count, 0u);
            CHECK_EQ(s.skip_count, 0u);
        }
    }

    // Enable profiling: run 2 serial frames + 2 parallel frames while V8DenseTag is absent.
    sched.EnableProfiling(true);
    CHECK(sched.IsProfilingEnabled());
    sched.RunSingleThreaded(world);
    sched.RunSingleThreaded(world);
    sched.Run(world);
    sched.Run(world);

    {
        const SchedulerProfile p = sched.GetProfile();
        CHECK_EQ(p.frames, 4u);
        CHECK(p.total_frame_ms >= 0.0);
        CHECK_EQ(p.systems.size(), 3u);
        CHECK_EQ(p.systems[0].run_count, 4u);
        CHECK_EQ(p.systems[0].skip_count, 0u);
        CHECK(p.systems[0].total_ms >= 0.0);
        CHECK(p.systems[0].max_ms >= p.systems[0].last_ms);
        CHECK_EQ(p.systems[1].run_count, 4u);
        CHECK_EQ(p.systems[1].skip_count, 0u);
        CHECK_EQ(p.systems[2].run_count, 0u);
        CHECK_EQ(p.systems[2].skip_count, 4u);
        CHECK(p.systems[2].last_ms == 0.0);

        const std::string table = p.FormatTable();
        CHECK(table.find("frames=4") != std::string::npos);
        CHECK(table.find("V8ProfileWriterSystem") != std::string::npos);
        CHECK(table.find("V8ProfileGatedSystem") != std::string::npos);
    }

    // Satisfy RequireForUpdate and run parallel once more.
    world.AddTag<V8DenseTag>(e);
    sched.Run(world);
    CHECK_EQ(gated_runs, 1);
    {
        const SchedulerProfile p = sched.GetProfile();
        CHECK_EQ(p.frames, 5u);
        CHECK_EQ(p.systems[0].run_count, 5u);
        CHECK_EQ(p.systems[1].run_count, 5u);
        CHECK_EQ(p.systems[2].run_count, 1u);
        CHECK_EQ(p.systems[2].skip_count, 4u);
    }

    // ResetProfile clears counters while preserving profiling enabled state.
    sched.ResetProfile();
    CHECK(sched.IsProfilingEnabled());
    {
        const SchedulerProfile p = sched.GetProfile();
        CHECK_EQ(p.frames, 0u);
        CHECK(p.total_frame_ms == 0.0);
        for (const auto& s : p.systems) {
            CHECK_EQ(s.run_count, 0u);
            CHECK_EQ(s.skip_count, 0u);
            CHECK(s.total_ms == 0.0);
            CHECK(s.max_ms == 0.0);
            CHECK(s.last_ms == 0.0);
        }
    }
}

// ---------------------------------------------------------------------------
// 9. World::Validate / ValidateEntity / ValidateStorage + FreeList & SlotCount
// ---------------------------------------------------------------------------

TEST(v08_world_member_validate_and_freelist_conservation) {
    World world;
    world.RegisterComponents<V8Position, V8EnableableDense>();
    world.RegisterSparseComponent<V8Label>();

    std::vector<Entity> created;
    for (int i = 0; i < 12; ++i) {
        Entity e = world.Create("slot_" + std::to_string(i));
        world.Add<V8Position>(e, static_cast<float>(i), 0.f);
        world.Add<V8EnableableDense>(e, i);
        if (i % 2 == 0) {
            world.Add<V8Label>(e, "lbl");
        }
        created.push_back(e);
    }

    CHECK_EQ(world.EntitySlotCount(), 13u); // slot 0 (null) + 12 entities
    CHECK_EQ(world.FreeList().size(), 0u);
    CHECK(world.Validate().ok);
    CHECK(world.ValidateEntity(created[0]).ok);
    CHECK(world.ValidateStorage<V8Position>().ok);
    CHECK(world.ValidateStorage<V8Label>().ok);

    // Destroy 5 entities -> free list grows to 5, slot conservation holds.
    for (std::size_t i = 0; i < 5; ++i) {
        world.Destroy(created[i]);
    }
    CHECK_EQ(world.GetAliveEntityCount(), 7u);
    CHECK_EQ(world.FreeList().size(), 5u);
    CHECK_EQ(world.GetAliveEntityCount() + world.FreeList().size() + 1u, world.EntitySlotCount());
    CHECK(world.Validate().ok);
    CHECK(!world.ValidateEntity(created[0]).ok);

    // Recycle 2 slots.
    Entity r1 = world.Create("reused_1");
    Entity r2 = world.Create("reused_2");
    world.Add<V8Position>(r1, 10.f, 20.f);
    world.Add<V8Label>(r2, "reused");
    CHECK_EQ(world.FreeList().size(), 3u);
    CHECK_EQ(world.GetAliveEntityCount() + world.FreeList().size() + 1u, world.EntitySlotCount());
    CHECK(world.Validate().ok);
    CHECK(world.ValidateEntity(r1).ok);
    CHECK(world.ValidateEntity(r2).ok);
    CHECK(!world.ValidateStorage<V8Unregistered>().ok);
}

// ---------------------------------------------------------------------------
// 10. World(WorldConfig), GetMemoryStatistics(), and ClearName()
// ---------------------------------------------------------------------------

struct V8DummyEvent {
    int code = 0;
};

TEST(v08_world_config_memory_stats_and_clear_name) {
    ekit::TrackingMemoryResource tracker;
    ekit::WorldConfig cfg;
    cfg.memory_resource = &tracker;
    cfg.dense_backend = ekit::DenseStorageBackend::Chunked;
    cfg.chunk_size_bytes = 10000; // normalizes to 16384
    cfg.chunk_alignment = 100;    // normalizes to 128

    World world(cfg);
    CHECK(world.Config().memory_resource == &tracker);
    CHECK(world.Config().dense_backend == ekit::DenseStorageBackend::Chunked);
    CHECK_EQ(world.Config().chunk_size_bytes, 16384u);
    CHECK_EQ(world.Config().chunk_alignment, 128u);

    world.RegisterComponents<V8Position, V8EnableableDense>();
    world.RegisterSparseComponent<V8Label>();

    auto sub = world.Subscribe<V8DummyEvent>([](const V8DummyEvent&) {});
    (void)sub;

    Entity e1 = world.Create("alpha");
    Entity e2 = world.Create("beta");
    world.Add<V8Position>(e1, 1.f, 2.f);
    world.Add<V8EnableableDense>(e1, 5);
    world.Add<V8Label>(e1, "first_label_with_heap_allocation_content");
    world.Add<V8Position>(e2, 3.f, 4.f);

    // Populate query cache before reading memory statistics.
    CHECK_EQ(world.Query<V8Position>().Count(), 2u);

    const ekit::MemoryStatistics stats = world.GetMemoryStatistics();
    CHECK(stats.entity_memory > 0u);
    CHECK(stats.dense_component_memory > 0u);
    CHECK(stats.sparse_component_memory > 0u);
    CHECK(stats.archetype_metadata_memory > 0u);
    CHECK(stats.query_cache_memory > 0u);
    CHECK(stats.event_memory > 0u);
    CHECK_EQ(stats.reserved_memory, stats.TotalCategoryBytes());
    CHECK(stats.used_memory <= stats.reserved_memory);
    CHECK_EQ(stats.unused_capacity, stats.reserved_memory - stats.used_memory);

    // ClearName tests: named alive entity, already unnamed, dead entity, null entity.
    CHECK(world.Find("alpha") == e1);
    CHECK(world.ClearName(e1));
    CHECK(world.GetName(e1).empty());
    CHECK(world.Find("alpha") == Entity::Null);
    CHECK(!world.ClearName(e1)); // already unnamed
    CHECK(world.Validate().ok);

    // Reassign cleared name to e2.
    world.SetName(e2, "alpha");
    CHECK(world.Find("alpha") == e2);
    CHECK(world.Find("beta") == Entity::Null);
    CHECK(world.Validate().ok);

    // Dead and null entities return false cleanly.
    world.Destroy(e1);
    CHECK(!world.ClearName(e1));
    CHECK(!world.ClearName(Entity::Null));
    CHECK(world.Validate().ok);
}

// ---------------------------------------------------------------------------
// 11. v1.0.0 Regression Tests (Scheduler Profiling Safety, Sparse+Dense Changed,
//     PMR Column Routing, SparseTag StorageStatistics)
// ---------------------------------------------------------------------------

struct V8ToggleProfilingSystem {
    using Writes = TypeList<V8Position>;
    ekit::Scheduler* sched = nullptr;
    bool* get_profile_threw = nullptr;
    bool* reset_profile_threw = nullptr;

    void Execute(World&) {
        if (sched) {
            sched->EnableProfiling(true);
            try {
                (void)sched->GetProfile();
            } catch (const ekit::EkitException&) {
                if (get_profile_threw) *get_profile_threw = true;
            }
            try {
                sched->ResetProfile();
            } catch (const ekit::EkitException&) {
                if (reset_profile_threw) *reset_profile_threw = true;
            }
        }
    }
};

struct V8ThrowingProfileSystem {
    using Writes = TypeList<V8Position>;
    void Execute(World&) {
        throw std::runtime_error("intentional system failure");
    }
};

TEST(v10_regression_scheduler_mid_run_profiling_and_throw_accounting) {
    World world;
    world.RegisterComponents<V8Position, V8AlignedMatrix>();
    Entity e = world.Create();
    world.Add<V8Position>(e, 1.f, 2.f);
    world.Add<V8AlignedMatrix>(e);

    // 11a. Toggling EnableProfiling(true) mid-Run (serial & parallel) must not
    // cause OOB/crash and takes effect cleanly on the next Run. Also GetProfile()
    // and ResetProfile() must throw EkitException while Run() is active.
    {
        ekit::Scheduler sched(2);
        bool get_threw = false;
        bool reset_threw = false;
        int indep_runs = 0;
        sched.EnableProfiling(false);
        sched.AddSystem(V8ToggleProfilingSystem{&sched, &get_threw, &reset_threw});
        sched.AddSystem(V8ProfileIndependentSystem{&indep_runs});

        // Frame 1 (parallel): profiling starts false -> toggled true mid-run -> no stats recorded yet.
        sched.Run(world);
        CHECK(sched.IsProfilingEnabled());
        CHECK(get_threw);
        CHECK(reset_threw);
        CHECK_EQ(indep_runs, 1);
        {
            const SchedulerProfile p = sched.GetProfile();
            CHECK_EQ(p.frames, 0u);
            CHECK_EQ(p.systems.size(), 2u);
            CHECK_EQ(p.systems[0].run_count, 0u);
            CHECK_EQ(p.systems[1].run_count, 0u);
        }

        // Frame 2 (parallel): profiling now takes effect cleanly.
        sched.Run(world);
        CHECK_EQ(indep_runs, 2);
        {
            const SchedulerProfile p = sched.GetProfile();
            CHECK_EQ(p.frames, 1u);
            CHECK_EQ(p.systems[0].run_count, 1u);
            CHECK_EQ(p.systems[1].run_count, 1u);
        }

        // Also verify serial RunSingleThreaded mid-run toggle from false -> true.
        sched.ResetProfile();
        sched.EnableProfiling(false);
        sched.RunSingleThreaded(world);
        CHECK(sched.IsProfilingEnabled());
        CHECK_EQ(sched.GetProfile().frames, 0u);
        sched.RunSingleThreaded(world);
        CHECK_EQ(sched.GetProfile().frames, 1u);
        CHECK_EQ(sched.GetProfile().systems[0].run_count, 1u);
        CHECK_EQ(sched.GetProfile().systems[1].run_count, 1u);
    }

    // 11b. Throwing system under profiled Run must still account for run_count and frames.
    {
        ekit::Scheduler sched(1);
        sched.EnableProfiling(true);
        sched.AddSystem(V8ThrowingProfileSystem{});
        bool caught = false;
        try {
            sched.RunSingleThreaded(world);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        CHECK(caught);
        const SchedulerProfile p = sched.GetProfile();
        CHECK_EQ(p.frames, 1u);
        CHECK_EQ(p.systems.size(), 1u);
        CHECK_EQ(p.systems[0].run_count, 1u);
        CHECK(p.systems[0].total_ms >= 0.0);
    }
}

TEST(v10_regression_sparse_query_changed_dense_component) {
    World world;
    world.RegisterComponent<V8Position>();
    world.RegisterSparseComponent<V8Label>();
    world.EnableChangeTracking<V8Position>();

    Entity e1 = world.Create();
    world.Add<V8Label>(e1, "keep_dense");
    world.Add<V8Position>(e1, 1.f, 0.f);

    Entity e2 = world.Create();
    world.Add<V8Label>(e2, "remove_dense");
    world.Add<V8Position>(e2, 2.f, 0.f);

    Entity e3 = world.Create();
    world.Add<V8Label>(e3, "never_had_dense");

    const ekit::ChangeVersion baseline = world.GetChangeVersion();

    // Modify V8Position on both e1 and e2.
    world.Get<V8Position>(e1).x = 10.f;
    world.MarkChanged<V8Position>(e1);
    world.Get<V8Position>(e2).x = 20.f;
    world.MarkChanged<V8Position>(e2);

    // Explain() must report a Hybrid driver with matched_archetypes > 0 (not Sparse Pool).
    const auto q = world.Query<V8Label>().Changed<V8Position>(baseline);
    const QueryExplainPlan plan = q.Explain();
    CHECK(plan.driver.find("Hybrid") != std::string::npos);
    CHECK(plan.matched_archetypes > 0u);

    // Both e1 and e2 match before removal.
    CHECK_EQ(q.Count(), 2u);

    // Remove V8Position from e2 AFTER modifying it: e2 must NOT falsely match!
    world.Remove<V8Position>(e2);

    std::vector<Entity> matched;
    world.Query<V8Label>().Changed<V8Position>(baseline).ForEach(
        [&](Entity e, const V8Label&) { matched.push_back(e); });
    CHECK_EQ(matched.size(), 1u);
    CHECK(matched[0] == e1);
    CHECK_EQ(world.Query<V8Label>().Changed<V8Position>(baseline).Count(), 1u);
}

TEST(v10_regression_pmr_world_column_routing_and_sparse_tag_stats) {
    ekit::TrackingMemoryResource tracker;
    {
        ekit::WorldConfig cfg{};
        cfg.memory_resource = &tracker;
        World world(cfg);
        world.RegisterComponents<V8Position, V8AlignedMatrix>();
        world.RegisterSparseTag<V8SparseTag>();

        for (int i = 0; i < 64; ++i) {
            Entity e = world.Create();
            world.Add<V8Position>(e, static_cast<float>(i), static_cast<float>(i));
            if (i % 2 == 0) {
                world.Add<V8AlignedMatrix>(e);
            }
            if (i < 15) {
                world.AddTag<V8SparseTag>(e);
            }
        }

        // Dense archetype column allocations are routed through tracker.
        CHECK(tracker.CurrentBytes() > 0u);
        CHECK(tracker.ActiveAllocations() > 0u);

        const ekit::MemoryStatistics mem = world.GetMemoryStatistics();
        CHECK(mem.active_allocations > 0u);
        CHECK(mem.total_allocations > 0u);
        CHECK_EQ(mem.active_allocations, tracker.ActiveAllocations());
        CHECK(mem.dense_component_memory > 0u);

        // World::GetStorageStatistics<SparseTag>() must report accurate count, capacity, and bytes.
        const ekit::StorageStatistics tag_stats = world.GetStorageStatistics<V8SparseTag>();
        CHECK(tag_stats.kind == ekit::StorageKind::SparseTag);
        CHECK_EQ(tag_stats.count, 15u);
        CHECK(tag_stats.capacity >= 15u);
        CHECK(tag_stats.memory_bytes > 0u);
    }

    // All PMR-backed column allocations must be released when World is destroyed.
    CHECK_EQ(tracker.CurrentBytes(), 0u);
    CHECK_EQ(tracker.ActiveAllocations(), 0u);
}

} // namespace
