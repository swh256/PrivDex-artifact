#!/usr/bin/env python3
"""E7: predicted cost of the selected design over the selection budget, for two noise scales.

The cost of a design is divided by that of the design selected without noise; a point is the mean
over the seeds.
"""

from __future__ import annotations

import csv
import gzip
import sys
from collections import defaultdict
from pathlib import Path
from statistics import fmean

import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE)]
from privdex_exp import plotting as p  # noqa: E402
from selections import COLUMNS, METHODS, WITHOUT_NOISE  # noqa: E402

PANELS = {"tpch": "TPC-H", "forest": "Forest", "census": "Census"}
LOOK = {
    "PrivDex": {"label": "PrivDex", "color": p.COLOR["PrivDex"], "marker": "o", "ls": "-"},
    "Naive": {"label": "Naive", "color": p.COLOR["Random"], "marker": "s", "ls": "--"},
}
TICKS = {0.001: "", 0.01: ".01", 0.1: "", 1: "1", 10: "", 100: "100"}

Points = dict[str, dict[str, dict[float, list[float]]]]


def read(files: list[Path]) -> Points:
    """Workload -> method -> eps_sel -> relative cost under each seed."""
    reference: dict[str, float] = {}
    costs: dict = defaultdict(lambda: defaultdict(lambda: defaultdict(dict)))
    for path in files:
        with (gzip.open if path.suffix == ".gz" else open)(path, "rt", newline="") as file:
            table = csv.DictReader(file)
            if tuple(table.fieldnames or ()) != COLUMNS:
                raise ValueError(f"{path} is not an output of selections.py")
            for row in table:
                workload, method, cost = (
                    row["workload"],
                    row["method"],
                    float(row["predicted_cost"]),
                )
                if method == WITHOUT_NOISE:
                    reference[workload] = cost
                else:
                    costs[workload][method][float(row["eps_sel"])][row["seed"]] = cost
    if missing := sorted(set(costs) - set(reference)):
        raise ValueError(f"no selection without noise for {', '.join(missing)}")
    if not costs:
        raise ValueError("no selections in the results")
    return {
        w: {
            m: {
                e: [c / reference[w] for c in by_seed.values()]
                for e, by_seed in sorted(by_e.items())
            }
            for m, by_e in by_method.items()
        }
        for w, by_method in costs.items()
    }


def report(points: Points) -> None:
    """Mean relative cost of every point."""
    budgets = sorted({e for methods in points.values() for by_e in methods.values() for e in by_e})
    print("mean relative cost at eps_sel =", *(f"{e:>7g}" for e in budgets))
    for workload, title in PANELS.items():
        for method in METHODS:
            by_e = points.get(workload, {}).get(method, {})
            cells = (f"{fmean(by_e[e]):7.3f}" if e in by_e else f"{'-':>7}" for e in budgets)
            print(f"{title:8} {LOOK[method]['label']:20}", *cells)


def draw(points: Points) -> plt.Figure:
    """One panel per workload."""
    fig, axes = plt.subplots(1, 3, figsize=(3.35, 1.2), sharey=True)
    fig.subplots_adjust(left=0.158, right=0.972, top=0.785, bottom=0.265, wspace=0.24)
    style = {"lw": 1.2, "mec": "white", "mew": 0.5}
    for ax, (workload, title) in zip(axes, PANELS.items(), strict=True):
        for method in METHODS:
            by_e = points.get(workload, {}).get(method, {})
            look = {k: v for k, v in LOOK[method].items() if k != "label"}
            means = [fmean(costs) for costs in by_e.values()]
            ax.plot(list(by_e), means, ms=3.6, zorder=3, clip_on=False, **style, **look)
        ax.set_xscale("log")
        ax.set_yscale("log")
        ax.set_ylim(0.93, 15)
        ax.set_xlim(6e-4, 170)
        ax.xaxis.set_major_locator(FixedLocator(list(TICKS)))
        ax.xaxis.set_major_formatter(FuncFormatter(lambda x, _: TICKS.get(round(x, 3), "")))
        ax.yaxis.set_major_locator(FixedLocator([1, 2, 5, 10]))
        ax.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{y:g}"))
        ax.xaxis.set_minor_locator(NullLocator())
        ax.yaxis.set_minor_locator(NullLocator())
        ax.grid(axis="y", color="#DDDDDD", lw=0.6, ls="--", zorder=0)
        ax.set_axisbelow(True)
        ax.spines[["top", "right"]].set_visible(False)
        ax.tick_params(labelsize=6.6, length=2.5, pad=2, colors=p.INK)
        ax.set_title(title, fontsize=7.5, pad=1.5, color=p.INK)
    text = {"fontsize": 7.2, "color": p.INK}
    axes[0].set_ylabel("Relative cost\n(noise-free = 1)", **text)
    fig.supxlabel(r"Selection budget $\varepsilon_{\mathrm{sel}}$", x=0.572, y=0.02, **text)
    handles = [Line2D([], [], ms=3.8, **style, **LOOK[method]) for method in METHODS]
    place = {"loc": "upper center", "bbox_to_anchor": (0.572, 1.065), "ncol": 2}
    look = {"frameon": False, "fontsize": 7.2, "labelcolor": p.INK, "handlelength": 2.6}
    fig.legend(handles=handles, **place, **look)
    return fig


def main() -> None:
    options = p.parser(__doc__.splitlines()[0], "e7_selection_budget.csv.gz")
    args = p.read_arguments(options)
    try:
        points = read(args.results)
    except (OSError, ValueError) as error:
        options.error(str(error))
    report(points)
    with plt.rc_context({"font.size": 7}):
        p.save(draw(points), args.out, "e7_selection_budget", tight=False)


if __name__ == "__main__":
    main()
