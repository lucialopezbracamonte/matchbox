"""Render benchmark results: latency distributions and p50/p99 comparison.

Reads results/bench.csv (summary) and results/bench_samples.csv (per-batch
samples). Writes results/bench_hist.png and results/bench_summary.png.
"""
import csv
from collections import defaultdict

import matplotlib.pyplot as plt
import numpy as np

BLUE = "#2a78d6"    # FlatBook (primary series)
AQUA = "#1baf7a"    # MapBook
INK = "#0b0b0b"
INK2 = "#52514e"
MUTED = "#898781"
GRID = "#e1e0d9"

plt.rcParams.update({
    "figure.facecolor": "#fcfcfb", "axes.facecolor": "#fcfcfb",
    "axes.edgecolor": MUTED, "axes.labelcolor": INK2, "text.color": INK,
    "xtick.color": MUTED, "ytick.color": MUTED, "grid.color": GRID,
    "font.size": 10, "axes.spines.top": False, "axes.spines.right": False,
})

COLORS = {"FlatBook": BLUE, "MapBook": AQUA}
WORKLOAD_LABELS = {
    "churn_10k": "add/cancel churn, 10k resting",
    "churn_100k": "add/cancel churn, 100k resting",
    "itch_mix": "measured ITCH message mix",
    "match_heavy": "matching-heavy (20% crossing IOC)",
}


def load_samples(path="results/bench_samples.csv"):
    data = defaultdict(lambda: defaultdict(list))
    with open(path) as f:
        for row in csv.DictReader(f):
            data[row["workload"]][row["impl"]].append(float(row["ns_per_op"]))
    return data


def load_summary(path="results/bench.csv"):
    rows = []
    with open(path) as f:
        for row in csv.DictReader(f):
            rows.append(row)
    return rows


def hist_grid(data):
    workloads = list(WORKLOAD_LABELS)
    fig, axes = plt.subplots(2, 2, figsize=(11, 7))
    for ax, wl in zip(axes.flat, workloads):
        bins = np.logspace(np.log10(20), np.log10(20000), 90)
        for impl in ("MapBook", "FlatBook"):
            v = np.asarray(data[wl][impl])
            ax.hist(v, bins=bins, alpha=0.65, label=impl,
                    color=COLORS[impl], edgecolor="none")
        ax.set_xscale("log")
        ax.set_title(WORKLOAD_LABELS[wl], loc="left", fontsize=10)
        ax.set_xlabel("ns per op (batch-of-32 mean, log scale)")
        ax.set_ylabel("batches")
        ax.legend(frameon=False, fontsize=9)
    fig.suptitle("Latency distributions: MapBook vs FlatBook (Apple M3 Pro)",
                 x=0.02, ha="left", fontsize=12)
    fig.tight_layout(rect=[0, 0, 1, 0.96])
    fig.savefig("results/bench_hist.png", dpi=150)
    plt.close(fig)


def summary_bars(rows):
    workloads = list(WORKLOAD_LABELS)
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.2))
    x = np.arange(len(workloads))
    w = 0.36
    for ax, metric, title in ((ax1, "p50_ns", "median latency (ns/op)"),
                              (ax2, "p99_ns", "p99 latency (ns/op)")):
        for k, impl in enumerate(("MapBook", "FlatBook")):
            vals = []
            for wl in workloads:
                r = next(r for r in rows
                         if r["workload"] == wl and r["impl"] == impl)
                vals.append(float(r[metric]))
            bars = ax.bar(x + (k - 0.5) * w, vals, w, label=impl,
                          color=COLORS[impl])
            for b, v in zip(bars, vals):
                ax.annotate(f"{v:.0f}", (b.get_x() + b.get_width() / 2, v),
                            textcoords="offset points", xytext=(0, 3),
                            ha="center", fontsize=8, color=INK)
        ax.set_xticks(x)
        ax.set_xticklabels(["churn\n10k", "churn\n100k", "itch\nmix",
                            "match\nheavy"], fontsize=9)
        ax.set_title(title, loc="left")
        ax.legend(frameon=False, fontsize=9)
        ax.grid(axis="y", linewidth=0.5)
    fig.tight_layout()
    fig.savefig("results/bench_summary.png", dpi=150)
    plt.close(fig)


if __name__ == "__main__":
    data = load_samples()
    rows = [r for r in load_summary() if r["workload"] in WORKLOAD_LABELS]
    hist_grid(data)
    summary_bars(rows)
    print("wrote results/bench_hist.png, results/bench_summary.png")
