"""Validate the raw run selected by the manifest, then produce tables and plots."""
import csv
import json
import math
import re
from collections import defaultdict
from itertools import product
from pathlib import Path
from statistics import median

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

HERE = Path(__file__).resolve().parent
env = json.loads((HERE / "boids_retest_environment.json").read_text(encoding="utf-8"))
raw = HERE / env["raw_directory"]
counts, threads = env["boids"], env["threads"]
rounds = range(env["rounds"])
samples = defaultdict(list)
comparisons = defaultdict(list)


def read_run(mode, run):
    path = raw / f"{mode}_{run}.txt"
    text = path.read_text(encoding="utf-8")
    prefix = "compare_" if mode == "entt" else ""
    w, h = env["world"]
    header = (f"world {w}x{h} | seed {env['seed']} | {env[prefix + 'steps']} timed steps "
              f"(+{env[prefix + 'warmup']} warmup)")
    if header not in text or "DIFF" in text:
        raise ValueError(f"Unexpected configuration or checksum in {path}")
    return text


def add_row(rows, key, values):
    if key in rows or any(not math.isfinite(v) or v <= 0 for v in values):
        raise ValueError(f"Duplicate configuration or invalid timing: {key}, {values}")
    rows[key] = values


for run in rounds:
    for mode in ("scheduler", "parallel"):
        rows = {}
        count = None
        for line in read_run(mode, run).splitlines():
            fields = line.split()
            if mode == "scheduler" and len(fields) == 7 and fields[0].isdigit():
                add_row(rows, (int(fields[0]), int(fields[1])), [float(fields[2])])
            elif mode == "parallel" and line.startswith("boids = "):
                count = int(fields[-1])
            elif mode == "parallel" and fields[:1] == ["parallel"]:
                if len(fields) != 6 or fields[-1] != "ok":
                    raise ValueError(f"Missing position checksum: {line}")
                add_row(rows, (count, int(fields[1])), [float(fields[2])])
        if rows.keys() != set(product(counts, threads)):
            raise ValueError(f"Incomplete {mode} matrix in round {run}")
        if run != env["discard_round"]:
            for (count, t), (ms,) in rows.items():
                samples[mode, count, t].append(ms)

    text = read_run("entt", run)
    if len(re.findall(r"^state identical .*: YES  \(sum=", text, re.M)) != 2:
        raise ValueError(f"Missing comparison checksum in round {run}")
    rows = {}
    t = None
    for line in text.splitlines():
        fields = line.split()
        if line.startswith("threads = "):
            t = int(fields[-1])
        elif len(fields) == 6 and fields[0].isdigit():
            add_row(rows, (int(fields[0]), t), [float(fields[i]) for i in (1, 2, 4)])
    if rows.keys() != set(product(env["compare_boids"], env["compare_threads"])):
        raise ValueError(f"Incomplete comparison matrix in round {run}")
    if run != env["discard_round"]:
        for key, times in rows.items():
            comparisons[key].append(times)

ms = {key: median(times) for key, times in samples.items()}
with (HERE / "boids_retest.csv").open("w", newline="", encoding="utf-8") as f:
    writer = csv.writer(f, lineterminator="\n")
    writer.writerow(["mode", "boids", "threads", "median_ms", "min_ms", "max_ms", "speedup_vs_same_mode_1_thread"])
    for (mode, n, t), ts in sorted(samples.items()):
        writer.writerow([mode, n, t, median(ts), min(ts), max(ts), ms[mode, n, 1] / median(ts)])

with (raw / "entt_summary.csv").open("w", newline="", encoding="utf-8") as f:
    writer = csv.writer(f, lineterminator="\n")
    writer.writerow(["boids", "threads", "entt_median_ms", "ekit_median_ms", "ekit_dp_median_ms",
                     "median_paired_ekit_over_entt", "median_paired_dp_over_entt"])
    for (n, t), runs in sorted(comparisons.items()):
        writer.writerow([n, t, *map(median, zip(*runs)), median(s / e for e, s, d in runs),
                         median(d / e for e, s, d in runs)])

colors = ["#234b70", "#b34e2a", "#168571", "#80558c", "#695332"]
for language in ("en", "zh"):
    zh = language == "zh"
    plt.rcParams["font.sans-serif"] = ["Microsoft YaHei", "DejaVu Sans"] if zh else ["DejaVu Sans"]
    for kind in ("cost", "speedup"):
        fig, axes = plt.subplots(1, 2, figsize=(11.5, 4.8), layout="constrained", sharey=True)
        for ax, mode in zip(axes, ("scheduler", "parallel")):
            if kind == "cost":
                for t, color in zip(threads, colors):
                    ax.plot(counts, [ms[mode, n, t] for n in counts], marker="o", ms=4, color=color,
                            label=f"{t} 线程" if zh else f"{t}T")
                ax.set(xscale="log", yscale="log", xlabel="Boid 数量" if zh else "Boids")
                ax.set_xticks(counts, [f"{n:,}" for n in counts])
            else:
                for n, color in zip((counts[0], 1000, counts[-1]), colors):
                    ax.plot(range(len(threads)), [ms[mode, n, 1] / ms[mode, n, t] for t in threads],
                            color=color, marker="o", label=f"{n:,} boids")
                ax.axhline(1, color="#999999", ls=":", lw=1)
                ax.set_xticks(range(len(threads)), threads)
                ax.set_xlabel("线程配置" if zh else "Thread configuration")
            ax.set_title((("系统调度器", "查询数据并行 + 并行网格") if zh else
                          ("System scheduler", "Data-parallel queries + grid"))[mode == "parallel"])
            ax.grid(True, which="major", lw=0.6, alpha=0.3)
            ax.spines[["top", "right"]].set_visible(False)
        ylabel = (("毫秒 / 模拟步", "相对单线程加速比（倍）") if zh else
                  ("Milliseconds per simulation step", "Speedup vs same-path single thread (×)"))[kind == "speedup"]
        axes[0].set_ylabel(ylabel)
        handles, labels = axes[0].get_legend_handles_labels()
        axes[1].legend(handles, labels, fontsize=8, frameon=False)
        title = (("Boids 单步耗时", "Boids 线程扩展") if zh else
                 ("Boids simulation cost", "Boids thread scaling"))[kind == "speedup"]
        subtitle = "五轮中位数" if zh else "five-run medians"
        fig.suptitle(f"{title}  ·  {env['revision'][:7]}\n{env['cpu']}  ·  MSVC Release  ·  {subtitle}", fontsize=13)
        fig.savefig(HERE / f"chart_boids_current_{kind}.{language}.png", dpi=150)
        plt.close(fig)
