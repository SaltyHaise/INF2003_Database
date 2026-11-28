#!/usr/bin/env python3
"""Charts for docs/pgm_benchmark.md from one bench/results/<run>/ directory.

Usage: bench/make_charts.py bench/results/<run> <output dir>
Every chart has a matching table in the benchmark doc (the aqua series is
below 3:1 contrast on the light surface, so the table is the relief).
"""
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

SURFACE = "#fcfcfb"
TEXT = "#0b0b0b"
TEXT2 = "#52514e"
GRID = "#e4e3df"
SERIES = {"seq": "#2a78d6", "btree": "#eb6834", "pgm64": "#1baf7a"}  # validated slots 1-3
LABEL = {"seq": "Seq scan", "btree": "B-tree", "pgm64": "PGM (ε=64)"}


def read(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def style(ax, title, ylabel):
    ax.set_facecolor(SURFACE)
    ax.set_title(title, loc="left", color=TEXT, fontsize=11)
    ax.set_ylabel(ylabel, color=TEXT2)
    ax.tick_params(colors=TEXT2, length=0)
    for s in ax.spines.values():
        s.set_visible(False)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)


def grouped_bars(ax, groups, configs, value, legend_loc="upper left"):
    width = 0.8 / len(configs)
    for i, cfg in enumerate(configs):
        xs = [g + (i - (len(configs) - 1) / 2) * width for g in range(len(groups))]
        ax.bar(xs, [value(grp, cfg) for grp in groups], width=width,
               color=SERIES[cfg], label=LABEL[cfg], edgecolor=SURFACE, linewidth=2)
    ax.set_xticks(range(len(groups)), groups)
    ax.legend(frameon=False, labelcolor=TEXT2, loc=legend_loc, ncols=len(configs))


def main():
    run, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    plt.rcParams.update({"figure.facecolor": SURFACE, "font.size": 9})

    summary = read(os.path.join(run, "summary.csv"))
    med = {(r["dataset"], r["config"], r["query"]): float(r["median_ms"]) for r in summary}
    queries = ["eq_hit", "eq_miss", "dup_hot", "range_7d", "range_90d", "range_3y"]
    fig, ax = plt.subplots(figsize=(8, 3.6))
    grouped_bars(ax, queries, ["seq", "btree", "pgm64"], lambda q, c: med[("skew_10m", c, q)])
    ax.set_yscale("log")
    style(ax, "Median query time, skew_10m (10M rows), warm cache — log scale", "ms")
    fig.tight_layout()
    fig.savefig(os.path.join(out, "latency_skew_10m.png"), dpi=150)

    builds = read(os.path.join(run, "builds.csv"))
    size = {(r["dataset"], r["config"]): int(r["index_bytes"]) / 2**20 for r in builds}
    datasets = [d for d in ["skew_1m", "skew_10m", "uniform_1m", "dup_1m", "sparse_1m"]
                if (d, "btree") in size]
    fig, ax = plt.subplots(figsize=(8, 3.2))
    grouped_bars(ax, datasets, ["btree", "pgm64"], lambda d, c: size[(d, c)], legend_loc="upper right")
    style(ax, "Index size by dataset", "MiB")
    fig.tight_layout()
    fig.savefig(os.path.join(out, "index_size.png"), dpi=150)

    delta = [r for r in read(os.path.join(run, "delta.csv")) if r["query"] == "eq_hit"]
    fig, ax = plt.subplots(figsize=(8, 3.2))
    for cfg in ["btree", "pgm64"]:
        pts = sorted((int(r["inserted"]), float(r["median_ms"])) for r in delta if r["config"] == cfg)
        ax.plot([str(p[0]) for p in pts], [p[1] for p in pts], color=SERIES[cfg], linewidth=2,
                marker="o", markersize=8, markeredgecolor=SURFACE, markeredgewidth=2,
                label=LABEL[cfg])
    style(ax, "Equality lookup vs rows inserted after build, skew_1m", "median ms")
    ax.set_xlabel("rows inserted after CREATE INDEX (pgm: un-merged delta)", color=TEXT2)
    ax.set_ylim(bottom=0)
    ax.legend(frameon=False, labelcolor=TEXT2, loc="upper left")
    fig.tight_layout()
    fig.savefig(os.path.join(out, "delta_growth.png"), dpi=150)


if __name__ == "__main__":
    main()
