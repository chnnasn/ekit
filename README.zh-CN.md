# Ekit

[English](README.md) | [简体中文](README.zh-CN.md)

**Ekit**（`v1.0.0`）是一个面向游戏引擎、仅包含头文件的 **C++20 ECS**（实体-组件-系统）库。它结合密集原型列存储（SoA）、按类型分页的稀疏集，以及受 C# LINQ 和 Unity DOTS 启发的显式流畅 API，侧重于提高常用 ECS 操作的可读性，并在查询迭代中避免类型擦除和逐实体虚函数调用。

[EnTT](https://github.com/skypjack/entt) 是一个成熟、功能丰富的 ECS 库。Ekit 规模较小，覆盖的功能范围也更窄，侧重显式注册和流畅查询。具体选择取决于项目需求。

## 设计理念

1. **显式优于隐式**
   - 组件可通过 `EKIT_COMPONENT(T)` 声明，外部类型也可特化 `ekit::IsComponent<T>`。使用前在 World 中显式注册所需存储。
   - 使用未声明的组件会产生易读的 `static_assert`；使用未注册的组件会抛出清晰的 `EkitException`，并明确提示需要调用的方法。
   - 系统在类中声明自己的数据依赖（`Reads` / `Writes`）。

2. **流畅的现代 API（C# LINQ + Unity DOTS）**
   - 使用 PascalCase 方法，例如 `world.Create()`、`world.Query<Ts...>().ForEach(...)`。
   - 系统是带有 `Execute(World&)` 方法的类，风格类似 Unity DOTS。

3. **可读的诊断与类型化接口**
   - 避免模板错误刷屏：通过 `static_assert` 和 `if constexpr` 给出准确错误。
   - 实体采用强类型、带世代编号的句柄，而不是裸 `uint32_t`。
   - 流式查询链在编译期组合，不使用类型擦除或逐实体虚函数调用。

4. **核心架构**
   - 密集原型和稀疏集存储、依赖感知的并行调度器、命名实体和事件系统，可作为声明式自动并行、编辑器集成和网络同步的基础组件。

## 快速开始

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

## 像写 C# 一样顺手

对于 90% 的常见场景，`World` 直接提供 C# 风格的快捷方法，不必每次都拼出完整的流式查询：

```cpp
world.RegisterComponents<Position, Velocity>();

// 统计拥有全部这些组件的实体数量
std::size_t movers = world.Count<Position, Velocity>();

// 一次调用完成更新（C#：foreach (var e in view)）
world.ForEach<Position, Velocity>([](Position& p, Velocity& v) {
    p.x += v.vx;
    p.y += v.vy;
});

// 并行标量更新
ekit::ThreadPool pool(0); // 0 == 硬件并发数
world.ForEachParallel<Position, Velocity>(pool, [](Position& p, Velocity& v) {
    p.x += v.vx;
});

// SoA 批处理更新（仅限 dense 组件，直接拿到对齐的裸指针）
world.ForEachBatch<Position, Velocity>([](Position* p, Velocity* v, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        p[i].x += v[i].vx;
    }
});
```

每个快捷方法都等价于 `Query<Ts...>().Method(...)`，因此需要过滤时随时可以退回完整的
流式链（`Where` / `With` / `Without` / `Optional`）：

```cpp
world.Query<Position, Velocity>()
     .With<Renderable>()
     .Without<Disabled>()
     .Where([](Position&, Velocity&, Renderable&) { return true; })
     .ForEach([](ekit::Entity e, Position& p, Velocity& v, Renderable&) {
         // ...
     });
```

完整的可运行示例见[`examples/ergonomic.cpp`](examples/ergonomic.cpp)，使用
`ekit_ergonomic` 目标构建。
## 功能

- **实体（Entity）**：强类型、带世代编号的句柄，可安全处理失效句柄（`Entity::Null`、`IsAlive`，槽位回收时自动递增世代编号）。
- **组件（Component）** 可通过宏声明或为外部类型特化 `ekit::IsComponent<T>`。`RegisterComponent<T>()` 将平凡可复制类型放入密集原型列；`RegisterSparseComponent<T>()` 使用按类型分页的稀疏存储，也支持持有资源的组件。
- **世界（World）**：支持通过 `WorldConfig` 配置内存资源、实体 `Create / CreateMany / CreateWith / CreateManyWith / Destroy / DestroyMany`、组件 `Add / Emplace / AddRange / Set / AddOrReplace / Get / TryGet / Has / HasAll / HasAny / Remove / RemoveRange / Patch / Edit / ClearComponent / TrimExcess / GetStorageStatistics`、每实体动态缓冲 `DynamicBuffer`（`RegisterBuffer / AddBuffer / GetBuffer`）、零大小标签（`EKIT_TAG`、`RegisterTag / RegisterSparseTag / AddTag / RemoveTag / HasTag`）、按需变更/删除追踪（`EnableChangeTracking / MarkChanged / DidChange / Removed`）、可启停组件（`EKIT_ENABLEABLE`、`Enable / Disable / SetEnabled / IsEnabled`）、全局资源（`EKIT_RESOURCE`、`RegisterResource / GetResource / TryGetResource / SetResource / RemoveResource`）、命名实体（`Create(name) / SetName / GetName / ClearName / FindByName`）、`GetStatistics`、`GetMemoryStatistics`、结构校验（`Validate / ValidateEntity / ValidateStorage<T>`）、批量注册和 `ClearAll`。
- **查询（Query）**：支持 `Where / With / WithAny / WithTag / Without / WithoutTag / Optional / Changed / Enabled / Disabled / IncludeDisabled / Skip / Take / Compile / Explain / ForEach / Count / Any / Empty / FirstOrNull / ToEntities / CopyEntitiesTo / Sum / Min / Max / Reduce` 的流畅查询，并具备 O(1) / O(Archetype 数) 快速路径：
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
  必需组件以引用传入，可选组件以指针传入（不存在时为 `nullptr`）；`Entity` 句柄是可选参数，存在时必须位于首位。
- **数据并行查询与线程池（Data-parallel Query & ThreadPool）**：`ekit::ThreadPool`（支持防嵌套死锁的 `HelpWait` / `TryRunOne`）配合
  `Query::ForEachParallel(pool, fn[, options])` 把最小存储切分成多个分块并发执行。可通过 `ekit::ParallelOptions` 配置调度策略（`ParallelScheduleMode::Auto`、`FixedBatch` 或 `Deterministic`，以及 `min_batch_size` / `max_batch_size`）。
  回调只允许读写“当前实体自己的组件”：
  ```cpp
  ekit::ThreadPool pool(0);                 // 0 == 硬件并发数
  ekit::ParallelOptions opts{.min_batch_size = 64, .mode = ekit::ParallelScheduleMode::Deterministic};
  world.Query<Position, Velocity>()
       .ForEachParallel(pool, [](Position& p, Velocity& v) { p.x += v.vx; }, opts);
  ```
- **系统与调度器（System & Scheduler）**：系统声明 `Reads` / `Writes` 以及可选的 `ReadResources` / `WriteResources`；调度器构建统一的组件+资源依赖 DAG，并通过内部线程池并行执行相互独立的系统；支持通过 `Scheduler::AddReactiveSystem` 注册声明 `Observe` 与 `OnAdded / OnChanged / OnRemoved` 的响应式系统：
  ```cpp
  struct GravitySystem {
      using Writes = ekit::TypeList<Velocity>;
      void Execute(ekit::World& world) {
          world.Query<Velocity>().ForEach([](Velocity& v) { v.vy -= 9.8f; });
      }
  };

  ekit::Scheduler scheduler(4);           // 0 表示使用硬件并发数
  scheduler.AddSystem(GravitySystem{})
           .AddSystem(MoveSystem{});
  scheduler.Run(world);                   // 也可以使用 RunSingleThreaded(world)
  ```
  系统至少声明 `Reads` 或 `Writes` 之一。不访问组件的系统可声明 `using Reads = ekit::TypeList<>`。
  默认按数据依赖执行，生产者先于消费者。两个系统都更新同一组件时，在其他依赖允许的情况下按注册顺序串行执行。
  矛盾的数据流会抛出异常。若需要按注册顺序处理所有读写冲突，使用 `Scheduler(4, ScheduleOrder::Registration)`。

  > **跨分组读 -> 清理说明：** 在默认的 `ScheduleOrder::Dependency` 模式下，组件/资源的写者会对每个读者添加硬数据流边（`writer -> reader`）。如果较早的 `SystemGroup`（如 `SimulationGroup`）读取组件 `C`，而较晚的分组（如 `CleanupGroup`）写入或清理 `C`，则分组边界边（`SimulationGroup -> CleanupGroup`）与数据流边（`CleanupGroup -> SimulationGroup`）会构成矛盾环并抛出可定位的环诊断。对于跨分组的“先读后清理”管线，请使用 `ScheduleOrder::Registration` 构造调度器，使冲突边作为软边遵循硬分组边界。
- **事件与响应式观察者（Event & Observer）**：支持 `world.Subscribe<T>(handler)` / `world.SubscribeScoped<T>(handler)`（RAII）/ `world.Emit<T>(args...)`（侵入式空闲链表无分配退订）、线程安全延迟事件 `Enqueue<T>` / `FlushEvents<T>`，以及自动去重的 `world.Observe<T>().OnAdd().OnUpdate().OnRemove()`：
  ```cpp
  struct HitEvent { int damage; ekit::Entity target; };
  auto sub = world.SubscribeScoped<HitEvent>(
      [](const HitEvent& ev) { /* ... */ });
  world.Emit<HitEvent>(10, target);
  ```
- **命令缓冲区（CommandBuffer）**：基于分块 Arena 的延迟结构修改（`Create`、`Destroy`、`Add`、`Set`、`Remove`、`Patch`、`SetName`）、强类型 `DeferredEntity` 延迟实体句柄，以及支持确定性排序（`At(sort_key)`）的无锁 `AsParallelWriter()`：
  ```cpp
  ekit::CommandBuffer commands(world);
  auto writer = commands.AsParallelWriter();
  world.Query<Health>().ForEachParallel(pool, [&](ekit::Entity e, const Health& h) {
      if (h.hp <= 0) writer.Destroy(e);
  });
  commands.Playback();
  ```

并发系统应各自创建查询对象。不同查询共享 World 的查询计划，每个对象维护自己的绑定和谓词。
通过 const World 查询时，组件引用和可选组件指针均为只读。

### 可缓存的随机访问（`ComponentLookup<T>`）

在高频随机读取循环（如空间网格邻域查找、脚本/渲染组件随机访问）中，可提前缓存组件查找器，同时保留完整的 32 位代际安全校验：

```cpp
auto positions = world.GetComponentLookup<Position>();       // 可变（或 <const Position>）
if (auto* p = positions.TryGet(entity)) { p->x += 1.f; }
Position& ref = positions.Get(entity);
bool has      = positions.Has(entity);
```

### 调度器分组、混合并行、生命周期与外部执行器（v0.4.0–v1.0.0）

通过显式阶段分组（`InitializationGroup`、`SimulationGroup`、`LateUpdateGroup`、`PresentationGroup`、`CleanupGroup` 或自定义标签结构体）组织系统，使用 `UpdateBefore` / `UpdateAfter` 约束细粒度顺序、用 `RequireForUpdate` 跳过空更新、挂载可选的 `OnCreate` / `OnStart` / `OnStop` / `OnDestroy` 钩子（`Initialize` / `Stop` / `Shutdown`）、实现可选的 `Execute(World&, ThreadPool&)` 在调度器共享线程池上进行系统级+数据级混合并行（内置 LPT 负载均衡与零分配稳态派发），并接入外部 `ThreadPool` 或 `ITaskExecutor`：

```cpp
struct PhysicsSystem {
    using UpdateInGroup = ekit::SimulationGroup;
    using Reads  = ekit::TypeList<Velocity>;
    using Writes = ekit::TypeList<Position>;
    using RequireForUpdate = ekit::TypeList<Position, Velocity>;

    void OnCreate(ekit::World&) {}
    void OnStart(ekit::World&) {}
    void Execute(ekit::World& world) {
        world.ForEach<Position, Velocity>([](Position& p, const Velocity& v) { p.x += v.vx; });
    }
    void OnStop(ekit::World&) {}
    void OnDestroy(ekit::World&) {}
};

struct CameraFollowSystem {
    using UpdateInGroup = ekit::LateUpdateGroup;
    using UpdateAfter   = ekit::TypeList<PhysicsSystem>;
    using Reads         = ekit::TypeList<Position>;
    void Execute(ekit::World&) { /* ... */ }
};

ekit::ThreadPool shared_pool(4);
ekit::Scheduler scheduler(shared_pool); // 也支持 Scheduler(my_task_executor) 或 scheduler.SetExecutor(...)
scheduler.AddGroup<ekit::InitializationGroup>()
         .AddGroup<ekit::SimulationGroup>()
         .AddGroup<ekit::LateUpdateGroup>()
         .AddGroup<ekit::PresentationGroup>()
         .AddGroup<ekit::CleanupGroup>()
         .AddSystem(PhysicsSystem{})
         .AddSystem(CameraFollowSystem{});

scheduler.Initialize(world);
scheduler.Run(world);
scheduler.Stop(world);
scheduler.Shutdown(world);
```

### 自定义分配器与 SoA 分块存储（v0.5.0）

通过 `WorldConfig` 传入自定义 `std::pmr::memory_resource`（内置 `TrackingMemoryResource` 与 `LinearScratchResource`），并通过 `World::GetMemoryStatistics()` 查看分类内存统计；按需启用 Unity DOTS 风格的定长 SoA `ChunkPool` + `ChunkArchetype`（支持 8/16/32/64 KiB 预设、超对齐列与超大组件独立块）及 Chunk 级变更跳过：

```cpp
ekit::TrackingMemoryResource tracker;
ekit::WorldConfig cfg;
cfg.memory_resource = &tracker;
ekit::World world(cfg);
auto mem = world.GetMemoryStatistics();

// 按需启用 SoA Chunk 存储
ekit::ChunkPool pool(&tracker);
ekit::ChunkArchetype chunks({
    {world.RegisterComponent<Position>(), sizeof(Position), alignof(Position)},
    {world.RegisterComponent<Velocity>(), sizeof(Velocity), alignof(Velocity)},
}, ekit::kDefaultChunkSizeBytes, &pool);

chunks.ForEachChunk([](ekit::ChunkView& chunk) {
    auto pos = chunk.ColumnSpan<Position>();
    auto vel = chunk.ColumnSpan<Velocity>();
    for (std::size_t i = 0; i < chunk.Count(); ++i) pos[i].x += vel[i].vx;
});
// 基于列版本号跳过未变更的 Chunk：
chunks.ForEachChunkChangedSince(0, last_version, [](ekit::ChunkView& chunk) { /* ... */ });
```

### DynamicBuffer、场景层级与预制体（v0.6.0）

- **DynamicBuffer**：`DynamicBuffer<T, InlineCap = 8>` 内置小缓冲优化（SBO，不超过 `InlineCap` 时零堆分配），超出后平滑迁移到堆；完整支持非平凡类型、超对齐类型与仅可移动类型。
- **层级关系（Hierarchy）**：基于显式 `Parent` / `Children` 稀疏组件，提供 `Hierarchy::RegisterHierarchy`、`SetParent`、`GetParent`、`ForEachChild`、`ForEachDescendant`、`DestroyHierarchy` 与 `ValidateHierarchy`，内置环检测与异常回滚。
- **预制体与克隆（Prefab）**：通过 `ComponentTraits<T>`（`ClonePolicy::Copy` / `DeepCopy` / `Shared` / `Reinitialize` / `Skip` / `RemapEntity`）、`CloneRegistry`、`CloneBuilder`、`PrefabTag`、`CreatePrefab`、`Instantiate` 与 `InstantiateMany` 实现带 `EntityRemap` 的层级实例化。

```cpp
struct Waypoint { float x, y; };
world.RegisterBuffer<Waypoint, 4>();
auto unit = world.Create("unit");
auto& path = world.AddBuffer<Waypoint, 4>(unit);
path.Add({1.f, 0.f});

ekit::Hierarchy::RegisterHierarchy(world);
auto squad = ekit::CreatePrefab(world, "squad_prefab");
auto member = world.Create();
ekit::Hierarchy::SetParent(world, member, squad);

ekit::CloneRegistry cloner;
cloner.RegisterCloneables<Position, Velocity>();
auto instances = cloner.InstantiateMany(world, squad, 16); // 自动移除 PrefabTag、重建层级并重映射实体引用
```

### 运行时反射与二进制快照（v0.7.0）

按需注册零开销运行时反射（`ReflectionRegistry`）用于编辑器检查器，以及显式字节序的二进制快照（`SnapshotManager`）用于存档、回滚或网络同步：

```cpp
ekit::ReflectionRegistry reflection;
reflection.Reflect<Position>("game.Position")
          .StableId(ekit::HashStableTypeName("game.Position"))
          .SchemaVersion(1)
          .Field("x", &Position::x).Range(-1000.0, 1000.0).Tooltip("世界 X 坐标")
          .Field("y", &Position::y).ReadOnly(false);

// 可变检查：回调返回 true 时自动触发 World::MarkChanged（若已启用变更追踪）
reflection.InspectEntityMutable(world, unit, [](const ekit::ReflectedTypeInfo& info, void* data) {
    (void)info; (void)data;
    return false;
});

ekit::SnapshotManager snapshots;
snapshots.RegisterSerializable<Position>(reflection); // 或显式传入 StableTypeId 与 SchemaVersion

ekit::WorldSnapshot full = snapshots.CaptureSnapshot(world);
std::vector<std::byte> wire = full.ToBytes();          // 含 FNV-1a 校验和与小端头
auto restored_snap = ekit::WorldSnapshot::FromBytes(wire);
auto entity_map = snapshots.RestoreSnapshot(target_world, restored_snap); // 阶段一干跑校验，强异常安全

// 基于变更/删除追踪的增量快照同步
auto delta = snapshots.CaptureDelta(world, full.header.world_change_version);
snapshots.ApplyDelta(target_world, delta, entity_map);
```

### 诊断、C++20 概念与版本控制（v0.8.0–v1.0.0）

- **版本与编译开关**：`version.hpp`（`EKIT_VERSION_MAJOR/MINOR/PATCH/STRING`、`ekit::GetVersion()`）与 `config.hpp`（`EKIT_ASSERT`，零开销开关 `EKIT_ENABLE_ASSERTS`、`EKIT_ENABLE_PROFILING`、`EKIT_ENABLE_VALIDATION`）。
- **C++20 概念**（`concepts.hpp`）：`ekit::Component`、`ekit::DenseComponent`、`ekit::SparseComponent`、`ekit::TagComponent`、`ekit::EnableableComponent`、`ekit::ResourceType`、`ekit::SystemType`。
- **查询计划、性能分析与结构校验**（`diagnostics.hpp`）：
  ```cpp
  auto plan = world.Query<Position, Velocity>().Without<Disabled>().Explain();
  std::cout << plan.Format();

  scheduler.EnableProfiling(true);
  scheduler.Run(world);
  std::cout << scheduler.GetProfile().FormatTable();

  auto report = world.Validate(); // 或 ValidateEntity(e) / ValidateStorage<Position>()
  EKIT_ASSERT(report.ok, report.Format().c_str());
  ```

## 场景接入

### 组件生命周期

在注册组件后连接监听器。下面的示例把变更记录交给渲染缓存或物理系统处理。

```cpp
ekit::World world;
world.RegisterSparseComponents<Position, Velocity>();
std::vector<ekit::Entity> dirty;
auto changed = [&](ekit::Entity e) { dirty.push_back(e); };
auto created = world.OnConstruct<Position>().Connect(changed);
auto updated = world.OnUpdate<Position>(changed);
auto removed = world.OnDestroy<Position>([](ekit::World& w, ekit::Entity e) {
    const auto& position = w.Get<Position>(e);  // 此时仍可读取旧值
});
auto player = world.Create("player");
world.AddOrReplace<Position>(player, 1.f, 2.f);
world.Patch<Position>(player, [](Position& p) { p.x += 1.f; });
world.Destroy(player);
created.Unsubscribe();
updated.Unsubscribe();
removed.Unsubscribe();
```

| 操作 | 同步通知 |
| --- | --- |
| `Add`、`Emplace`、首次 `Set` 或 `AddOrReplace` | 插入成功后触发 `OnConstruct` |
| 替换已有组件、成功完成 `Patch` | 写入后触发 `OnUpdate`。直接修改引用不会触发 |
| `Remove`、`ClearComponent`、`Destroy`、`ClearAll` | 移除前触发 `OnDestroy`。销毁实体时仍可读取名称及所有同实体组件 |

World 析构时不会调用监听器。需要通知时，在监听器依赖的对象仍存活期间显式调用 `ClearAll()`。
回调异常向外传播。插入或替换已生效，销毁回调抛出时当前组件仍在。批量操作不会回滚已完成的工作。
并行写入时，监听器也可能并行执行。请同步共享状态，在独占访问 World 时连接和断开监听器。

### 引用与结构修改

常规 Sparse 的交换删除可能移动最后一个组件。若脚本或物理后端需长期持有地址，在类型内使用
`EKIT_STABLE_SPARSE_COMPONENT(Body);` 替代 `EKIT_COMPONENT(Body);`，并调用 `world.RegisterSparseComponent<Body>()`。
外部组件也可特化 `ekit::StableSparse<Body>` 为 `std::true_type`。此模式多一次索引查找并保留可重用的空槽。
删除其他实体时地址不变，组件自身移除或清空后引用失效。不可移动赋值的组件用 `Add` 构造，用 `Patch` 修改。

查询、`ForEachEntity`、`Patch` 及生命周期回调期间，World 会拒绝结构修改并抛出 `EkitException`。
仍可修改已有组件的值。请在遍历后回放场景命令，或先收集完整句柄。结构写入仍需独占访问。
通过 World 执行增删，以保持成员位图和通知同步。底层存储接口只供直接访问数据。

```cpp
for (auto e : world.Query<Position>().Without<Velocity>().ToEntities()) {
    if (world.IsAlive(e)) world.Destroy(e);
}
```

### 32 位拾取

每次拾取绘制使用一张 `ekit::PickingMap pixels(world)`，将 `pixels.Add(e)` 的结果写入有符号 32 位缓冲区，
背景值为 `-1`。回读时用同一张表调用 `pixels.Resolve(world, id)`。越界、实体已销毁、代际变化或 World 已更换时返回
`Entity::Null`。每张表的编号从零开始，异步回读需保留对应帧的表。场景持久化继续使用应用自己的 UUID。

## 集成

仅头文件模式下，不同 DLL 或共享对象可能各自分配组件、事件和 World ID。请在同一模块中注册和操作同一个
World，跨模块传输的数据使用应用层定义的标识。

仅包含头文件、零运行时依赖（`v1.0.0`）：

- **CMake（`find_package`）**
  ```cmake
  # 安装一次 ekit：
  #   cmake -S ekit -B ekit/build -DEKIT_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/path/to/prefix
  #   cmake --install ekit/build
  find_package(ekit CONFIG REQUIRED)
  target_link_libraries(app PRIVATE ekit::ekit)
  ```
- **CMake（`add_subdirectory`）**
  ```cmake
  add_subdirectory(ekit)
  target_link_libraries(app PRIVATE ekit::ekit)
  ```
- **手动**：将 `include/` 加入包含路径，然后 `#include <ekit/ekit.hpp>`。

需要 C++20（MSVC 19.29+、GCC 11+、Clang 14+、AppleClang 14+）。

通过 `add_subdirectory` 接入时，测试和示例默认关闭。可用的 CMake 选项如下：

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `EKIT_INSTALL` | `ON`（独立构建） | 生成安装规则与 `ekitConfig.cmake` 包导出 |
| `EKIT_ENABLE_ASSERTS` | `AUTO` | 运行时断言（`AUTO` = Debug 开 / Release 关、`ON`、`OFF`） |
| `EKIT_ENABLE_PROFILING` | `OFF` | 定义 `EKIT_ENABLE_PROFILING=1` 以启用性能分析宏 |
| `EKIT_ENABLE_VALIDATION` | `OFF` | 定义 `EKIT_ENABLE_VALIDATION=1` 以启用额外结构校验 |
| `EKIT_ENABLE_SANITIZERS` | `OFF` | 在 GCC/Clang 测试目标上启用 ASan + UBSan |
| `EKIT_BUILD_TESTS` / `EKIT_BUILD_EXAMPLES` / `EKIT_BUILD_BOIDS` | `${EKIT_STANDALONE}` | 构建测试套件、示例或 Boids 案例 |

## 案例：Boids

`examples/boids/` 是一个基于 ekit 构建的鸟群模拟，演示了显式组件注册、流畅查询、带 `Reads/Writes` 声明的系统、并行调度器（四条规则系统并发执行）、空间哈希近邻查询和二阶段帧管线：

```bash
# 实时窗口（GLFW + OpenGL，GPU 渲染）。GLFW 不在本仓库内：
# 先在仓库外克隆 https://github.com/chnnasn/glfw，然后：
cmake -S . -B build -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=ON -DEKIT_GLFW_ROOT=E:/Github/glfw
cmake --build build --config Release --target ekit_boids_live
./build/examples/boids/Release/ekit_boids_live.exe --boids 220    # SPACE 暂停, R 重置, ESC 退出

# 无头模式：PPM 帧 -> 动画 GIF（无需 GLFW）
cmake --build build --config Release --target ekit_boids
./build/examples/boids/Release/ekit_boids.exe --boids 220 --frames 180
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Fps 30   # -> boids.gif
```

详见 [examples/boids/README.zh-CN.md](examples/boids/README.zh-CN.md)。

## 性能实测

2026-12-05 在 Intel Core i7-14650HX 上，用 MSVC Release 重测了 `92ba919`。下列耗时均取六轮中的后五轮中位数。

| 工作负载 | 本轮观察 |
| --- | --- |
| 遍历 10 万个实体 | 同一个双组件查询更新 200 遍，密集存储用时 15.84 ms，稀疏存储 135.44 ms。 |
| 反复增删标签 | 同样的 10 万个实体，增删 10 遍，稀疏存储用时 24.02 ms，密集存储 228.96 ms。 |
| 模拟 10,000 只 Boid | 从 4 线程增至 24 线程，系统调度器从 33.35 变为 35.07 ms/步，查询与网格均并行时从 26.18 变为 9.11 ms/步。 |
| 与 EnTT 4.0.0 对照 | 在独立对照程序中，10,000 只、4 线程时，ekit 调度器和 ekit 查询分块路径的耗时分别是 EnTT 的 1.365 倍和 0.931 倍（逐轮配对）。 |

频繁顺序更新和频繁改变组件组合，对存储布局的要求不同。Boids 的耗时还包含邻居搜索、网格重建和任务调度。跨库比值只描述表中指定的模拟负载。[测试方法与原始数据](benchmarks/README.zh-CN.md) · [Boids 完整对照表](benchmarks/boids_retest.zh-CN.md)

![两种 Boids 执行路径随线程数变化的加速比](benchmarks/chart_boids_current_speedup.zh.png)

## 构建与测试

两个 Release 测试程序各连续通过 10 次。常规套件含 112 个用例，单次执行通过 628,968 项检查（含 3 组随机种子共 105,000 次随机操作一致性验证）。分配失败套件含 4 个用例，单次执行通过 167 项检查。

- v0.8.0–v1.0.0 测试覆盖 C++20 概念（`concepts.hpp`）、`Query::Explain()`、`Scheduler::EnableProfiling()` / `GetProfile()`、`World::Validate()` / `ValidateEntity()` / `ValidateStorage<T>()`、`World::ClearName()`、端到端引擎集成（`tests/v09_engine_integration.cpp`）、多编译单元 ODR 链接测试（`ekit_multi_tu_tests`）及编译期失败诊断测试。跨平台 CI 覆盖 Windows（MSVC Debug/Release、clang-cl Release）、Linux（GCC Debug、GCC/Clang Release + ASan/UBSan）与 macOS（AppleClang Release）。
- v0.7.0 测试覆盖 `ReflectionRegistry`（`Reflect<T>`、`Field`/`Range`/`ReadOnly`/`Tooltip`、`InspectEntity`、`InspectEntityMutable` 自动变更标记）、显式字节序 `BinaryWriter`/`BinaryReader`、`WorldSnapshot` 与 `DeltaSnapshot`（`ToBytes`/`FromBytes`、FNV-1a 校验和）、Schema 迁移、实体重映射与损坏数据拦截（`tests/v07_features.cpp`）。
- v0.6.0 测试覆盖 `DynamicBuffer<T, InlineCap>`（SBO、堆迁移、仅可移动/超对齐类型）、`Hierarchy`（`SetParent`、防环、`ForEachChild`/`ForEachDescendant`、`DestroyHierarchy`、`ValidateHierarchy`），以及 `CloneRegistry`/`CloneBuilder`/`PrefabTag`/`InstantiateMany`（`tests/v06_features.cpp`）。
- v0.5.0 测试覆盖 `WorldConfig`、`TrackingMemoryResource`、`LinearScratchResource`、`World::GetMemoryStatistics()`，以及 `ChunkPool`/`ChunkArchetype`（`ForEachChunk`、`ForEachChunkChangedSince`、超对齐与超大组件）（`tests/v05_chunk_memory.cpp`）。
- v0.4.0 测试覆盖 `SystemGroup` 分组、`UpdateBefore`/`UpdateAfter`、可定位环诊断、`OnCreate`/`OnStart`/`OnStop`/`OnDestroy` 生命周期钩子、`RequireForUpdate`、外部 `ThreadPool`/`ITaskExecutor` 调度、防嵌套死锁 `HelpWait` 与 `ParallelOptions`（`tests/v04_features.cpp`）。
- v0.3.0 测试覆盖零大小密集/稀疏标签（`EKIT_TAG`、`WithTag`/`WithoutTag`）、按需变更与删除追踪（`EnableChangeTracking`、`Edit<T>`、`Changed<T>`、`Removed<T>`）、可启停组件（`EKIT_ENABLEABLE`、`IncludeDisabled`、`Enabled`/`Disabled`）、全局资源（`EKIT_RESOURCE`）与调度器 `ReadResources`/`WriteResources` 依赖及环检测、线程安全延迟事件（`Enqueue`/`FlushEvents`）、响应式观察者与 `ReactiveSystem`，以及 `World::GetStatistics()`。

- v0.2.0 测试覆盖批量实体创建/销毁（`CreateMany`、`DestroyMany`、`CreateWith`、`CreateManyWith`）、`AddRange`/`RemoveRange`、低/高覆盖率稀疏 `ClearComponent`、`TrimExcess`、`WithAny`、`Skip`/`Take`、`Any`/`Empty`/`FirstOrNull`、`CopyEntitiesTo`、`Compile`、`Sum`/`Min`/`Max`/`Reduce`、`SubscribeScoped`、动态拓扑调度、`CommandBuffer`（串行/延迟实体/并行/异常恢复）及参考模型随机一致性校验。
- 场景接入测试覆盖生命周期顺序、取消订阅、稀疏组件地址稳定性、过期拾取 ID 和延迟结构修改。
- 实体销毁和 `ClearAll` 后，旧句柄仍失效。密集、稀疏及混合查询覆盖只读访问、可选组件和批量边界。
- 调度器测试验证多个系统读写同一组件时的执行顺序。并行查询测试检查每个实体是否恰好被处理一次。
- 分配失败测试在创建命名实体、批量创建和调度系统时注入异常，随后验证创建回滚、已提交任务的收尾和重试结果。

详见 [v0.2.0 性能对比报告](benchmarks/v02_comparison.zh-CN.md)（基线 `b037eec` 对照 v0.2.0）。

```powershell
cmake -S . -B build_test -DEKIT_BUILD_TESTS=ON -DEKIT_BUILD_BOIDS=OFF
cmake --build build_test --config Release --parallel 4 --target ekit_tests ekit_multi_tu_tests ekit_allocation_tests
ctest --test-dir build_test -C Release --output-on-failure --repeat until-fail:10
```

## 项目结构

```
include/ekit/
  version.hpp         库版本宏与 VersionInfo / GetVersion()
  config.hpp          EKIT_ASSERT 与零开销特性开关
  core.hpp            异常、TypeList、编译期类型 ID
  entity.hpp          Entity（强类型、带世代编号的句柄）
  memory.hpp          WorldConfig、TrackingMemoryResource、LinearScratchResource、MemoryStatistics
  component.hpp       EKIT_COMPONENT / EKIT_TAG / EKIT_ENABLEABLE / EKIT_RESOURCE、Archetype（SoA）与分页 ComponentStorage
  chunk.hpp           按需启用的 Unity DOTS 风格 SoA ChunkPool、ChunkArchetype、ChunkView
  concepts.hpp        C++20 概念（Component、DenseComponent、SparseComponent、TagComponent、ResourceType、SystemType）
  diagnostics.hpp     QueryExplainPlan、SchedulerProfile、WorldValidator / ValidationReport
  parallel.hpp        ThreadPool（支持防嵌套死锁 HelpWait）、ITaskExecutor、ParallelOptions、ParallelFor
  query.hpp           流畅 Query（Where / With / WithAny / Without / Optional / Changed / Explain / ForEach / ForEachBatch / ForEachParallel）
  world.hpp           World、组件 CRUD、批量创建、标签、资源、变更/删除追踪、事件、观察者、校验
  command_buffer.hpp  CommandBuffer、DeferredEntity、ParallelWriter（分块 Arena）
  picking.hpp         按绘制批次映射 32 位拾取 ID 到完整实体句柄
  dynamic_buffer.hpp  DynamicBuffer<T, InlineCap>（支持 SBO 的每实体动态数组）
  relationship.hpp    Parent、Children 与防环场景层级工具 Hierarchy
  prefab.hpp          ComponentTraits、EntityRemap、CloneRegistry、CloneBuilder、PrefabTag
  reflection.hpp      按需 ReflectionRegistry、StableTypeId、SchemaVersion、实体检查
  snapshot.hpp        BinaryWriter / BinaryReader、ComponentSerializer、WorldSnapshot 与 DeltaSnapshot
  system.hpp          SystemGroup 标签、系统特征提取、生命周期钩子、ReactiveSystemAdapter
  scheduler.hpp       依赖图调度器、分组、性能分析与外部执行器派发
  stream.hpp          ScratchSoa<Ts...> 收集后批处理暂存缓冲
  ekit.hpp            单头文件统一入口

examples/
  basic.cpp       经典系统/查询模拟
  ergonomic.cpp   "像写 C# 一样"的完整示例
  boids/          GLFW boids 案例 + EnTT 对比
```
## 路线图

- [x] Entity / Component / World 核心（dense archetype SoA + 稀疏集存储）
- [x] 流畅 Query（`Where / With / Without / Optional`）
- [x] 系统 `Reads/Writes` + 并行 Scheduler
- [x] 事件系统（`Subscribe` / `Emit`）
- [x] Archetype 分块（SoA）+ 流处理/批处理
- [x] 单元测试 + 与 `entt` 对比基准
- [x] 零大小标签、变更/删除追踪、可启停组件、全局资源与响应式观察者（v0.3.0）
- [x] SystemGroup 分组、显式排序、生命周期钩子、外部执行器与 ParallelOptions（v0.4.0）
- [x] 自定义 `std::pmr` 分配器、内存统计与按需 SoA 分块存储（v0.5.0）
- [x] `DynamicBuffer`（SBO）、`Hierarchy` 层级关系与 `Prefab` / `CloneRegistry` 实例化（v0.6.0）
- [x] 按需 `ReflectionRegistry` 与支持迁移的二进制 `WorldSnapshot` / `DeltaSnapshot`（v0.7.0）
- [x] C++20 概念、`Query::Explain()`、`Scheduler` 性能分析与 `World::Validate()`（v0.8.0）
- [x] CMake 包配置（`find_package(ekit CONFIG REQUIRED)`）与跨平台 CI（v1.0.0）

## 许可证

[MIT](LICENSE) © 2026 chnnasn

## 稀疏存储与批量创建容量

资源组件和频繁增删的组件继续使用 `RegisterSparseComponent<T>()`。默认稀疏组件需要支持移动赋值，以便执行交换删除。插入时可以传入构造参数。当前实现按 2 的幂次元素数量分页，
每页目标大小为 4 KiB；大于该大小的类型每页放一个元素。追加和预留容量不会移动已有组件。
删除会立即执行析构，但保留页面容量供复用；交换删除仍可能使被删除组件和被移入的池尾组件引用失效。
`ClearComponent`、`ClearAll` 或存储析构会释放组件页。
这是以峰值容量保留及每池末页空余空间，换取更少的反复分配。

```cpp
world.RegisterSparseComponent<Position>();
world.RegisterSparseComponent<Velocity>();
world.ReserveEntities(100000);
world.ReserveSparseComponent<Position>(100000);
world.ReserveSparseComponent<Velocity>(100000);
```

`ReserveEntities` 预留实体索引与空 archetype 的容量；`ReserveSparseComponent<T>` 预留组件池的
实体和稀疏索引数组，并分配尚未构造组件的页面。先预留实体容量，才能为稀疏索引预留相应范围。
`ReserveArchetype<Ts...>` 为一个精确的密集组件组合预留容量，连续 Add 时也要考虑中间组合。
密集存储仍要求平凡可复制类型；迁移 Transform 等组件前需要审计外部引用，不能统一迁移。

初版分页优化的测量方法见[随机访问与创建优化记录](benchmarks/random_create.zh-CN.md)。
