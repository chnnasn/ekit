# Changelog

All notable changes to ekit are documented in this file.
The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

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

[Unreleased]: https://github.com/chnnasn/ekit/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/chnnasn/ekit/releases/tag/v0.1.0
