# v0.2.0 Performance Comparison

[English](v02_comparison.md) | [简体中文](v02_comparison.zh-CN.md)

Measured 2026-12-21 on Windows x64, MSVC 19.50.35724, C++20 Release (`/O2`), pinned to logical CPU 0 for optimized runs. Each benchmark runs 6 rounds; round 0 is discarded as warmup and the tables below report the median of rounds 1–5. All checksums match between baseline (`b037eec`) and `v0.2.0`.

## Baseline (`b037eec`) vs `v0.2.0` (identical workloads)

Source: [`v02_suite.cpp`](v02_suite.cpp) · Raw CSV: [`v02_baseline.csv`](v02_baseline.csv) · [`v02_optimized.csv`](v02_optimized.csv)

| Category | Benchmark | `b037eec` (ms) | `v0.2.0` (ms) | Change | Speedup |
| --- | --- | ---: | ---: | ---: | ---: |
| Entity | `create_100k_scalar` | 3.9949 | 3.9128 | -2.1% | 1.02× |
| Entity | `destroy_100k_scalar` | 1.0785 | 1.0489 | -2.7% | 1.03× |
| Entity | `recycle_100k_scalar` | 0.8192 | 0.8931 | +9.0% | 0.92× |
| Storage | `dense_add_3_steps_100k` | 9.8158 | 9.3004 | -5.3% | 1.06× |
| Storage | `dense_remove_1_100k` | 3.9907 | 3.4591 | -13.3% | 1.15× |
| Sparse | `clear_1pct_200x` | 15.5276 | 2.3148 | -85.1% | **6.71×** |
| Query | `count_dense_pair_1000x` | 30.8203 | 0.0453 | -99.85% | **680×** |
| Query | `count_sparse_single_10000x` | 7.7850 | 0.3289 | -95.8% | **23.7×** |
| Query | `fresh_foreach_dense_200x` | 7.0337 | 6.3412 | -9.8% | 1.11× |
| Query | `to_entities_dense_50x` | 13.1977 | 9.1423 | -30.7% | **1.44×** |
| Events | `subscribe_unsubscribe_50k` | 1.8802 | 1.6021 | -14.8% | 1.17× |
| Scheduler | `build_100_shared_writers_5x` | 392.7325 | 1.1168 | -99.72% | **352×** |
| Scheduler | `run_serial_100sys_5000x` | 17.1627 | 0.5151 | -97.0% | **33.3×** |

## New `v0.2.0` Bulk & CommandBuffer APIs

Source: [`v02_features_bench.cpp`](v02_features_bench.cpp) · Raw CSV: [`v02_features.csv`](v02_features.csv)

| Category | Benchmark | `v0.2.0` (ms) | Reference Comparison |
| --- | --- | ---: | --- |
| Bulk | `create_many_100k` | 0.7089 | **5.64×** vs `create_100k_scalar` (3.9949 ms) |
| Bulk | `destroy_many_100k` | 0.7032 | **1.53×** vs `destroy_100k_scalar` (1.0785 ms) |
| Bulk | `recycle_many_100k` | 0.2839 | **2.89×** vs `recycle_100k_scalar` (0.8192 ms) |
| Bulk | `create_many_with_3_100k` | 1.2432 | **7.90×** vs `dense_add_3_steps_100k` (9.8158 ms) |
| Bulk | `add_range_3_100k` | 7.3328 | **1.34×** vs `dense_add_3_steps_100k` (9.8158 ms) |
| Query | `copy_entities_to_50x` | 4.5135 | **2.92×** vs baseline `to_entities_dense_50x` (13.1977 ms) |
| Commands | `deferred_create_add2_10k` | 2.5335 | 10,000 deferred creates + 20,000 adds + playback |
| Commands | `parallel_destroy_50k_of_100k` | 4.7773 | 4-thread parallel scan + deterministic sort + 50,000 destroys |

## Key Engineering Drivers

- **Scheduler graph & execution cache**: Component inverted indices + Pearce-Kelly dynamic topological ordering eliminate repeated `O(V^2)` acyclicity scans on shared writers; precomputed `serial_order` eliminates per-run Kahn queues and allocations.
- **Query fast paths**: Pre-populated lock-free `QueryCache::columns`, atomic `AcquireQueryCache()`, compact `matched_aids`, O(archetypes)/O(1) `Count`/`Any`/`FirstOrNull`/`CopyEntitiesTo`, and zero-branch `ExecuteSerialFast` (skipping entity handle loads when unused).
- **Sparse & Archetype storage**: Active-holder sparse clearing avoids scanning all 100k entities for 1% coverage; flat `Archetype::TransitionPlan` eliminates hash-map edge lookups and per-migration column lookups.
- **EventBus**: Intrusive free list and pending-free list remove heap allocations from `Unsubscribe`.
- **CommandBuffer**: Chunked bump-allocated arena + lock-free per-thread parallel lanes avoid per-command `std::function` allocations.
