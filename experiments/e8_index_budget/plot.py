#!/usr/bin/env python3
"""E8: online time of the three workloads for five budgets of the indexes.

Prints the numbers that the paper quotes for this figure and writes e8_index_budget.pdf and .png.
"""

from __future__ import annotations

import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from statistics import fmean, stdev

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.figure import Figure  # noqa: E402
from matplotlib.ticker import FuncFormatter, MaxNLocator  # noqa: E402
from privdex_exp import load_results, workload_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

PANELS = {"tpch": "TPC-H", "forest": "Forest", "census": "Census"}
BUDGETS = (0.5, 1, 2, 4, 8)  # eps_idx
DEFAULT = 2
LOOK = {
    "tpch": {"color": "#B5651D", "marker": "D"},
    "forest": {"color": "#3B4F9A", "marker": "v"},
    "census": {"color": "#D6457F", "marker": "h"},
}
# Ticks for the paper's records; the y axes start at the first one and not at zero.
TICKS = {"tpch": (1000, 1500, 2000), "forest": (4000, 6000, 8000), "census": (250, 350, 450)}
# 97.5% quantiles of Student's t distribution by the number of seeds.
T_QUANTILE = {2: 12.706, 3: 4.303, 4: 3.182, 5: 2.776}


@dataclass(frozen=True)
class Point:
    """Total online time of a workload under one budget, in seconds."""

    mean: float
    ratio: float  # mean over the mean at the default budget
    ratio_low: float  # 95% interval of the ratios of the single seeds; no width for one seed
    ratio_high: float
    rows_read: float  # by the index scans, over those at the default budget
    indexed: list[int]  # queries with an index scan, seed by seed


def half_width(values: list[float]) -> float:
    """Half of the 95% interval of the mean."""
    if len(values) == 1:
        return 0.0
    return T_QUANTILE[len(values)] * stdev(values) / len(values) ** 0.5


def read_points(rows: list) -> dict[str, dict[float, Point]]:
    """workload -> {eps_idx: point}. Raises ValueError without runs at the default budget."""
    times = workload_times(rows, "mean")
    scans = {(r.workload, r.arm, r.seed, r.query): r.rows_read for r in rows}
    read, indexed = defaultdict(int), defaultdict(int)
    for (workload, arm, seed, _query), count in scans.items():
        read[workload, arm] += count or 0
        indexed[workload, arm, seed] += count is not None
    points: dict[str, dict[float, Point]] = {}
    for workload in PANELS:
        reference = times.get((workload, f"PrivDex_eps{DEFAULT}"))
        for budget in BUDGETS:
            arm = f"PrivDex_eps{budget:g}"
            if (workload, arm) not in times:
                continue
            if reference is None:
                raise ValueError(f"{workload}: no runs at the default budget, PrivDex_eps{DEFAULT}")
            seconds = [ms / 1000 for ms in times[workload, arm].values()]
            default = [ms / 1000 for ms in reference.values()]
            ratios = [a / b for a, b in zip(seconds, default, strict=True)]
            points.setdefault(workload, {})[budget] = Point(
                fmean(seconds),
                fmean(seconds) / fmean(default),
                fmean(ratios) - half_width(ratios),
                fmean(ratios) + half_width(ratios),
                read[workload, arm] / max(read[workload, f"PrivDex_eps{DEFAULT}"], 1),
                [indexed[workload, arm, seed] for seed in times[workload, arm]],
            )
    if not points:
        raise ValueError(f"no rows of the workloads {', '.join(PANELS)}")
    return points


def print_points(points: dict[str, dict[float, Point]]) -> None:
    """The numbers behind the figure."""
    print("workload  eps_idx   time (s)  / default   95% interval  rows read  with an index scan")
    for workload, by_budget in points.items():
        for budget, point in by_budget.items():
            interval = f"{point.ratio_low:.3f}-{point.ratio_high:.3f}"
            print(
                f"{workload:8}{budget:>9g}{point.mean:11,.1f}{point.ratio:10.3f}x{interval:>15}"
                f"{point.rows_read:10.3f}x  {' '.join(map(str, point.indexed))}"
            )


def draw(points: dict[str, dict[float, Point]]) -> Figure:
    """One panel per workload, each with its own axis."""
    shape = {"wspace": 0.6}
    size = (3.5146, 0.9)  # inches; the cropped file fits into a column of the paper
    fig, axes = plt.subplots(1, len(points), figsize=size, gridspec_kw=shape, squeeze=False)
    for ax, (workload, by_budget) in zip(axes[0], points.items(), strict=True):
        budgets, series = list(by_budget), list(by_budget.values())
        means = [q.mean for q in series]
        low, high = min(means), max(means)
        ax.plot(budgets, means, lw=1.3, ms=4.4, mew=0.5, mec="white", zorder=4, **LOOK[workload])
        ticks = TICKS[workload]
        if ticks[0] <= low and ticks[1] <= high <= 1.2 * ticks[-1]:
            ax.set_ylim(ticks[0], high + 0.06 * (high - ticks[0]))
            ax.set_yticks([tick for tick in ticks if tick <= high])
        else:  # a small run
            ax.set_ylim(0, 1.06 * high)
            ax.yaxis.set_major_locator(MaxNLocator(3))
        ax.yaxis.set_major_formatter(FuncFormatter(lambda value, _: f"{value:,g}"))
        ax.set_xscale("log", base=2)
        ax.set_xlim(0.38, 10.5)
        ax.minorticks_off()
        ax.set_xticks(BUDGETS, [f"{budget:g}" for budget in BUDGETS])
        ax.set_title(PANELS[workload], fontsize=p.SIZE["axis"], color=p.INK, pad=3)
        p.clean_axes(ax, color="#DDDDDD", lw=0.6, alpha=1)
        ax.tick_params(colors=p.INK, length=2.5, width=0.6, pad=2)
    text = {"fontsize": p.SIZE["axis"], "color": p.INK}
    axes[0][0].set_ylabel("Online time (s)", **text)
    xlabel = r"Index budget $\varepsilon_{\mathrm{idx}}$"
    axes[0][len(points) // 2].set_xlabel(xlabel, **text)
    return fig


def main() -> None:
    options = p.parser(__doc__.splitlines()[0], *(f"e8_{name}.csv.gz" for name in PANELS))
    args = p.read_arguments(options)
    try:
        points = read_points(load_results(args.results, args.paper))
    except (OSError, ValueError) as error:
        options.error(str(error))
    print_points(points)
    p.save(draw(points), args.out, "e8_index_budget")


if __name__ == "__main__":
    main()
