# Changelog

All notable changes to ekit are documented in this file.
The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.0] - 2026-12-21

Production **v1.0.0** release unifying the v0.1–v0.8 ECS architecture into a complete, header-only C++20 library with zero third-party runtime dependencies.

### Added

- **Cached Random Component Lookup & Hybrid Scheduler Parallelism**:
  - `World::GetComponentLookup<T>()` (`ekit::ComponentLookup<T>`, mutable & `const` overloads) caching per-type storage pointers with full 32-bit generation safety (`Get`, `TryGet`, `Has`, `IsValid`).
  - Optional `Execute(World&, ThreadPool&)` system signature (`ekit::HasPoolExecute<S>`, `ISystem::ExecuteWithPool`, `Scheduler::GetThreadPool()`) enabling zero-oversubscription hybrid system + data parallelism on the scheduler's shared `ThreadPool`.
- **World & Engine Ergonomics**:
  - `World::ClearName(Entity)` to remove an entity's registered name cleanly without destroying the entity.
- **CMake Packaging & Build Options**:
  - Full `find_package(ekit CONFIG REQUIRED)` package config and install support (`ekitConfig.cmake`, `ekitConfigVersion.cmake`, `ekitTargets.cmake`, exported `ekit::ekit` target).
  - CMake configuration options: `EKIT_INSTALL`, `EKIT_ENABLE_ASSERTS` (`AUTO`/`ON`/`OFF`), `EKIT_ENABLE_PROFILING`, `EKIT_ENABLE_VALIDATION`, and `EKIT_ENABLE_SANITIZERS`.
- **Verification & CI**:
  - End-to-end engine integration test suite (`tests/v09_engine_integration.cpp`), hot-path & hybrid scheduler suites (`tests/v10_perf_features.cpp`, `tests/v10_scheduler_hybrid.cpp`), multi-TU ODR verification (`ekit_multi_tu_tests`), and compile-fail diagnostic tests verifying readable `static_assert` messages.
  - Cross-platform GitHub Actions CI matrix covering Windows (MSVC Debug/Release, clang-cl Release), Linux (GCC Debug, GCC/Clang Release with ASan+UBSan), and macOS (AppleClang Release).

### Changed (Performance)

- **Random Access & Entity Metadata**:
  - Consolidated per-entity metadata into a single 16-byte `EntityRecord`, added a flat direct `dense_column_ptrs_` table for dense random access, packed 32-bit entity generations directly into `ComponentStorage<T>::sparse_` (bypassing `records_` on sparse `Get`/`TryGet`/`Has`), and replaced function-local static type-ID slots with C++17 `inline` variable templates.
- **Entity Creation & Dense Structural Moves**:
  - Streamlined scalar `World::Create()` and added `Archetype::PushRowUninitialized()` + inline 4/8/16-byte `CopyBytesFast` in dense archetype transitions (`AddDense`/`RemoveDense`/`AddRange`/`RemoveRange`), eliminating redundant zero-fills and runtime `memcpy` calls.
- **Scheduler Dispatch & Load Balancing**:
  - Added LPT (longest-processing-time first) ready-queue prioritization via cache-line-isolated EMA timing slots and zero-allocation parallel `RunState` reuse synchronized via an explicit release/acquire task counter.

## [0.8.0] - 2026-12-21

Diagnostics, C++20 concepts, runtime profiling, and structural validation.

### Added

- **Versioning & Compile-Time Configuration**:
  - `include/ekit/version.hpp`: `EKIT_VERSION_MAJOR`, `EKIT_VERSION_MINOR`, `EKIT_VERSION_PATCH`, `EKIT_VERSION_STRING`, `EKIT_VERSION_NUMBER`, `VersionInfo`, `kVersion`, and `GetVersion()`.
  - `include/ekit/config.hpp`: zero-overhead feature toggles (`EKIT_ENABLE_ASSERTS`, `EKIT_ENABLE_PROFILING`, `EKIT_ENABLE_VALIDATION`) and `EKIT_ASSERT(cond, msg)`.
- **C++20 Concepts** (`include/ekit/concepts.hpp`):
  - `Component`, `TagComponent`, `ComponentOrTag`, `DenseComponent`, `SparseComponent`, `EnableableComponent`, `ResourceType`, and `SystemType` aligned 1:1 with `World` and `Scheduler` compile-time requirements.
- **Diagnostics, Profiling & Validation** (`include/ekit/diagnostics.hpp`):
  - `Query::Explain()` returning `QueryExplainPlan` (required/excluded/any-of/optional/changed components, driving storage, matched archetype count, candidate entity count, formatted output).
  - Opt-in `Scheduler::EnableProfiling(bool)`, `ResetProfile()`, and `GetProfile()` returning `SchedulerProfile` / `SystemProfileEntry` with per-system last/avg/max/total timing, run/skip counts, and `FormatTable()`.
  - `World::Validate()`, `World::ValidateEntity(Entity)`, and `World::ValidateStorage<T>()` (`WorldValidator`, `ValidationReport`, `ValidationIssue`) checking entity liveness, generation/name maps, archetype/row invariants, sparse storage consistency, and enableable bitsets.
- **Tests**:
  - Diagnostics, concepts, profiling, and validation test suite (`tests/v08_diagnostics.cpp`).

## [0.7.0] - 2026-12-21

Opt-in runtime reflection, endian-explicit binary serialization, and full/delta world snapshots.

### Added

- **Runtime Reflection** (`include/ekit/reflection.hpp`):
  - Opt-in `ReflectionRegistry` with fluent `Reflect<T>(name).StableId(...).SchemaVersion(...).Field(...).Range(...).ReadOnly(...).Tooltip(...)` registration.
  - Persistent `StableTypeId` with compile-time 64-bit FNV-1a `HashStableTypeName(std::string_view)`, `SchemaVersion`, `PropertyKind`, `PropertyInfo`, and `ReflectedTypeInfo`.
  - `InspectEntity` and `InspectEntityMutable` (when the mutable callback returns `bool` and yields `true`, automatically calls `World::MarkChanged` if change tracking is enabled).
- **Binary Serialization & Snapshots** (`include/ekit/snapshot.hpp`):
  - Endian-explicit little-endian `BinaryWriter` and `BinaryReader` with strict bounds checks.
  - `ComponentSerializer<T>` with safe default serialization for trivially copyable types, explicit `static_assert` refusal for non-trivially-copyable types without specialization, and optional `Remap(T&, const SnapshotEntityMap&)` hook.
  - `WorldSnapshot` and `DeltaSnapshot` with magic headers, format versions, 64-bit FNV-1a payload checksums (`Validate()`), and self-contained `ToBytes()` / `FromBytes()` encoding.
  - `SnapshotManager` (`RegisterSerializable<T>`, `CaptureSnapshot`, `RestoreSnapshot`, `CaptureDelta`, `ApplyDelta`) supporting schema version migration, cross-entity handle remapping (`SnapshotEntityMap`), and Phase 1 structural + dry-run deserialization validation guaranteeing strong exception safety before mutating `World`.
- **Tests**:
  - Reflection, binary archive, full snapshot, delta snapshot, schema migration, and corruption-rejection suite (`tests/v07_features.cpp`).

## [0.6.0] - 2026-12-21

Per-entity dynamic buffers, scene hierarchy relationships, and prefab instantiation.

### Added

- **DynamicBuffer** (`include/ekit/dynamic_buffer.hpp`):
  - `DynamicBuffer<T, InlineCap = 8>` with Small Buffer Optimization (SBO) inline storage and automatic heap spill, supporting non-trivial, copy-only, over-aligned, and move-only element types with strong exception safety.
  - `World` and free helper APIs: `RegisterBuffer`, `IsBufferRegistered`, `AddBuffer`, `GetBuffer`, `TryGetBuffer`, `HasBuffer`, and `RemoveBuffer`.
- **Scene Hierarchy & Relationships** (`include/ekit/relationship.hpp`):
  - Built-in `Parent` and `Children` sparse components and stateless `Hierarchy` utility: `RegisterHierarchy`, `SetParent`, `RemoveParent`, `GetParent`, `GetChildren`, `ForEachChild`, `ForEachDescendant`, `DestroyHierarchy` (`DestroyHierarchyPolicy::DestroySubtree` / `OrphanChildren`), and `ValidateHierarchy`.
  - Ancestor-walk cycle prevention (`std::logic_error`) and atomic rollback on failure.
- **Prefab & Entity Cloning** (`include/ekit/prefab.hpp`):
  - `ComponentTraits<T>` with `ClonePolicy` (`Copy`, `DeepCopy`, `Shared`, `Reinitialize`, `Skip`, `RemapEntity`) plus optional custom `Clone(const T&)` and `RemapEntities(T&, const EntityRemap&)` hooks.
  - Reusable flat `EntityRemap`, `CloneRegistry` (`RegisterCloneable<T>`, `RegisterCloneables<Ts...>`, `Clone`, `BeginClone`, `CreatePrefab`, `Instantiate`, `InstantiateMany`), fluent `CloneBuilder` (`Without<Ts...>`, `WithHierarchy`, `StripPrefabTag`, `Create`, `CreateMany`), and `PrefabTag`.
- **Tests**:
  - DynamicBuffer, Hierarchy, and Prefab/Clone test suite (`tests/v06_features.cpp`).

## [0.5.0] - 2026-12-21

Custom `std::pmr` allocators, memory statistics, and opt-in Unity DOTS-style SoA chunk storage.

### Added

- **Custom Allocators & Memory Telemetry** (`include/ekit/memory.hpp`):
  - `WorldConfig` (`memory_resource`, `dense_backend`, `chunk_size_bytes`, `chunk_alignment`), `DenseStorageBackend` (`Contiguous`, `Chunked`), `MemoryCategory`, and `MemoryStatistics`.
  - `TrackingMemoryResource` (thread-safe `std::pmr::memory_resource` tracking live bytes, peak bytes, and allocation/deallocation counts) and `LinearScratchResource` (monotonic scratch arena with `Reset()` / `Release()`).
  - `World(WorldConfig)` constructor and `World::GetMemoryStatistics()`.
- **Fixed-Size SoA Chunk Storage** (`include/ekit/chunk.hpp`):
  - Opt-in `ChunkPool` (8/16/32/64 KiB presets) and `ChunkArchetype` with packed chunks, O(1) row allocation/swap-remove, `ChunkView` / `ConstChunkView`, `ForEachChunk`, `ForEachChunkChangedSince`, and chunk-level column change version tracking.
  - Full support for over-aligned columns (largest-alignment-first placement) and dedicated single-entity blocks for oversized components.
- **Tests**:
  - Allocator, memory statistics, and chunk storage test suite (`tests/v05_chunk_memory.cpp`).

## [0.4.0] - 2026-12-21

Scheduler phases, explicit ordering, system lifecycle hooks, external executors, and configurable parallel scheduling.

### Added

- **System Groups & Explicit Ordering**:
  - Built-in `SystemGroup` tags (`DefaultSystemGroup`, `InitializationGroup`, `SimulationGroup`, `LateUpdateGroup`, `PresentationGroup`, `CleanupGroup`), custom group tags, `using UpdateInGroup = ...`, and `Scheduler::AddGroup<G>()`.
  - Explicit `using UpdateBefore = TypeList<...>` and `using UpdateAfter = TypeList<...>` ordering constraints.
  - Actionable cycle diagnostics reporting exact participating systems and edge reasons (group boundaries, `UpdateBefore`/`UpdateAfter`, component dataflow, resource dataflow).
- **Lifecycle Hooks & Conditional Execution**:
  - Optional per-system `OnCreate(World&)`, `OnStart(World&)`, `OnStop(World&)`, and `OnDestroy(World&)` hooks driven by `Scheduler::Initialize(world)`, `Stop(world)`, and `Shutdown(world)` (with lazy initialization on `Run`).
  - Conditional updates via `using RequireForUpdate = TypeList<...>` (skipping `Execute` when required components or tags have zero instances).
- **External Executors & Parallel Scheduling Options**:
  - External executor integration: `Scheduler(ThreadPool&)`, `Scheduler(ITaskExecutor&)`, `Scheduler::SetExecutor(ThreadPool&)`, `SetExecutor(ITaskExecutor&)`, and custom dispatch callbacks.
  - Nested-parallelism-safe `ThreadPool::HelpWait` and `TryRunOne` with bounded recursion depth.
  - `ParallelOptions` (`ParallelScheduleMode::Auto`, `FixedBatch`, `Deterministic`; `min_batch_size`, `max_batch_size`) for `ParallelFor` and `Query::ForEachParallel`.
- **Tests**:
  - Scheduler groups, lifecycle, external executor, and parallel scheduling test suite (`tests/v04_features.cpp`).

## [0.3.0] - 2026-12-21

Incremental ECS capabilities: zero-size tags, change & removal tracking, enableable components, world resources, deferred events, reactive observers, and world statistics.

### Added

- **Zero-size Tags** (`EKIT_TAG(T)`, `IsTag<T>`):
  - `World::RegisterTag<T>()` / `RegisterTags<Ts...>()` (archetype-signature storage, 0 payload bytes, skipped during migration copies) and `World::RegisterSparseTag<T>()` / `RegisterSparseTags<Ts...>()` (`TagStorage<T>`, 0 payload bytes).
  - `World::AddTag<T>(e)`, `World::RemoveTag<T>(e)`, `World::HasTag<T>(e)`, `World::ClearTag<T>()`.
  - `Query::WithTag<Ts...>()` and `Query::WithoutTag<Ts...>()` (filter-only, never passes phantom tag arguments to callbacks; dense tags support `ForEachBatch`).
  - `CommandBuffer::AddTag<T>` / `RemoveTag<T>` (serial and parallel).
- **Change Tracking & Removal Tracking**:
  - Opt-in `World::EnableChangeTracking<T>()` and `World::EnableRemovalTracking<T>()` (zero cost for components that do not opt in).
  - `World::GetChangeVersion()`, `World::MarkChanged<T>(e)`, `World::DidChange<T>(e, since)`, RAII `World::Edit<T>(e)` (`ComponentEditGuard<T>` with `Cancel()`), `World::Removed<T>(since)`, `World::PruneRemovalLog(through)`, and `World::ClearRemovalLog<T>()`.
  - Two-level `Query::Changed<T>(since)` filter with O(1) world-level and archetype-level early skipping across serial and parallel execution.
- **Enableable Components** (`EKIT_ENABLEABLE()`, `IsEnableable<T>`):
  - Compact entity-indexed `EnableBitSet` (~12.2 KiB per 100k entities) with `World::Enable<T>(e)`, `World::Disable<T>(e)`, `World::SetEnabled<T>(e, bool)`, and `World::IsEnabled<T>(e)`.
  - Default queries automatically exclude disabled enableable components (and skip disabled optional components as `nullptr`), while `Has`/`Get`/`TryGet` remain accessible.
  - `Query::IncludeDisabled()`, `Query::Enabled<Ts...>()`, and `Query::Disabled<Ts...>()`, plus `CommandBuffer::Enable<T>` / `Disable<T>` / `SetEnabled<T>`.
- **World Resources & Scheduler Integration** (`EKIT_RESOURCE(T)`, `IsResource<T>`):
  - `World::RegisterResource<T>(args...)`, `World::GetResource<T>()`, `World::TryGetResource<T>()`, `World::HasResource<T>()`, `World::SetResource<T>(args...)`, `World::RemoveResource<T>()` supporting move-only and immovable resource types.
  - Systems can declare `using ReadResources = TypeList<...>` and `using WriteResources = TypeList<...>`; `Scheduler` analyzes component and resource dependencies in a unified DAG (including cross component/resource cycle detection).
- **Deferred Events, Reactive Observer & World Statistics**:
  - Thread-safe `World::Enqueue<T>(args...)`, `World::FlushEvents<T>()`, `World::FlushAllEvents()`, and `World::GetPendingEventCount<T>()`.
  - RAII deduplicating `World::Observe<T>().OnAdd().OnUpdate().OnRemove()` (`EntityObserver` / `ObserverBuilder<T>`) with `Collect` / `Drain`.
  - `ReactiveSystemAdapter<T>` (`MakeReactiveSystem` / `Scheduler::AddReactiveSystem`) for systems declaring `using Observe = TypeList<...>` and `OnAdded` / `OnChanged` / `OnRemoved`.
  - `World::GetStatistics()` returning `WorldStatistics`.
- **Tests & Benchmarks**:
  - Comprehensive v0.3.0 test suite (`tests/v03_features.cpp`) and incremental ECS benchmark (`benchmarks/v03_incremental_bench.cpp`).

## [0.2.0] - 2026-12-21

Performance, query ergonomics, and deferred structural mutation upgrade.

### Added

- **Bulk entity & multi-component operations**:
  - `World::CreateMany(count)` / `World::CreateMany(std::span<Entity>)` and `World::DestroyMany(std::span<const Entity>)`.
  - `World::CreateWith(Ts&&...)` and `World::CreateManyWith<Ts...>(count/span, [init])` for direct target-archetype placement without intermediate migrations.
  - `World::AddRange(entity, Ts&&...)` and `World::RemoveRange<Ts...>(entity)` for single-transition multi-component edits.
  - `World::TrimExcess()`, `World::TrimExcess<T>()`, `World::GetStorageStatistics<T>()`, and `World::Versions()`.
- **Query LINQ & fast-path upgrades**:
  - `Query::Any()`, `Query::Empty()`, `Query::FirstOrNull()`, `World::Any<Ts...>()`.
  - `Query::CopyEntitiesTo(std::vector<Entity>&)` for allocation-free reusable entity snapshots.
  - `Query::WithAny<Ts...>()` (dense archetype-level and sparse/mixed per-entity OR-group filters, chainable).
  - `Query::Skip(n)`, `Query::Take(n)`, and `Query::Compile()`.
  - Zero-intermediate-allocation aggregations: `Query::Sum`, `Query::Min`, `Query::Max`, and `Query::Reduce`.
- **CommandBuffer** (`include/ekit/command_buffer.hpp`):
  - Arena-backed deferred mutations (`Create`, `Destroy`, `SetName`, `Add`, `Emplace`, `Set`, `AddOrReplace`, `Remove`, `Patch`) with zero per-command `std::function` heap allocations.
  - Strong-typed `DeferredEntity` with generation/epoch safety and `CommandBuffer::Resolve(DeferredEntity)`.
  - Lock-free thread-local `CommandBuffer::AsParallelWriter()` with deterministic ordering (`writer.At(sort_key)`).
  - Strict playback guards (cross-world rejection, iteration rejection, re-entrancy rejection, exception preservation of unattempted commands).
- **Scoped event subscriptions**:
  - RAII `ScopedEventSubscription` and `World::SubscribeScoped<T>(handler)`.
- **Tests & Benchmarks**:
  - Dedicated v0.2.0 feature suite (`tests/v02_features.cpp`), 105,000-operation multi-seed randomized ECS consistency oracle (`tests/randomized_consistency.cpp`), and bulk creation allocation-failure rollback test (`tests/allocation_failures.cpp`).
  - v0.2.0 baseline/optimized benchmark suite (`benchmarks/v02_suite.cpp`, `benchmarks/v02_features_bench.cpp`) and bilingual comparison reports (`benchmarks/v02_comparison.md`, `benchmarks/v02_comparison.zh-CN.md`).

### Changed

- **Storage & Archetype transitions**: cached flat `Archetype::TransitionPlan` column-copy plans; low-coverage sparse `ClearComponent<T>()` and `ComponentStorage::Clear()` now scan active holders instead of the entire entity range.
- **Query execution & caching**: pre-populated lock-free `QueryCache::columns`, atomic fast-path `AcquireQueryCache()`, compact `matched_aids` lists, O(matched archetypes) / O(1) fast paths for `Count()`, `Any()`, `FirstOrNull()`, and `CopyEntitiesTo()`, plus zero-branch `ExecuteSerialFast`.
- **EventBus**: intrusive free list and pending-free list eliminate heap allocations on `Unsubscribe` (outside and inside `Emit`).
- **Scheduler**: inverted component indices + Pearce-Kelly dynamic topological ordering for writer-writer tie-breakers (~352x faster graph build for 100 shared writers), cached `serial_order` for zero-allocation serial runs (~33x faster), and reused parallel atomic indegree buffer.

### Earlier in Unreleased

- Component signals for construction, explicit updates and pre-removal reads,
  plus `AddOrReplace`, `HasAll`, `HasAny` and `RegisterSparseComponents`.
- Opt-in stable sparse slots for long-lived references and immovable components.
- `Query::ToEntities()` snapshots and per-pass `PickingMap` for 32-bit pixel IDs.
- Random-access and creation breakdown benchmark, including reservation cost and
  pool-level reads, with owning-component/page-boundary regression coverage.

### Changed

- World rejects structural operations during iteration, patch functions and
  lifecycle callbacks. Apply queued structural edits after the traversal.
- Sparse components now use allocator-backed fixed pages instead of `std::deque`.
  Growth preserves references, reserve allocates uninitialized pages, and removal
  destroys components while retaining capacity until clear/destruction.
- Entity validity compares the complete stored handle without an additional alive
  array lookup; dead slots retain their next generation with a zero index marker.
- Entity creation caches the empty archetype ID.

### Previously added

- **Data-parallel query** - `ekit::ThreadPool` and `Query::ForEachParallel(pool, fn)` split the
  smallest storage into chunks and run them concurrently with dynamic atomic work stealing.
- **Parallel spatial grid** - the Boids `SpatialGrid` now has a `BuildParallel` path (count ->
  resize -> scatter -> sort) that is bit-identical to the serial `Build`.
- **Comparison benchmark** - `ekit_boids_bench_parallel` compares the original scheduler-based
  execution against the data-parallel path and verifies deterministic state.
- **EnTT comparison with matched parallelism** - the EnTT side of `ekit_entt_compare` now uses the
  same dynamic-chunking parallel loop as `Query::ForEachParallel`, so the benchmark isolates the
  ECS layer instead of the parallelization scheme.
- **EnTT comparison with matched storage access** - the EnTT side now drives the same storage as the
  ekit query and resolves every component via `storage->get(entity)` (a sparse lookup), mirroring
  ekit's dense-array drive + per-component lookup and identical component set; `ekit-dp` measures
  ~22-31% faster than EnTT v4 at 5000-10000 boids.

### Fixed

- `Query::Where` now supports capturing lambdas and composes chained predicates with
  logical AND (previously only the last filter was kept and capturing predicates did not compile).
- `ForEachBatch` / `ForEachBatchParallel` now throw when an excluded component is sparse,
  instead of silently ignoring the exclusion.
- `ScratchSoa` columns now use `std::vector<T>` storage, guaranteeing correct alignment for
  every column type.
- `Scheduler::SetThreadCount` now recreates the worker pool so the new thread count takes
  effect on the next run.
- Documentation updated to match the dense-archetype + sparse-set dual storage backend.

## [0.1.0] - 2026-08-12

First public release.

### Added

- **Core ECS**
  - Strong-typed, generation-based `Entity` handle (`Entity::Null`, `IsAlive`, automatic slot recycling with generation bumps).
  - Explicit component declaration via `EKIT_COMPONENT(T)` and registration via `world.RegisterComponent<T>()`; undeclared/unregistered usage produces readable compile-time or runtime errors.
  - Dense archetype storage (SoA columns) plus a `ComponentStorage<T>` sparse-set backend (cache-friendly dense arrays, swap-and-pop removal).
- **World** - entity create/destroy, component `Add / Emplace / Set / Get / TryGet / Has / Remove / Patch / Clear`, named entities, batch registration, `ClearAll`.
- **Query** - fluent `Query<Ts...>()` with `Where / With / Without / Optional / ForEach / Each / Count`, composed entirely at compile time (no type erasure, no per-entity virtual calls); iterates the smallest matching storage.
- **System & Scheduler** - systems declare `Reads / Writes` in-class; the scheduler builds a dependency DAG and runs independent systems in parallel on an internal thread pool. Two writers of the same component are serialized in registration order; a cycle is reported only for genuine dependency contradictions.
- **Event** - `world.Subscribe<T>(handler)` / `world.Emit<T>(args...)` with stable subscription handles (safe to unsubscribe from inside a callback).
- **Boids case study** (`examples/boids/`) - a complete flocking simulation on ekit:
  - GLFW + OpenGL live viewer (mouse-follow flock, window-following world, SPACE / R / arrows / ESC controls).
  - Headless PPM renderer + `render.ps1` (PNG / animated GIF, with optional frame/FPS stamping).
  - `ekit_boids_bench` (boid-count x thread-count matrix) and `ekit_entt_compare` (same algorithm on EnTT v4, bit-identical state).
  - 10,000-boid recordings with runtime-FPS labels.
- **Benchmarks** (`benchmarks/`) - test conditions, raw data (txt/csv), charts, `analyze.py`, and analysis of the decline curve (super-linear per-step cost, exponent ~1.5-1.8) and the parallel stall point (speedup plateaus at 4 threads); EN + zh-CN docs.
- Unit tests (33 cases / 268 assertions) and a README in English and Simplified Chinese.

### Changed

- `EKIT_COMPONENT(T)` is now an in-class marker, so components can be declared in any namespace (previously the namespace-scope specialization failed outside the global namespace).

### Fixed

- Entity slot liveness: destroyed slots were reported as alive by `ForEachEntity` / `GetEntity` / `IsAlive`; now tracked by an explicit liveness flag.
- Scheduler: two writers of the same component no longer form a dependency cycle (serialized by registration order instead).
- Boids spatial grid sorts each cell by entity id so neighbor accumulation (and therefore the whole simulation) is fully deterministic.

[Unreleased]: https://github.com/chnnasn/ekit/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/chnnasn/ekit/releases/tag/v1.0.0
[0.8.0]: https://github.com/chnnasn/ekit/releases/tag/v0.8.0
[0.7.0]: https://github.com/chnnasn/ekit/releases/tag/v0.7.0
[0.6.0]: https://github.com/chnnasn/ekit/releases/tag/v0.6.0
[0.5.0]: https://github.com/chnnasn/ekit/releases/tag/v0.5.0
[0.4.0]: https://github.com/chnnasn/ekit/releases/tag/v0.4.0
[0.3.0]: https://github.com/chnnasn/ekit/releases/tag/v0.3.0
[0.2.0]: https://github.com/chnnasn/ekit/releases/tag/v0.2.0
[0.1.0]: https://github.com/chnnasn/ekit/releases/tag/v0.1.0
