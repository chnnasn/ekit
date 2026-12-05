# ekit Boids：基于 ekit 的群集行为案例

[English](README.md) | [简体中文](README.zh-CN.md)

这是 Craig Reynolds Boids 群集算法的 ekit 实现。每个模拟步重建空间网格，四条规则分别计算转向，再更新速度与位置。可以在交互窗口观察群集，也可以用无窗口程序测量模拟成本。

## 模拟规模与并行方式

2026-12-05 在 i7-14650HX 上测量 ekit `92ba919`。下表固定 10,000 只、800 × 600 世界，单位为毫秒/模拟步。每组先预热 20 步，计时 120 步，取后五轮中位数。

| 执行路径 | 1 线程 | 2 线程 | 3 线程 | 4 线程 | 24 线程 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 系统调度器 | 82.85 | 48.27 | 34.27 | 33.35 | 35.07 |
| 查询分块 + 并行网格 | 86.18 | 44.89 | 32.93 | 26.18 | 9.11 |

系统调度器可把四条规则分配给不同线程；查询分块还可以把同一条规则中的实体分配给多个线程。10,000 只、24 线程时，两条路径相对各自单线程的加速比分别是 2.36× 与 9.46×。在 200 只的配置下，查询分块从单线程的 0.1202 ms/步变为 24 线程的 0.1163 ms/步。当每个配置线程分不到 64 个元素时，循环会串行执行。因此配置 24 线程时，一个循环至少要有 1,536 个元素才会拆分。

![不同规模下的单步耗时](../../benchmarks/chart_boids_current_cost.zh.png)

![两种执行路径的线程加速比](../../benchmarks/chart_boids_current_speedup.zh.png)

[六种规模的结果、校验与复现](../../benchmarks/boids_retest.zh-CN.md)

## 历史模拟录像

以下录像均为 10,000 只、固定种子、90 帧，世界为 800 × 600，画面缩放至 400 × 300，以 30 FPS 播放。帧内标注记录的是当时的运行情况。本轮测试只计无窗口模拟的毫秒/步。

| threads = 1 | threads = 2 |
| --- | --- |
| ![10k boids，1 线程](boids_t1.gif) | ![10k boids，2 线程](boids_t2.gif) |
| threads = 3 | threads = 4 |
| ![10k boids，3 线程](boids_t3.gif) | ![10k boids，4 线程](boids_t4.gif) |

复现命令：

```powershell
cmake --build build --config Release --target ekit_boids
.\build\examples\boids\Release\ekit_boids.exe --boids 10000 --frames 90 --threads 1 --out frames_t1
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Dir frames_t1 -Fps 30 -Out boids_t1.gif -Scale 0.5 -Label -Title "threads=1"
```

## 与 EnTT 4.0.0 对照

同一程序采用相同种子、空间网格和四条规则。10,000 只、4 线程时，EnTT 为 26.11 ms/步，ekit 系统调度为 36.29 ms/步，ekit 查询分块为 23.97 ms/步。此程序的查询分块路径使用串行网格与串行的最后两遍更新。它每组预热 10 步、计时 30 步，因此使用对照表内的数据计算比值。每轮另用 200 只、单线程核对最终坐标和，其中 ekit 查询分块校验使用系统类实现。[16 组对照结果](../../benchmarks/boids_retest.zh-CN.md)

## 算法

每一帧中，每只 boid 都会根据邻居计算以下规则并调整运动方向：

1. **分离（Separation）**：避开距离过近的邻居
2. **对齐（Alignment）**：与邻居的平均朝向保持一致
3. **聚合（Cohesion）**：向邻居的质量中心移动
4. **边界（Bounds）**：靠近边缘时转向世界中心

每条规则分别写入自己的**累加器组件**（`Separation / Alignment / Cohesion / BoundsSteer`）；合并系统将这些结果应用到速度，积分系统再据此更新位置。

## ekit 功能对应

| ekit 功能 | 在本案例中的用法 |
|---|---|
| `EKIT_COMPONENT(T)` + `RegisterComponents<Ts...>()` | 显式注册 `Position / Velocity / BoidTag / Separation / Alignment / Cohesion / BoundsSteer` |
| 流式查询 `Query<Ts...>()` | 每个系统都通过 `Query<...>().ForEach(...)` 遍历 boid |
| `With<T>()` / 标记组件 | 每个查询都使用 `BoidTag` 作为标记 |
| `TryGet<T>(entity)` | 在邻居查询中安全访问邻居的 `Position / Velocity` |
| 系统 `Reads / Writes` | 每个系统都在类中声明 `using Reads/Writes = ekit::TypeList<...>` |
| 调度器依赖分析与并行执行 | 四个规则系统写入**互不重叠**的累加器，因此调度器会并行运行它们；合并与积分系统则按依赖链排序 |
| 基于世代编号的实体句柄 | `world.Create()` 返回带世代编号的 `Entity`，实体回收后旧句柄不会误指向新实体 |

## 调度器工作方式：两个阶段

每一帧分为**两个调度阶段**，这是典型的帧管线模式：

```
阶段 1（规则，完全并行）
  SeparationSystem ──(写入 Separation)───┐
  AlignmentSystem  ──(写入 Alignment)────┼──┐
  CohesionSystem   ──(写入 Cohesion)─────┼──┼──> 阶段 2
  BoundsSystem     ──(写入 BoundsSteer)──┘  │
                                             │
阶段 2（应用 + 积分）                        │
  UpdateVelocitySystem ──(写入 Velocity)────┘
        |
        v
  IntegrateSystem ──(写入 Position)──> 下一帧
```

阶段 1 的规则系统只**读取**帧开始时的 `Position/Velocity`，并分别写入自己的累加器，因此调度器可以让它们**完全并行**运行。阶段 2 中，`UpdateVelocitySystem` 读取四个累加器并写入 `Velocity`；`IntegrateSystem` 读取 `Velocity` 并写入 `Position`，两者按照依赖链依次执行。

在默认依赖排序下，若将所有系统放入同一张图，位置影响规则，规则影响速度，速度又经积分影响位置，形成环。两个阶段明确了帧边界，规则读取帧开始时的位置，积分写入下一帧要使用的位置。

> 空间网格会在每帧开始时**同步重建**，在调度阶段保持只读，因此并行规则系统不存在数据竞争。

## 实时查看器

**`ekit_boids_live`** 使用 **GLFW + OpenGL** 打开实时窗口并通过 GPU 渲染。使用 `--vsync 0` 时可达到数百 FPS；默认 `--vsync 1` 时帧率与显示器刷新率同步。

实时查看器使用项目的 GLFW 分支（https://github.com/chnnasn/glfw），**不包含在本仓库中**。请将它克隆到仓库外部（例如 `E:\Github\glfw`），然后通过 `-DEKIT_GLFW_ROOT` 将路径传给 CMake：

```powershell
# 1) 首次克隆 GLFW（放在本仓库外部）
git clone --depth 1 https://github.com/chnnasn/glfw.git E:\Github\glfw

# 2) 配置并构建
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DEKIT_BUILD_BOIDS_LIVE=ON -DEKIT_GLFW_ROOT=E:/Github/glfw
cmake --build build --config Release --target ekit_boids_live

# 3) 运行
.\build\examples\boids\Release\ekit_boids_live.exe --boids 220
```

窗口会一直保持打开，直到**你主动关闭**（按 ESC 或单击窗口关闭按钮），默认不会自动退出。传入 `--frames N` 可让程序在 N 个模拟步后关闭，适合自动化测试。

**调整或最大化窗口时，群集范围会随之变化**：世界边界、空间网格和 OpenGL 投影都会跟踪当前窗口尺寸，boid 的位置也会按比例缩放，因此群集始终在整个窗口中活动，而不是局限在固定的 800x600 区域。

窗口内操作：

| 输入 | 操作 |
|---|---|
| 移动鼠标 | 群集跟随光标 |
| 按住鼠标左键 | 驱散群集，使其远离光标 |
| `SPACE` | 暂停 / 继续 |
| `R` | 重置群集（随机重新生成） |
| `UP` / `DOWN` | 加速 / 减速（调整每个渲染帧执行的模拟步数） |
| `ESC` | 退出 |

窗口标题栏会实时显示 **boid 数量 / 群组数量 / FPS / 速度倍率**。默认移动速度刻意设置得比较平缓（最大约 1.6 px/frame）；需要更快效果时可按 `UP` 加速。

## 无头模式（帧 / 动画）

```bash
cmake --build build --config Release --target ekit_boids
./build/Release/ekit_boids.exe --boids 220 --frames 180 --width 800 --height 600
```

程序会写入 `frames/frame_0000.ppm ... frame_0179.ppm`，并输出最终统计信息，包括 boid 数量、平均速度和群组数量。

### 命令行选项

```
--boids N       boid 数量（默认 220）
--frames N      运行帧数（默认 180；实时模式中表示自动退出前的模拟步数，0 表示无限）
--width N       世界/渲染宽度（默认 800）
--height N      世界/渲染高度（默认 600）
--seed N        随机种子（默认 20260810）
--threads N     调度器线程数，0 表示硬件并发数（默认 0）
--vsync 0|1     实时模式：1 表示同步显示器刷新率，0 表示不限制（默认 1）
--out DIR       PPM 帧输出目录（仅无头模式，默认为 frames）
--help          显示帮助
```

### 渲染动画

Windows（使用内置 .NET 绘图功能，无额外依赖）：

```powershell
powershell -ExecutionPolicy Bypass -File examples/boids/render.ps1 -Dir frames -Fps 30 -Out boids.gif -PngDir png
```

该命令会在 `png/` 中生成逐帧 PNG，并输出 `boids.gif` 动画。也可以使用任何支持 PPM 的工具，例如 ImageMagick 或 ffmpeg：

```bash
ffmpeg -framerate 30 -i frames/frame_%04d.ppm boids.gif
```

## 在本机运行基准

从仓库根目录用 CMake Release 构建后，以下命令仅测试 1,000 只的单线程与 4 线程。`ekit_boids_bench` 测系统调度，`ekit_boids_bench_parallel` 还会逐配置比较最终位置哈希。

```powershell
cmake -S . -B build -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=OFF
cmake --build build --config Release --target ekit_boids_bench ekit_boids_bench_parallel
./build/examples/boids/Release/ekit_boids_bench.exe --boids 1000 --threads 1,4 --steps 120 --warmup 20
./build/examples/boids/Release/ekit_boids_bench_parallel.exe --boids 1000 --threads 1,4 --steps 120 --warmup 20
```

图表中的吞吐量为每秒更新的千只 Boid 数（数量除以毫秒/步），加速比为同一执行路径的单线程中位耗时除以所选线程数的中位耗时。[完整矩阵、EnTT 构建和绘图命令](../../benchmarks/README.zh-CN.md#复现)

## 文件说明

- `boids.hpp`：组件、配置、空间网格、六个系统以及 `SpawnBoids` / `CountFlocks`（核心实现）
- `canvas.hpp`：最小化软件光栅器（三角形/圆形 + PPM 输出，供无头模式使用）
- `render_helpers.hpp`：boid 着色与三角形绘制
- `cli.hpp`：无头和实时模式共用的命令行解析
- `main.cpp`：无头模式，包括模拟、PPM 帧导出和统计信息
- `main_live.cpp`：实时模式，包括 GLFW + OpenGL 窗口和交互控制
- `render.ps1`：PPM → PNG / GIF 转换脚本
- GLFW（外部依赖，**不包含在本仓库中**）：在仓库外执行 `git clone https://github.com/chnnasn/glfw.git`
