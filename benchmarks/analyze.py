"""Export scheduler throughput and its three plots from the current Boids medians."""
import csv
import json
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

here = Path(__file__).resolve().parent
env = json.loads((here / "boids_retest_environment.json").read_text(encoding="utf-8"))
with (here / "boids_retest.csv").open(encoding="utf-8") as source:
    ms = {(int(r["boids"]), int(r["threads"])): float(r["median_ms"])
          for r in csv.DictReader(source) if r["mode"] == "scheduler"}
counts, threads = env["boids"], env["threads"]
with (here / "ekit_boids_bench.csv").open("w", encoding="utf-8", newline="") as f:
    writer = csv.writer(f, lineterminator="\n")
    writer.writerow(["boids", "threads", "ms_per_step", "steps_per_sec", "speedup", "k_boids_per_sec", "us_per_boid"])
    for n in counts:
        for t in threads:
            elapsed = ms[n, t]
            writer.writerow([n, t, elapsed, 1000 / elapsed, ms[n, 1] / elapsed, n / elapsed, 1000 * elapsed / n])

colors = ["#234b70", "#b34e2a", "#168571", "#80558c", "#695332"]
for stem, title, ylabel in [
    ("cost_vs_boids", "Step time by flock size", "Milliseconds per simulation step"),
    ("speedup_vs_threads", "Speedup by thread configuration", "Speedup vs one thread (×)"),
    ("throughput", "Throughput by flock size", "Thousand boid updates per second"),
]:
    fig, ax = plt.subplots(figsize=(7.8, 4.6), layout="constrained")
    if stem == "speedup_vs_threads":
        for n, color in zip([counts[0], 1000, counts[-1]], colors):
            ax.plot(range(len(threads)), [ms[n, 1] / ms[n, t] for t in threads],
                    marker="o", color=color, label=f"{n:,} boids")
        ax.set_xticks(range(len(threads)), threads)
        ax.set_xlabel("Thread configuration")
        ax.axhline(1, color="#888888", lw=1, ls=":")
    else:
        for t, color in zip(threads, colors):
            values = [ms[n, t] if stem == "cost_vs_boids" else n / ms[n, t] for n in counts]
            ax.plot(counts, values, marker="o", color=color, label=f"{t}T")
        ax.set_xscale("log")
        ax.set_xticks(counts, [f"{n:,}" for n in counts])
        ax.set_xlabel("Boids in an 800 × 600 world")
        if stem == "cost_vs_boids":
            ax.set_yscale("log")
    ax.set_ylabel(ylabel)
    ax.set_title(f"{title}\nSystem scheduler · {env['revision'][:7]} · five-run medians")
    ax.grid(True, lw=0.6, alpha=0.3)
    ax.spines[["top", "right"]].set_visible(False)
    ax.legend(frameon=False)
    fig.savefig(here / f"chart_{stem}.png", dpi=150)
    plt.close(fig)
