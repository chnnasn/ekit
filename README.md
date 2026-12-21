# Ekit

[English](README.md) | [简体中文](README.zh-CN.md)

**Ekit** is a header-only **C++20 ECS** (Entity-Component-System) library for game
engines. It combines dense archetype columns and per-type paged sparse sets with a fluent API influenced by
C# LINQ and Unity DOTS. The project focuses on keeping common ECS operations readable
while avoiding type erasure and per-entity virtual dispatch in query iteration.

[EnTT](https://github.com/skypjack/entt) is a mature, feature-rich ECS library. Ekit is
smaller and covers a narrower feature set, with more emphasis on explicit registration
and fluent queries. The appropriate choice depends on the requirements of the project.

## Design philosophy

1. **Explicit over implicit**
   - Declare components with `EKIT_COMPONENT(T)` or specialize `ekit::IsComponent<T>` for an external type. Explicitly register the chosen storage in each World before use.
   - Using an undeclared component produces a readable `static_assert`; using an
     unregistered one throws a clear `EkitException` telling you exactly what to call.
   - Systems declare their data dependencies (`Reads` / `Writes`) inside the class.

2. **Fluent & modern API (C# LINQ + Unity DOTS)**
   - PascalCase methods: `world.Create()`, `world.Query<Ts...>().ForEach(...)`.
   - Systems are classes with an `Execute(World&)` method, like Unity DOTS.

3. **Readable diagnostics and typed interfaces**
   - No template error storms: `static_assert` and `if constexpr` produce precise errors.
   - Entities are strong-typed, generation-based handles (never bare `uint32_t`).
   - The fluent query chain is composed at compile time, without type erasure or
     per-entity virtual calls.

4. **Core architecture**
   - Dense archetypes, sparse sets, a dependency-aware parallel scheduler, named entities, and an
     event system provide building blocks for declarative auto-parallelization, editor
     integration, and network synchronization.

## Quick start

```cpp
#include <ekit/ekit.hpp>

struct Position {
    float x = 0.f;
    float y = 0.f;
    EKIT_COMPONENT(Position);
};

struct Velocity {
    float vx = 0.f;
    float vy = 0.f;
    EKIT_COMPONENT(Velocity);
};

int main() {
    ekit::World world;
    world.RegisterComponents<Position, Velocity>();

    auto ship = world.Create("ship");
    world.Add<Position>(ship, 10.f, 5.f);
    world.Add<Velocity>(ship, 2.f, 0.f);

    const float dt = 1.f / 60.f;
    world.Query<Position, Velocity>()
         .ForEach([dt](Position& p, Velocity& v) {
             p.x += v.vx * dt;
             p.y += v.vy * dt;
         });
}
```

## Write it like C#

For the 90% case, `World` exposes C#-style shortcuts so you do not have to spell
out a full fluent query:

```cpp
world.RegisterComponents<Position, Velocity>();

// Count entities that have all of these components
std::size_t movers = world.Count<Position, Velocity>();

// Update them in one call (C#: foreach (var e in view))
world.ForEach<Position, Velocity>([](Position& p, Velocity& v) {
    p.x += v.vx;
    p.y += v.vy;
});

// Parallel scalar update
ekit::ThreadPool pool(0); // 0 == hardware concurrency
world.ForEachParallel<Position, Velocity>(pool, [](Position& p, Velocity& v) {
    p.x += v.vx;
});

// SoA batch update (dense components only, raw aligned pointers)
world.ForEachBatch<Position, Velocity>([](Position* p, Velocity* v, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        p[i].x += v[i].vx;
    }
});
```

Every shortcut is literally `Query<Ts...>().Method(...)`, so you can always drop
back to the full fluent chain (`Where` / `With` / `Without` / `Optional`) when you
need filters:

```cpp
world.Query<Position, Velocity>()
     .With<Renderable>()
     .Without<Disabled>()
     .Where([](Position&, Velocity&, Renderable&) { return true; })
     .ForEach([](ekit::Entity e, Position& p, Velocity& v, Renderable&) {
         // ...
     });
```

A runnable tour of the ergonomic surface lives in
[`examples/ergonomic.cpp`](examples/ergonomic.cpp); build it with the
`ekit_ergonomic` target.
## Features

- **Entity** — strong-typed, generation-based handle with dangling-handle safety
  (`Entity::Null`, `IsAlive`, automatic slot recycling with generation bumps).
- **Component** — declare a component with the macro or specialize `ekit::IsComponent<T>` for an external type. `RegisterComponent<T>()` uses dense archetype columns for trivially copyable types. `RegisterSparseComponent<T>()` uses per-type paged storage and supports owning components.
- **World** — entity `Create / CreateMany / CreateWith / CreateManyWith / Destroy / DestroyMany`, component `Add / Emplace / AddRange / Set / AddOrReplace / Get / TryGet / Has / HasAll / HasAny / Remove / RemoveRange / Patch / Edit / ClearComponent / TrimExcess / GetStorageStatistics`, zero-size tags (`EKIT_TAG`, `RegisterTag / RegisterSparseTag / AddTag / RemoveTag / HasTag`), opt-in change/removal tracking (`EnableChangeTracking / MarkChanged / DidChange / Removed`), enableable components (`EKIT_ENABLEABLE`, `Enable / Disable / SetEnabled / IsEnabled`), world resources (`EKIT_RESOURCE`, `RegisterResource / GetResource / TryGetResource / SetResource / RemoveResource`), `GetStatistics`, named entities, batch registration, `ClearAll`.
- **Query** — fluent queries with `Where / With / WithAny / WithTag / Without / WithoutTag / Optional / Changed / Enabled / Disabled / IncludeDisabled / Skip / Take / Compile / ForEach / Count / Any / Empty / FirstOrNull / ToEntities / CopyEntitiesTo / Sum / Min / Max / Reduce`,
  iterating the smallest matching storage with O(1) / O(archetypes) fast paths:
  ```cpp
  world.Query<Position, Velocity>()
       .With<Renderable>()
       .Without<Disabled>()
       .Optional<Health>()
       .Where([](Position& p, Velocity& v, Renderable&, Health* hp) {
           return hp == nullptr || hp->hp > 0;
       })
       .ForEach([](ekit::Entity e, Position& p, Velocity& v, Renderable&, Health* hp) {
           // ...
       });
  ```
  Required components are passed by reference; optional components as pointers
  (`nullptr` when absent); the `Entity` handle is optional and comes first.
- **Data-parallel query & thread pool** — `ekit::ThreadPool` plus
  `Query::ForEachParallel(pool, fn)` split the smallest storage into chunks and run
  them concurrently (dynamic atomic work stealing, so per-entity cost stays balanced).
  The callback must only touch the entity's own components:
  ```cpp
  ekit::ThreadPool pool(0);                 // 0 == hardware concurrency
  world.Query<Position, Velocity>()
       .ForEachParallel(pool, [](Position& p, Velocity& v) { p.x += v.vx; });
  ```
- **System & Scheduler** — systems declare `Reads` / `Writes` and optional `ReadResources` / `WriteResources`; the scheduler builds a
  unified component + resource dependency DAG and executes independent systems in parallel on an internal thread pool. Reactive systems declare `Observe` + `OnAdded / OnChanged / OnRemoved` via `Scheduler::AddReactiveSystem`:
  ```cpp
  struct GravitySystem {
      using Writes = ekit::TypeList<Velocity>;
      void Execute(ekit::World& world) {
          world.Query<Velocity>().ForEach([](Velocity& v) { v.vy -= 9.8f; });
      }
  };

  ekit::Scheduler scheduler(4);           // 0 == hardware concurrency
  scheduler.AddSystem(GravitySystem{})
           .AddSystem(MoveSystem{});
  scheduler.Run(world);                   // or RunSingleThreaded(world)
  ```
  Declare at least one of `Reads` and `Writes`. Use `Reads = ekit::TypeList<>` for a system with no component access.
  The default ordering runs producers before consumers. Systems that both update a component
  run in registration order when their other dependencies permit it. Contradictory dataflow raises an exception.
  Use `Scheduler(4, ScheduleOrder::Registration)` to order all conflicting accesses by registration.
- **Event & Reactive Observer** — `world.Subscribe<T>(handler)` / `world.SubscribeScoped<T>(handler)` (RAII) / `world.Emit<T>(args...)` with allocation-free intrusive-list unsubscribe, thread-safe deferred `Enqueue<T>` / `FlushEvents<T>`, and deduplicating `world.Observe<T>().OnAdd().OnUpdate().OnRemove()`:
  ```cpp
  struct HitEvent { int damage; ekit::Entity target; };
  auto sub = world.SubscribeScoped<HitEvent>(
      [](const HitEvent& ev) { /* ... */ });
  world.Emit<HitEvent>(10, target);
  ```
- **CommandBuffer** — chunked-arena deferred structural edits (`Create`, `Destroy`, `Add`, `Set`, `Remove`, `Patch`, `SetName`), strong-typed `DeferredEntity` handles, and lock-free `AsParallelWriter()` with deterministic `At(sort_key)` ordering:
  ```cpp
  ekit::CommandBuffer commands(world);
  auto writer = commands.AsParallelWriter();
  world.Query<Health>().ForEachParallel(pool, [&](ekit::Entity e, const Health& h) {
      if (h.hp <= 0) writer.Destroy(e);
  });
  commands.Playback();
  ```

Each concurrent caller should build its own query object. Queries share World-level plans,
but each query maintains its own bindings and predicate. A const World supplies read-only
component references and optional pointers.

## Scene integration

### Component lifecycle

Register components before connecting handlers. A renderer or physics system can collect changed handles like this.

```cpp
ekit::World world;
world.RegisterSparseComponents<Position, Velocity>();
std::vector<ekit::Entity> dirty;
auto changed = [&](ekit::Entity e) { dirty.push_back(e); };
auto created = world.OnConstruct<Position>().Connect(changed);
auto updated = world.OnUpdate<Position>(changed);
auto removed = world.OnDestroy<Position>([](ekit::World& w, ekit::Entity e) {
    const auto& position = w.Get<Position>(e);  // still readable
});
auto player = world.Create("player");
world.AddOrReplace<Position>(player, 1.f, 2.f);
world.Patch<Position>(player, [](Position& p) { p.x += 1.f; });
world.Destroy(player);
created.Unsubscribe();
updated.Unsubscribe();
removed.Unsubscribe();
```

| Operation | Synchronous notification |
| --- | --- |
| `Add`, `Emplace`, first `Set` or `AddOrReplace` | `OnConstruct` after successful insertion |
| Replace a component or complete a `Patch` | `OnUpdate` after the write. Direct reference edits are silent |
| `Remove`, `ClearComponent`, `Destroy`, `ClearAll` | `OnDestroy` before removal. Entity destruction preserves the name and all sibling components during callbacks |

World destruction skips callbacks. Call `ClearAll()` explicitly while listeners and their dependencies are alive if shutdown needs notifications.
Exceptions propagate. Inserts and replacements remain committed, and a throwing destroy handler leaves the current component in place.
Bulk operations do not roll back completed work. Parallel writes can invoke listeners concurrently. Synchronize shared handler state and connect or disconnect only with exclusive World access.

### References and structural changes

Ordinary sparse removal can move the last component. For stable addresses across removal of other entities,
declare `EKIT_STABLE_SPARSE_COMPONENT(Body);` in place of `EKIT_COMPONENT(Body);` and call
`world.RegisterSparseComponent<Body>()`. External components can specialize `ekit::StableSparse<Body>` to
`std::true_type`. This adds an index lookup and retains reusable slots. Removing the component itself or clearing
its storage invalidates its references. Use `Add` and `Patch` for immovable components.

World rejects structural changes during query iteration, `ForEachEntity`, `Patch` and lifecycle callbacks with
`EkitException`. Existing component values remain writable. Play back scene commands after iteration or collect a
snapshot of handles first. Structural writes still require exclusive access. Use World operations for membership
changes to keep masks and notifications in sync, reserving low-level storage access for data reads and writes.

```cpp
for (auto e : world.Query<Position>().Without<Velocity>().ToEntities()) {
    if (world.IsAlive(e)) world.Destroy(e);
}
```

### 32-bit picking

Create an `ekit::PickingMap pixels(world)` for each picking pass. Write `pixels.Add(e)` to a signed 32-bit
target cleared to `-1`. Keep that pass's table with its readback, since IDs start at zero in each table.
`pixels.Resolve(world, id)` returns `Entity::Null` for an invalid pixel, dead or recycled handle, or a different World.
Use application UUIDs for persistent scene data.

## Integration

Header-only component, event and World identifiers can be allocated separately in different
DLLs or shared objects. Keep registration and operations on a World in the same module,
and use application-defined IDs for data exchanged across module boundaries.

Header-only, zero runtime dependencies:

- **CMake**
  ```cmake
  add_subdirectory(ekit)
  target_link_libraries(app PRIVATE ekit::ekit)
  ```
- **Manual**: add `include/` to your include path and `#include <ekit/ekit.hpp>`.

Requires C++20 (MSVC 19.29+, GCC 11+, Clang 14+).

When integrated with `add_subdirectory`, the tests and examples are disabled by default. Enable `EKIT_BUILD_TESTS`, `EKIT_BUILD_EXAMPLES` or `EKIT_BUILD_BOIDS` to build the corresponding targets.

## Case study: Boids

`examples/boids/` is a flocking simulation built on ekit. It demonstrates
explicit component registration, fluent queries, systems with `Reads/Writes`
declarations, the parallel scheduler (four boid-rule systems run concurrently),
spatial-hash neighbor queries, and a two-phase frame pipeline:

```bash
# Real-time window (GLFW + OpenGL, GPU rendering). GLFW is NOT part of this
# repo: clone https://github.com/chnnasn/glfw outside the repo, then:
cmake -S . -B build -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=ON -DEKIT_GLFW_ROOT=E:/Github/glfw
cmake --build build --config Release --target ekit_boids_live
./build/examples/boids/Release/ekit_boids_live.exe --boids 220    # SPACE pause, R reset, ESC quit

# Headless: PPM frames -> animated GIF
cmake --build build --config Release --target ekit_boids
./build/examples/boids/Release/ekit_boids.exe --boids 220 --frames 180
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Fps 30   # -> boids.gif
```

See [examples/boids/README.md](examples/boids/README.md) for details.

## Benchmark results

Release measurements from 2026-12-05 use ekit `92ba919`, MSVC, and an Intel Core i7-14650HX. Times are medians of the last five of six rounds.

| Workload | Result |
| --- | --- |
| Scan 100,000 entities | Reusing a two-component query for 200 updates took 15.84 ms with dense storage and 135.44 ms with sparse storage. |
| Repeatedly add and remove a tag | Ten passes over the same 100,000 entities took 24.02 ms with sparse storage and 228.96 ms with dense storage. |
| Simulate 10,000 boids | Moving from four to 24 threads changed scheduler time from 33.35 to 35.07 ms/step. Parallel queries with a parallel grid went from 26.18 to 9.11 ms/step. |
| Compare with EnTT 4.0.0 | At 10,000 boids and four threads in the comparison executable, median paired ekit/EnTT time ratios were 1.365 for system scheduling and 0.931 for query-level parallelism. |

Sequential updates and frequent changes in component membership favor different storage layouts. The Boids timings also include neighbor search, grid rebuilds and scheduling. The cross-library ratios apply to this simulation configuration. [Methods and source data](benchmarks/README.md) · [Full Boids comparison](benchmarks/boids_retest.md)

![Boids speedup by thread count for the two execution paths](benchmarks/chart_boids_current_speedup.en.png)

## Build and test

Both Release test executables passed ten consecutive runs. Each run of the main suite executed 112 cases and passed 628,968 checks (including 105,000 randomized ECS consistency operations across three seeds). The allocation-failure suite executed four cases and passed 167 checks per run.

- v0.3.0 tests cover zero-size dense & sparse tags (`EKIT_TAG`, `WithTag`/`WithoutTag`), opt-in change & removal tracking (`EnableChangeTracking`, `Edit<T>`, `Changed<T>`, `Removed<T>`), enableable components (`EKIT_ENABLEABLE`, `IncludeDisabled`, `Enabled`/`Disabled`), world resources (`EKIT_RESOURCE`) with Scheduler `ReadResources`/`WriteResources` dependency & cycle analysis, thread-safe deferred events (`Enqueue`/`FlushEvents`), reactive observers & `ReactiveSystem`, and `World::GetStatistics()`.

- v0.2.0 tests cover bulk entity creation/destruction (`CreateMany`, `DestroyMany`, `CreateWith`, `CreateManyWith`), `AddRange`/`RemoveRange`, low- and high-coverage sparse `ClearComponent`, `TrimExcess`, `WithAny`, `Skip`/`Take`, `Any`/`Empty`/`FirstOrNull`, `CopyEntitiesTo`, `Compile`, `Sum`/`Min`/`Max`/`Reduce`, `SubscribeScoped`, dynamic topological scheduling, `CommandBuffer` (serial, deferred, parallel, error recovery), and a multi-seed reference-model consistency oracle.
- Scene integration tests cover lifecycle ordering, disconnected handlers, stable sparse addresses, stale picking IDs and deferred structural edits.
- Entity destruction and `ClearAll` invalidate stale handles. Dense, sparse and mixed queries cover read-only access, optional components and batch boundaries.
- Scheduler regression tests check ordering when systems update the same component. Parallel query tests check that each entity is visited exactly once.
- Allocation-failure tests inject exceptions during named entity creation, bulk creation, and system scheduling, then verify rollback, completion of submitted work and successful retries.

See [v0.2.0 performance comparison](benchmarks/v02_comparison.md) for baseline (`b037eec`) vs v0.2.0 measurements.

```powershell
cmake -S . -B build_test -DEKIT_BUILD_TESTS=ON -DEKIT_BUILD_BOIDS=OFF
cmake --build build_test --config Release --target ekit_tests ekit_allocation_tests
ctest --test-dir build_test -C Release --output-on-failure --repeat until-fail:10
```

## Project layout

```
include/ekit/
  core.hpp        exceptions, TypeList, type ids
  entity.hpp      Entity (generation-based handle)
  picking.hpp     per-pass mapping from signed 32-bit pixel IDs to full handles
  component.hpp   EKIT_COMPONENT, Archetype (SoA) + ComponentStorage (sparse set)
  query.hpp       fluent Query (Where / With / Without / Optional / ForEach / ForEachBatch / ForEachParallel)
  stream.hpp      ScratchSoa<Ts...> collect-then-batch staging buffer
  parallel.hpp    reusable ThreadPool + chunked ParallelFor
  world.hpp       World, component CRUD, bulk creation, named entities, events, C#-style shortcuts
  command_buffer.hpp  CommandBuffer, DeferredEntity, ParallelWriter (chunked arena)
  system.hpp      system interface + Reads/Writes extraction
  scheduler.hpp   dependency-graph scheduler + thread pool
  ekit.hpp        unified entry point

examples/
  basic.cpp       classic system/query simulation
  ergonomic.cpp   the "write it like C#" tour
  boids/          GLFW boids case study + EnTT comparison
```
## Roadmap

- [x] Entity / Component / World core (dense archetype SoA + sparse-set storage)
- [x] Fluent Query with `Where / With / Without / Optional`
- [x] System `Reads/Writes` + parallel Scheduler
- [x] Event system (`Subscribe` / `Emit`)
- [x] Archetype chunks (SoA) + stream/batch processing
- [x] Unit tests + benchmark vs `entt`
- [ ] CMake package config (`find_package(ekit)`)

## License

[MIT](LICENSE) © 2026 chnnasn

### Owning sparse components

Dense components must be trivially copyable. Register components containing
`std::string`, containers, or resource owners with `RegisterSparseComponent<T>()`.
Default sparse components must be move assignable for swap removal. Their constructor arguments are supplied at insertion.
Sparse storage uses paged storage: appending preserves existing component references.
Swap-and-pop removal invalidates references to the removed component and the last
component moved into its slot; clearing or destroying the world invalidates all
references. Structural mutation during query iteration is not supported.
A type cannot switch between dense and sparse storage within the same world.

### Choosing storage and reserving capacity

Keep frequently added/removed components and resource owners sparse. Dense storage
is appropriate for trivially copyable components that are iterated often and rarely
added or removed. Audit retained pointers/references before moving a component
(including Transform) to dense storage: column growth, reserve, and archetype moves
can invalidate them. Sparse storage preserves references on append and reserve,
but its swap-and-pop removal is **not** fully reference-stable.

```cpp
world.RegisterSparseComponent<Position>();
world.RegisterSparseComponent<Velocity>();
world.ReserveEntities(100000);
world.ReserveSparseComponent<Position>(100000);
world.ReserveSparseComponent<Velocity>(1000);
auto moving = world.Query<Position, Velocity>();
moving.ForEach([](Position& p, Velocity& v) { /* update */ });
```

`ReserveEntities` reserves total entity capacity and the empty archetype.
`ReserveSparseComponent<T>` reserves the pool's entity and sparse-index arrays
and allocates uninitialized component pages without constructing components. Call
`ReserveEntities` first to size the sparse index reservation for the entity range.
`ReserveArchetype<Ts...>(capacity)` reserves one exact dense signature; reserve
intermediate signatures as well when using successive `Add` calls.

Sparse components use fixed pages with a power-of-two element count targeting
4 KiB (one element per page for larger types). Appending and reserving never move
live components. Removing components destroys them immediately but retains page
capacity for reuse; `ClearComponent`, `ClearAll`, or storage destruction releases
the component pages. This trades retained peak capacity and per-pool page slack
for fewer allocations during churn. See the [random-access/creation study](benchmarks/random_create.md)
for the original paging measurements and safety checks.

Queries with required sparse components (including `With`) start from the smallest
required sparse pool. `Optional` and `Without` never select the driving pool.
`CandidateCount()` reports the candidates before filters. Without required sparse
components, queries scan matching archetypes. Required/optional component pointers
are resolved once per candidate and shared by `Where` and the scalar callback.

Reuse a query object to retain its pool bindings and matching archetype/column
metadata. Registration and newly created archetypes invalidate that metadata;
pool sizes and entity locations are read anew on each execution. Cached bindings
do not retain column data pointers, so reservation and relocation between calls
are supported. Do not structurally mutate the world inside a query callback or
concurrently with execution. A query must not outlive its world; concurrent calls
on the same query object require external synchronization. Iteration order is not
guaranteed. Scalar parallel queries use the same candidate selection as serial ones.

Scalar execution specializes by storage kind: dense-only queries bind column
bases once per archetype and execution, while all-sparse queries skip entity
archetype/row lookup and access the driving component directly by pool position.
Mixed queries keep their membership checks. World component access reuses the
validated type ID internally; entity generation and registration checks remain.
See the [access-path comparison](benchmarks/access_paths.md) against `3e0daa8`.

See [sparse query measurements](benchmarks/sparse_query.md) for the 1%, 10%, and
100% coverage checks and their limits.
