"""Render the bilingual full Boids tables from the validated summary CSVs."""
import csv
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
env = json.loads((HERE / "boids_retest_environment.json").read_text(encoding="utf-8"))
raw = env["raw_directory"]
rev = env["revision"][:7]
with (HERE / "boids_retest.csv").open(encoding="utf-8") as stream:
    scaling = {(r["mode"], int(r["boids"]), int(r["threads"])): r for r in csv.DictReader(stream)}
with (HERE / raw / "entt_summary.csv").open(encoding="utf-8") as stream:
    comparison = list(csv.DictReader(stream))


def table(headers, rows):
    return "\n".join("| " + " | ".join(row) + " |" for row in
                     [headers, ["---"] + ["---:"] * (len(headers) - 1), *rows])


for lang in ("en", "zh"):
    zh = lang == "zh"
    threads = env["threads"]
    paragraphs = [
        "# " + ("Boids 模拟重测" if zh else "Boids simulation retest"),
        "[English](boids_retest.md) | [简体中文](boids_retest.zh-CN.md)",
        f"{env['date']} · ekit `{rev}` · {env['cpu']} · {env['os']} · {env['compiler']}.",
        ("规模测试在 800×600 的固定世界运行，种子 20260810。每个配置先预热 20 步，再对 120 个模拟步计时。"
         "两个程序按轮交替先后顺序，各自使用新进程。每轮都覆盖全部规模和线程数。六轮中舍弃首轮，表中为其余五轮的中位数，"
         "CSV 同时保留最小值和最大值。计时包括网格重建和规则计算，排除创建与渲染。"
         if zh else
         "The scaling matrix uses an 800 × 600 world and seed 20260810. Each configuration warms up for 20 steps and times 120 simulation steps. "
         "The scheduler and data-parallel programs alternate order across six rounds, in fresh processes. All thread counts run in each round. "
         "Tables report the median of rounds 1–5. The CSV includes their minima and maxima. Timings include grid rebuilding and rules, excluding setup and rendering."),
    ]
    for mode, name in [("scheduler", "系统调度器" if zh else "System scheduler"),
                       ("parallel", "查询数据并行 + 并行网格" if zh else "Data-parallel queries + grid")]:
        rows = []
        for n in env["boids"]:
            times = [float(scaling[mode, n, t]["median_ms"]) for t in threads]
            rows.append([f"{n:,}", *[f"{value:.4f}" for value in times]])
        paragraphs += ["## " + name, table(["Boids", *[f"{t}T (ms)" for t in threads]], rows)]
        largest = max(env["boids"])
        speed4, speed24 = (float(scaling[mode, largest, t]["speedup_vs_same_mode_1_thread"]) for t in (4, 24))
        paragraphs.append(f"{largest:,} 只时，相对该路径单线程，4 线程加速 {speed4:.2f}×，24 线程加速 {speed24:.2f}×。"
                          if zh else f"At {largest:,} boids this path reaches {speed4:.2f}× at four threads and {speed24:.2f}× at 24 threads, relative to its own single-thread median.")

    paragraphs += [f"![{'单步耗时' if zh else 'Simulation step time'}](chart_boids_current_cost.{lang}.png)",
                   f"![{'线程扩展' if zh else 'Speedup by thread configuration'}](chart_boids_current_speedup.{lang}.png)",
                   f"## EnTT {env['entt_version']}",
                   ("独立对照程序使用相同种子和世界，每组预热 10 步、计时 30 步。三列耗时均为毫秒/步。"
                    "比值先在每轮计算，再取五轮中位数。小于 1 表示该 ekit 路径用时更少。"
                    "对照程序的 ekit-dp 串行重建网格，最终两遍也串行，与上表的并行网格路径不同。"
                    if zh else
                    "A separate executable uses the same seed and world, with 10 warmup and 30 timed steps. Times are milliseconds per step. "
                    "Ratios are paired within each round, then summarized by their five-round median. A ratio below one favors that ekit path. "
                    "Here ekit-dp rebuilds the grid and runs the final two passes serially, unlike the parallel-grid path above.")]
    rows = [[r["boids"],r["threads"],*[f"{float(r[k]):.3f}" for k in (
        "entt_median_ms","ekit_median_ms","ekit_dp_median_ms","median_paired_ekit_over_entt","median_paired_dp_over_entt")]] for r in comparison]
    paragraphs += [table(["Boids", "T", "EnTT", "ekit", "ekit-dp", "ekit/EnTT", "dp/EnTT"], rows),
        ("数据并行规模测试按查询遍历顺序计算最终位置的哈希，并与同规模的原调度器单线程结果比较。EnTT 对照程序只在首个规模（200 只）、单线程时比较最终位置坐标和。"
         "其中 ekit-dp 校验使用系统类，计时使用对照程序内的查询。工作分配及访问路径也会影响耗时。"
         if zh else
         "The parallel scaling executable hashes final positions in query iteration order and compares with the original single-thread scheduler at the same flock size. The EnTT comparison checks a final coordinate sum only at the first flock size (200) on one thread. "
         "Its ekit-dp check uses the system classes, while the timed path implements the queries inline. Work distribution and access paths also contribute to the timings."),
        "## " + ("数据与复现" if zh else "Data and reproduction"),
        f"[{'原始输出' if zh else 'Raw runs'}]({raw}/) · [Boids CSV](boids_retest.csv) · [EnTT CSV]({raw}/entt_summary.csv) · "
        f"[{'环境与源码哈希' if zh else 'Environment and source hashes'}](boids_retest_environment.json)",
        ("在 Windows PowerShell 中运行，令 ENTT_ROOT 指向 EnTT v4.0.0。绘图使用 Python 和 matplotlib。" if zh else
         "Run in Windows PowerShell with ENTT_ROOT pointing to EnTT v4.0.0. Plotting requires Python with matplotlib."),
        f"""```powershell
cmake -S . -B build_boids -DEKIT_BUILD_BOIDS=ON -DEKIT_BUILD_BOIDS_LIVE=OFF -DENTT_ROOT=E:/Github/entt
cmake --build build_boids --config Release --target ekit_boids_bench ekit_boids_bench_parallel ekit_entt_compare
python benchmarks/run_boids_retest.py build_boids/examples/boids/Release --compare --output benchmarks/{raw}
python benchmarks/analyze_boids_retest.py
python benchmarks/analyze.py
python benchmarks/write_boids_report.py
```"""]
    filename = "boids_retest.zh-CN.md" if zh else "boids_retest.md"
    (HERE / filename).write_bytes(("\n\n".join(paragraphs) + "\n").encode())
