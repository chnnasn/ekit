# Boids simulation retest

[English](boids_retest.md) | [简体中文](boids_retest.zh-CN.md)

2026-12-05 · ekit `92ba919` · Intel Core i7-14650HX · Windows x64 10.0.26300 · MSVC 19.50.35724.0 Release /O2.

The scaling matrix uses an 800 × 600 world and seed 20260810. Each configuration warms up for 20 steps and times 120 simulation steps. The scheduler and data-parallel programs alternate order across six rounds, in fresh processes. All thread counts run in each round. Tables report the median of rounds 1–5. The CSV includes their minima and maxima. Timings include grid rebuilding and rules, excluding setup and rendering.

## System scheduler

| Boids | 1T (ms) | 2T (ms) | 3T (ms) | 4T (ms) | 24T (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 200 | 0.1276 | 0.1232 | 0.0804 | 0.0849 | 0.0859 |
| 500 | 0.6648 | 0.4682 | 0.3003 | 0.3069 | 0.3066 |
| 1,000 | 2.0078 | 1.3170 | 0.9117 | 0.9195 | 0.9308 |
| 2,000 | 6.5280 | 3.9637 | 2.8383 | 2.8760 | 2.8387 |
| 5,000 | 25.5547 | 15.2693 | 10.5670 | 10.3580 | 10.8400 |
| 10,000 | 82.8529 | 48.2744 | 34.2717 | 33.3523 | 35.0723 |

At 10,000 boids this path reaches 2.48× at four threads and 2.36× at 24 threads, relative to its own single-thread median.

## Data-parallel queries + grid

| Boids | 1T (ms) | 2T (ms) | 3T (ms) | 4T (ms) | 24T (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 200 | 0.1202 | 0.0985 | 0.0730 | 0.1138 | 0.1163 |
| 500 | 0.6244 | 0.3696 | 0.2876 | 0.2245 | 0.6269 |
| 1,000 | 2.0291 | 1.1231 | 0.7870 | 0.6569 | 2.0354 |
| 2,000 | 6.6292 | 3.6493 | 2.6018 | 2.1463 | 1.2257 |
| 5,000 | 26.4997 | 13.9331 | 9.8153 | 7.8677 | 3.1534 |
| 10,000 | 86.1820 | 44.8869 | 32.9327 | 26.1797 | 9.1144 |

At 10,000 boids this path reaches 3.29× at four threads and 9.46× at 24 threads, relative to its own single-thread median.

![Simulation step time](chart_boids_current_cost.en.png)

![Speedup by thread configuration](chart_boids_current_speedup.en.png)

## EnTT 4.0.0

A separate executable uses the same seed and world, with 10 warmup and 30 timed steps. Times are milliseconds per step. Ratios are paired within each round, then summarized by their five-round median. A ratio below one favors that ekit path. Here ekit-dp rebuilds the grid and runs the final two passes serially, unlike the parallel-grid path above.

| Boids | T | EnTT | ekit | ekit-dp | ekit/EnTT | dp/EnTT |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 200 | 1 | 0.091 | 0.082 | 0.089 | 0.903 | 0.910 |
| 200 | 2 | 0.098 | 0.085 | 0.068 | 0.835 | 0.722 |
| 200 | 3 | 0.071 | 0.069 | 0.053 | 1.000 | 0.831 |
| 200 | 4 | 0.096 | 0.070 | 0.085 | 0.711 | 0.908 |
| 1000 | 1 | 1.485 | 1.374 | 1.373 | 0.929 | 0.946 |
| 1000 | 2 | 0.824 | 0.882 | 0.738 | 1.076 | 0.896 |
| 1000 | 3 | 0.593 | 0.611 | 0.518 | 1.048 | 0.910 |
| 1000 | 4 | 0.459 | 0.619 | 0.433 | 1.295 | 0.959 |
| 5000 | 1 | 25.988 | 23.649 | 24.034 | 0.913 | 0.911 |
| 5000 | 2 | 13.182 | 14.178 | 12.151 | 1.074 | 0.924 |
| 5000 | 3 | 9.716 | 10.411 | 8.903 | 1.080 | 0.934 |
| 5000 | 4 | 7.701 | 10.644 | 7.289 | 1.395 | 0.951 |
| 10000 | 1 | 87.271 | 79.593 | 79.682 | 0.918 | 0.915 |
| 10000 | 2 | 43.730 | 48.478 | 41.062 | 1.101 | 0.909 |
| 10000 | 3 | 32.030 | 34.910 | 31.145 | 1.102 | 1.028 |
| 10000 | 4 | 26.105 | 36.286 | 23.965 | 1.365 | 0.931 |

The parallel scaling executable hashes final positions in query iteration order and compares with the original single-thread scheduler at the same flock size. The EnTT comparison checks a final coordinate sum only at the first flock size (200) on one thread. Its ekit-dp check uses the system classes, while the timed path implements the queries inline. Work distribution and access paths also contribute to the timings.

## Data and reproduction

[Raw runs](runs/92ba919/) · [Boids CSV](boids_retest.csv) · [EnTT CSV](runs/92ba919/entt_summary.csv) · [Environment and source hashes](boids_retest_environment.json)

Run in Windows PowerShell with ENTT_ROOT pointing to EnTT v4.0.0. Plotting requires Python with matplotlib.

```powershell
cmake -S . -B build_boids -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=OFF -DENTT_ROOT=E:/Github/entt
cmake --build build_boids --config Release --target ekit_boids_bench ekit_boids_bench_parallel ekit_entt_compare
python benchmarks/run_boids_retest.py build_boids/examples/boids/Release --compare --output benchmarks/runs/92ba919
python benchmarks/analyze_boids_retest.py
python benchmarks/analyze.py
python benchmarks/write_boids_report.py
```
