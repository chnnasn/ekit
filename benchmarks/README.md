# ekit benchmarks

[English](README.md) | [简体中文](README.zh-CN.md)

The 2026-12-05 run used ekit `92ba919`, an Intel Core i7-14650HX, Windows x64 and MSVC 19.50 Release (`/O2`). Each configuration ran six times. Tables show medians of rounds 1–5 after discarding round 0. All seven performance plots use these Boids samples. [Environment and source hashes](boids_retest_environment.json) · [Per-round data](runs/92ba919/)

## Component storage and access

100,000 entities each hold an eight-byte Position and Velocity. Each round ran the two storage modes in fresh processes pinned to logical CPU 0, alternating which mode went first. A fixed shuffle (seed 20260921) determined the random lookup order. Values are milliseconds for the entire operation.

| Workload | Dense | Sparse |
| --- | ---: | ---: |
| Create and add two components per entity | 19.91 | 18.67 |
| Update 200 times with a reused query | 15.84 | 135.44 |
| Update 200 times with a fresh query each pass | 21.13 | 112.96 |
| Update 200 times in column batches | 11.19 | — |
| Ten shuffled `World::Get` passes | 159.54 | 59.19 |
| Ten tag add/remove passes | 228.96 | 24.02 |
| Destroy all entities | 2.76 | 1.93 |

Dense columns took less time for repeated sequential updates. Sparse storage avoids archetype migrations during tag changes. Random lookup ranges overlapped substantially (dense 58.96–428.35 ms, sparse 23.13–348.81 ms), so the size of that gap is uncertain. A separate sparse setup benchmark created all entities first, then added the two components in separate passes. Reserving capacity reduced the median from 18.32 to 7.35 ms, including the reservation itself. [Access path samples](runs/92ba919/access_paths.csv) · [Creation and lookup samples](runs/92ba919/random_create.csv)

## Boids scaling

The world was fixed at 800 × 600 with seed 20260810. Each flock size (200, 500, 1,000, 2,000, 5,000, 10,000) ran at 1, 2, 3, 4 and 24 threads, with 20 warmup and 120 timed steps. Timing includes grid rebuilding and rules. Creation and rendering lie outside the timed interval. Both executables had access to all 24 logical CPUs.

- **System scheduling.** Four rule systems can overlap. Grid rebuilding and the final dependency chain limit concurrency. At 10,000 boids, four and 24 threads reached 2.48× and 2.36× the single-thread speed, respectively.
- **Parallel queries and grid.** At 10,000 boids, time fell from 26.18 ms/step on four threads to 9.11 on 24. The parallel loop runs serially below 64 items per configured worker. With 24 workers the cutoff is 1,536 items. At 1,000 boids the one- and 24-thread times were nearly equal (2.03 and 2.04 ms/step). At 2,000 they were 6.63 and 1.23 ms/step. [Parallel loop implementation](../include/ekit/parallel.hpp)
- **Density.** Increasing the flock from 5,000 to 10,000 raised four-thread scheduler time from 10.36 to 33.35 ms/step (3.22×). In a fixed area, flock size also changes the number of neighbors each boid processes.

![Boids simulation step time](chart_boids_current_cost.en.png)

Each path uses its own single-thread median as its speedup baseline. For every configuration, the parallel-query executable hashes final positions in query iteration order and compares with the original single-thread scheduler at that flock size. [Speedup plot](chart_boids_current_speedup.en.png) · [Full table and timing ranges](boids_retest.csv)

Three scheduler-only plots use the same data. [Cost by flock size](chart_cost_vs_boids.png) · [Speedup by thread count](chart_speedup_vs_threads.png) · [Throughput](chart_throughput.png)

## Comparison with EnTT 4.0.0

A separate executable ran EnTT, the ekit scheduler and ekit data-parallel queries in that order at four flock sizes and four thread counts. Each measured 30 steps after 10 warmup steps. The ekit data-parallel implementation in this comparison builds the grid and runs the last two systems serially.

| 10,000 boids, ms/step | EnTT | ekit scheduler | ekit data-parallel |
| --- | ---: | ---: | ---: |
| 1 thread | 87.27 | 79.59 | 79.68 |
| 4 threads | 26.11 | 36.29 | 23.97 |

At four threads, median paired ekit/EnTT time ratios were 1.365 and 0.931, respectively. Each round also compared final coordinate sums at 200 boids on one thread. The ekit data-parallel check uses the system classes, while the timing path implements its queries inline. The full comparison includes all 16 configurations. [Boids report](boids_retest.md) · [Comparison CSV](runs/92ba919/entt_summary.csv)

## Reproduce

Run these PowerShell commands at the repository root with `ENTT_ROOT` pointing to EnTT v4.0.0. Plotting requires Python and Matplotlib. Run the last three commands to redraw the archived samples. For a new capture, choose a separate output directory and point the environment manifest at that run.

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

Correctness was checked separately. Two Release executables cover 90 cases and each passed ten consecutive runs. [Test commands and coverage](../README.md#build-and-test)

## Historical studies

Each report identifies the revision, comparison version and workload it measured.

- [v0.2.0 performance comparison (b037eec vs v0.2.0)](v02_comparison.md)
- [Random access and paged creation](random_create.md) · [Dense and sparse access paths](access_paths.md) · [Sparse query coverage](sparse_query.md)
- [Native ECS and EnTT 3.15.0 comparison](ecs_comparison.md) · [TomCat engine integration](tomcat_integration.md)
- [Previous Boids matrices](boids_retest_raw/) · [Early scheduler output](ekit_boids_bench_raw.txt) · [Early EnTT comparison output](entt_vs_ekit_raw.txt)
