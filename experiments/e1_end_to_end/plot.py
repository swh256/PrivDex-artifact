#!/usr/bin/env python3
"""E1: online time of three whole workloads under ORQ, Random, SPECIAL and PrivDex.

Prints the numbers that the paper quotes for this figure and writes e1_end_to_end.pdf and .png.
"""

from __future__ import annotations

import statistics
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.figure import Figure  # noqa: E402
from matplotlib.patches import Patch  # noqa: E402
from matplotlib.ticker import FuncFormatter  # noqa: E402
from privdex_exp import load_results, query_times, workload_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

PANELS = {"tpch": "TPC-H@SF1", "forest": "Forest", "census": "Census"}
ARMS = {"ORQ": "ORQ", "Random": "Random", "SPECIAL": "SPECIAL", "PrivDex": "PrivDex (ours)"}
WIDTH = 0.245  # of a bar


def mean_seconds(rows: list) -> dict[str, dict[str, float]]:
    """workload -> {arm: time of all its queries, mean over the seeds}, in drawing order."""
    times = workload_times(rows, "mean")
    result = {}
    for workload in PANELS:
        by_arm = {arm: times[workload, arm] for arm in ARMS if (workload, arm) in times}
        if by_arm and "PrivDex" not in by_arm:
            raise ValueError(f"{workload}: no rows of PrivDex, to which all times are compared")
        if by_arm:
            result[workload] = {
                arm: statistics.fmean(by_seed.values()) / 1000 for arm, by_seed in by_arm.items()
            }
    if not result:
        raise ValueError(f"no rows of the workloads {', '.join(PANELS)}")
    return result


def print_numbers(rows: list, seconds: dict[str, dict[str, float]]) -> None:
    """The ratios in the figure, how many queries use an index, and the times per TPC-H query."""
    sizes = Counter(workload for workload, _ in {(r.workload, r.query) for r in rows})
    scans = {(r.workload, r.arm, r.seed, r.query) for r in rows if r.rows_read is not None}
    indexed = Counter(key[:3] for key in scans)
    print("workload  arm       time (s)  / PrivDex  queries with an index scan, seed by seed")
    for workload, by_arm in seconds.items():
        seeds = sorted({r.seed for r in rows if r.workload == workload})
        for arm, value in by_arm.items():
            numbers = f"{value:9,.1f}  {p.ratio(value / by_arm['PrivDex']):>9}"
            counts = " ".join(str(indexed[workload, arm, seed]) for seed in seeds)
            print(f"{workload:8}  {arm:8} {numbers}  {counts} of {sizes[workload]}")
    per_query = defaultdict(list)
    for (workload, query, arm, _seed), ms in query_times(rows, "mean").items():
        if workload == "tpch":
            per_query[query, arm].append(ms / 1000)
    if per_query:
        print("\nTPC-H query" + "".join(f"{arm + ' (s)':>13}" for arm in seconds["tpch"]))
    for query in dict.fromkeys(query for query, _ in per_query):
        means = (statistics.fmean(per_query[query, arm]) for arm in seconds["tpch"])
        print(f"{query:11}" + "".join(f"{mean:13,.1f}" for mean in means))


def draw(seconds: dict[str, dict[str, float]]) -> Figure:
    """One panel per workload; above each bar its ratio to PrivDex and its time."""
    fig, axes = plt.subplots(
        1, len(seconds), figsize=(7.0, 2.2), layout="constrained", squeeze=False
    )
    labels = []
    for ax, (workload, by_arm) in zip(axes[0], seconds.items(), strict=True):
        for i, (arm, value) in enumerate(by_arm.items()):
            x = (i - (len(by_arm) - 1) / 2) * WIDTH
            ax.bar(x, value, WIDTH, zorder=3, **p.fill(arm))
            text = p.ratio(value / by_arm["PrivDex"])
            labels.append(p.bar_label(ax, x, value, text, gap=10.5, fontsize=8.0))
            text = f"{value:,.0f} s" if value >= 10 else f"{value:.2g} s"
            labels.append(p.bar_label(ax, x, value, text, fontsize=6.3, color="#333333"))
        ax.set_xlim(-0.5, 0.5)
        ax.set_xticks([])
        ax.set_xlabel(PANELS[workload], fontsize=10, labelpad=3)
        ax.yaxis.set_major_formatter(FuncFormatter(lambda value, _: f"{value:,g}"))
        p.clean_axes(ax, size=9)
    axes[0][0].set_ylabel("Online time (s)", fontsize=10)
    shown = [arm for arm in ARMS if any(arm in by_arm for by_arm in seconds.values())]
    handles = [Patch(label=ARMS[arm], **p.fill(arm)) for arm in shown]
    spacing = {"handlelength": 1.8, "handletextpad": 0.8, "columnspacing": 1.4}
    p.legend(fig, handles, fontsize=9.5, borderpad=0.4, labelspacing=0.5, **spacing)
    p.fit_tops(labels)
    return fig


def main() -> None:
    options = p.parser(__doc__.splitlines()[0], *(f"e1_{name}.csv.gz" for name in PANELS))
    args = p.read_arguments(options)
    try:
        rows = load_results(args.results, args.paper)
        seconds = mean_seconds(rows)
    except (OSError, ValueError) as error:
        options.error(str(error))
    print_numbers(rows, seconds)
    p.save(draw(seconds), args.out, "e1_end_to_end")


if __name__ == "__main__":
    main()
