# v0.2.0 性能对比报告

[English](v02_comparison.md) | [简体中文](v02_comparison.zh-CN.md)

测试时间 2026-12-21，环境为 Windows x64、MSVC 19.50.35724、C++20 Release（`/O2`），优化版本运行绑定逻辑 CPU 0 以避免大小核迁移抖动。每项测试运行 6 轮，舍弃第 0 轮预热，下表报告第 1–5 轮的中位数。基线（`b037eec`）与 `v0.2.0` 的全部结果校验值（checksum）完全一致。

## 基线（`b037eec`）与 `v0.2.0` 同负载对照

源码：[`v02_suite.cpp`](v02_suite.cpp) · 原始数据：[`v02_baseline.csv`](v02_baseline.csv) · [`v02_optimized.csv`](v02_optimized.csv)

| 分类 | 测试项 | `b037eec` (ms) | `v0.2.0` (ms) | 变化 | 加速比 |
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

## 新增 `v0.2.0` 批量 API 与 CommandBuffer 实测

源码：[`v02_features_bench.cpp`](v02_features_bench.cpp) · 原始数据：[`v02_features.csv`](v02_features.csv)

| 分类 | 测试项 | `v0.2.0` (ms) | 对照说明 |
| --- | --- | ---: | --- |
| Bulk | `create_many_100k` | 0.7089 | 相对逐个 `Create`（3.9949 ms）加速 **5.64×** |
| Bulk | `destroy_many_100k` | 0.7032 | 相对逐个 `Destroy`（1.0785 ms）加速 **1.53×** |
| Bulk | `recycle_many_100k` | 0.2839 | 相对逐个复用（0.8192 ms）加速 **2.89×** |
| Bulk | `create_many_with_3_100k` | 1.2432 | 相对 3 步 `Add`（9.8158 ms）加速 **7.90×** |
| Bulk | `add_range_3_100k` | 7.3328 | 相对 3 步 `Add`（9.8158 ms）加速 **1.34×** |
| Query | `copy_entities_to_50x` | 4.5135 | 相对基线 `ToEntities`（13.1977 ms）加速 **2.92×** |
| Commands | `deferred_create_add2_10k` | 2.5335 | 1 万个延迟创建 + 2 万次组件添加 + 回放 |
| Commands | `parallel_destroy_50k_of_100k` | 4.7773 | 4 线程并行扫描 10 万实体 + 确定性排序 + 销毁 5 万实体 |

## 主要优化来源

- **Scheduler 依赖图与执行缓存**：引入组件反向索引和 Pearce-Kelly 动态拓扑排序，消除了共享写入系统反复 `O(V^2)` 判环；预计算 `serial_order` 消除串行执行每帧的队列分配与拓扑遍历。
- **Query 快速路径**：预填充无锁 `QueryCache::columns`、原子快路径 `AcquireQueryCache()`、紧凑 `matched_aids` 列表、`Count`/`Any`/`FirstOrNull`/`CopyEntitiesTo` 的 O(Archetype 数)/O(1) 快路径，以及无分支 `ExecuteSerialFast`（回调无需 `Entity` 时跳过句柄读取）。
- **Sparse 与 Archetype 存储**：低覆盖率稀疏清空仅遍历实际持有者；扁平化 `Archetype::TransitionPlan` 缓存消除了哈希表边查找和逐列索引查询。
- **EventBus**：采用侵入式空闲链表与延迟回收链表，使 `Unsubscribe` 在 `Emit` 内外均实现零堆分配。
- **CommandBuffer**：分块 Bump Arena 与无锁每线程并行通道，避免逐命令 `std::function` 堆分配。
