# ekit 基准测试

[English](README.md) | [简体中文](README.zh-CN.md)

2026-12-05 重测 ekit `92ba919`，使用 Intel Core i7-14650HX、Windows x64 和 MSVC 19.50 Release（`/O2`）。每组配置跑六轮，舍弃第 0 轮，报告其余五轮的中位数。所有七张性能图均来自这批 Boids 样本。[运行环境与源码哈希](boids_retest_environment.json) · [逐轮数据](runs/92ba919/)

## 组件存储与访问

10 万个实体各持有 8 字节的 Position 和 Velocity。每种存储每轮使用新进程，绑在逻辑 CPU 0，逐轮交换密集和稀疏的运行先后。随机读取使用种子 20260921 生成的实体访问顺序。表中单位为整项操作的毫秒数。

| 工作负载 | 密集存储 | 稀疏存储 |
| --- | ---: | ---: |
| 创建并逐个添加两个组件 | 19.91 | 18.67 |
| 复用查询，连续更新 200 遍 | 15.84 | 135.44 |
| 每遍新建查询，连续更新 200 遍 | 21.13 | 112.96 |
| 按列批量更新 200 遍 | 11.19 | — |
| 随机 `World::Get` 读取 10 遍 | 159.54 | 59.19 |
| 添加并移除标签 10 遍 | 228.96 | 24.02 |
| 销毁全部实体 | 2.76 | 1.93 |

密集布局在复用查询的顺序更新中用时更少；改变标签组合时，稀疏布局省去了原型迁移。随机读取的五轮范围有较大重叠（密集 58.96–428.35 ms，稀疏 23.13–348.81 ms），这组样本不足以确定稳定的随机读取差距。独立的稀疏创建测试先批量创建实体，再分两遍添加组件。将预留容量本身计入，总耗时中位数从 18.32 降至 7.35 ms。[访问路径明细](runs/92ba919/access_paths.csv) · [分阶段创建明细](runs/92ba919/random_create.csv)

## Boids 的规模与线程数

世界固定为 800 × 600，种子为 20260810。对 200、500、1,000、2,000、5,000、10,000 只 Boid 的每一种规模，均测试 1、2、3、4、24 线程。每个配置预热 20 步，计时 120 步，包含建网格和规则计算；创建与渲染在计时区间之外。两条路径均可使用全部 24 个逻辑 CPU。

- **按系统并行。** 四个规则系统可以并行，网格重建和末尾依赖链限制了可同时执行的工作。10,000 只时，4 与 24 线程相对本路径单线程的加速比分别为 2.48× 和 2.36×。
- **按查询分块并并行建网格。** 10,000 只时，从 4 线程的 26.18 ms/步降至 24 线程的 9.11 ms/步。循环在每个配置线程分不到 64 个元素时走串行路径，24 线程的门槛是 1,536 个元素。1,000 只时，单线程与 24 线程耗时很接近（2.03 和 2.04 ms/步）。增加到 2,000 只后，分别为 6.63 和 1.23 ms/步。[并行循环实现](../include/ekit/parallel.hpp)
- **固定面积内增加密度。** 4 线程系统调度器从 5,000 只增加到 10,000 只，耗时由 10.36 增至 33.35 ms/步，约 3.22 倍。规模增加也改变每只 Boid 的邻居数量，单步耗时同时包含这部分工作。

![Boids 单步耗时](chart_boids_current_cost.zh.png)

两条路径均使用各自的单线程中位数作加速比基线。查询分块程序在每个配置按查询遍历顺序对最终位置做哈希，与同规模的原调度器单线程结果比较。[加速比图](chart_boids_current_speedup.zh.png) · [完整表与耗时范围](boids_retest.csv)

系统调度器的三张单独图使用同一份数据。[规模与耗时](chart_cost_vs_boids.png) · [线程与加速比](chart_speedup_vs_threads.png) · [每秒处理的 Boid 数](chart_throughput.png)

## 与 EnTT 4.0.0 对照

独立程序在 4 种规模 × 4 种线程配置下，依次运行 EnTT、ekit 系统调度、ekit 查询分块。各实现预热 10 步，计时 30 步。此处的 ekit 查询分块路径串行建网格并串行执行最后两个系统。

| 10,000 只，每步毫秒 | EnTT | ekit 系统调度 | ekit 查询分块 |
| --- | ---: | ---: | ---: |
| 1 线程 | 87.27 | 79.59 | 79.68 |
| 4 线程 | 26.11 | 36.29 | 23.97 |

4 线程时，逐轮配对的 ekit/EnTT 耗时比中位数分别为 1.365 和 0.931。各轮另在 200 只、单线程时校验三种实现的最终坐标和；校验用的 ekit 查询分块采用系统类，计时用的查询写在对照程序内。完整对照表覆盖全部 16 个配置。[Boids 报告](boids_retest.zh-CN.md) · [对照 CSV](runs/92ba919/entt_summary.csv)

## 复现

在仓库根目录运行以下 PowerShell 命令，将 `ENTT_ROOT` 指向本地 EnTT v4.0.0。绘图需要 Python 和 Matplotlib。仅重画已归档数据时，运行最后三条命令即可。采集新一轮时可指定另一输出目录，并让环境清单指向该次采样。

```powershell
cmake -S . -B build_perf -DEKIT_BUILD_QUERY_BENCHMARK=ON -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=OFF -DEKIT_BUILD_ENTT_COMPARE=ON -DENTT_ROOT=E:/Github/entt
cmake --build build_perf --config Release --target ekit_access_paths_bench ekit_random_create_bench ekit_boids_bench ekit_boids_bench_parallel ekit_entt_compare
$results = 'benchmarks/runs/92ba919'
./benchmarks/run_storage_retest.ps1 -BinaryDirectory build_perf/Release -OutputDirectory $results
python benchmarks/run_boids_retest.py build_perf/examples/boids/Release --compare --output $results
python benchmarks/analyze_boids_retest.py
python benchmarks/analyze.py
python benchmarks/write_boids_report.py
```

功能验证另用两个 Release 测试程序，共 90 个用例，各程序连续通过 10 次。[测试命令与覆盖范围](../README.zh-CN.md#构建与测试)

## 历史实验

以下研究报告记录各自标明的提交、对照版本与工作负载。

- [v0.2.0 性能对比报告（b037eec 对照 v0.2.0）](v02_comparison.zh-CN.md)
- [随机访问与分页创建](random_create.zh-CN.md) · [密集与稀疏访问路径](access_paths.zh-CN.md) · [稀疏查询覆盖率](sparse_query.zh-CN.md)
- [原生 ECS 与 EnTT 3.15.0 对照](ecs_comparison.zh-CN.md) · [TomCat 引擎接入](tomcat_integration.zh-CN.md)
- [上一轮 Boids 原始矩阵](boids_retest_raw/) · [早期调度器输出](ekit_boids_bench_raw.txt) · [早期 EnTT 对照输出](entt_vs_ekit_raw.txt)
