#!/usr/bin/env python3
"""E6: measured online time of 39 index designs over the cost that the advisor's model predicts.

Prints the numbers that the paper quotes for this figure; writes e6_advisor.pdf and .png.
"""

from __future__ import annotations

import csv
import gzip
import math
import statistics
import sys
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.axes import Axes  # noqa: E402
from matplotlib.figure import Figure  # noqa: E402
from matplotlib.lines import Line2D  # noqa: E402
from matplotlib.ticker import FormatStrFormatter, MaxNLocator  # noqa: E402
from privdex_exp import Row, load_measurements, workload_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

RECORDS = ("e6_random_designs.csv.gz", "e6_top_designs.csv.gz")
T_95 = {2: 12.706, 3: 4.303, 4: 3.182, 5: 2.776}  # Student's t, two-sided 95 %, by number of seeds
# First letter of a design's name -> legend, marker, its size there, color, size, line width, zorder
GROUPS = {
    "A": ("Advisor design", "*", 9, p.COLOR["PrivDex"], 90, 0.5, 5),
    "R": ("Random design", "o", 5, "#8C8C8C", 26, 1.2, 3),
    "T": ("Predicted top 17", "^", 5.5, "#2F8F7E", 24, 0.9, 4),
    "E": ("Empty design", "s", 5.5, p.INK, 42, 1.3, 4),
}


class Point(NamedTuple):
    """A measured design."""

    cost: float  # predicted, in billion what-if units
    ratio: float  # its time over the advisor design's, both means over the seeds
    by_seed: list[float]  # the same ratio for each seed


def read_costs(path: Path) -> tuple[dict[str, dict[str, float]], list[float]]:
    """Predicted cost of each query under the designs with a name; total cost of all designs."""
    with gzip.open(path, "rt") if path.suffix == ".gz" else path.open() as fh:
        rows = list(csv.DictReader(fh))
    costs = [{key: float(value) for key, value in row.items() if key[0] == "Q"} for row in rows]
    named = {row["design"]: cost for row, cost in zip(rows, costs, strict=True)}
    return named, sorted(math.fsum(cost.values()) for cost in costs)


def compare(measurements: list[list[Row]], costs: dict[str, dict[str, float]]) -> dict[str, Point]:
    """Every design, compared with the advisor design of its own measurement."""
    points = {}
    for rows in measurements:
        queries = {row.query for row in rows}
        times = {arm: by_seed for (_, arm), by_seed in workload_times(rows).items()}
        if "Advisor" not in times:
            raise ValueError(f"no runs of Advisor next to {', '.join(times)}: nothing to compare")
        if unknown := times.keys() - costs.keys():
            raise ValueError(f"no predicted cost of {', '.join(sorted(unknown))}")
        base = times["Advisor"]
        for arm, by_seed in times.items():
            cost = math.fsum(costs[arm][query] for query in queries) / 1e9
            ratio = sum(by_seed.values()) / sum(base.values())
            points[arm] = Point(cost, ratio, [by_seed[seed] / base[seed] for seed in base])
    return dict(sorted(points.items()))


def spearman(points: list[Point]) -> float:
    """Rank correlation of predicted cost and measured time; equal values share their rank."""

    def ranks(values: list[float]) -> list[float]:
        return [sum(x < v for x in values) + sum(x == v for x in values) / 2 for v in values]

    return statistics.correlation(*(ranks([point[i] for point in points]) for i in (0, 1)))


def print_numbers(points: dict[str, Point], totals: list[float]) -> None:
    """Every design, then the numbers in the paper's text."""
    base = points["Advisor"].cost
    print("        predicted cost        time / the advisor design's: ratio of the means (figure),")
    print("design  (billion)  / Advisor  mean of the ratios per seed and its 95 % interval")
    for name, (cost, ratio, by_seed) in sorted(points.items(), key=lambda item: item[1].cost):
        mean, interval = statistics.fmean(by_seed), ""
        if len(by_seed) in T_95:
            half = T_95[len(by_seed)] * statistics.stdev(by_seed) / math.sqrt(len(by_seed))
            interval = f"{mean - half:.3f} to {mean + half:.3f}"
        print(f"{name:7} {cost:9.4f}  {cost / base:9.4f}  {ratio:9.3f} {mean:9.3f}  {interval}")
    drawn, top = ([point for name, point in points.items() if name[0] == key] for key in "RT")
    near = [statistics.fmean(point.by_seed) for point in top if point.cost <= 1.01 * base]
    far = [statistics.fmean(point.by_seed) for point in top if point.cost > 1.01 * base]
    print()
    for title, ratios in (
        ("random designs, ratio of the means", [point.ratio for point in drawn]),
        ("top designs, mean of the ratios", near + far),
        ("  within 1 % of the advisor design's predicted cost", near),
        ("  the others", far),
    ):
        if ratios:
            print(f"{title}: {min(ratios):.2f}x to {max(ratios):.2f}x", end="")
            print(f", mean {statistics.fmean(ratios):.2f}x, {len(ratios)} designs")
    if len(drawn) > 2:
        print(f"Spearman's rho of predicted cost and time, random designs: {spearman(drawn):.2f}")
    print(f"all {len(totals):,} designs: lowest predicted cost {totals[0]:.6g}, then", end=" ")
    print(f"{totals[1]:.6g}; {sum(t <= 1.15 * totals[0] for t in totals) - 1} more within 15 %")


def draw(points: dict[str, Point]) -> Figure:
    """One marker per design; an inset enlarges the advisor design and the top designs."""

    def show(ax: Axes, group: str, size: float, width: float) -> None:
        _, marker, _, color, _, _, zorder = GROUPS[group]
        face, edge = (color, "white") if group == "A" else ("none", color)
        look = {"marker": marker, "facecolors": face, "edgecolors": edge, "zorder": zorder}
        x, y = zip(*(point[:2] for name, point in points.items() if name[0] == group), strict=True)
        ax.scatter(x, y, s=size, linewidths=width, **look)

    fig, ax = plt.subplots(figsize=(237 / 72, 1.7))
    dashed = {"color": p.INK, "ls": (0, (4, 2.5)), "zorder": 2}
    ax.axhline(1, lw=0.8, **dashed)
    handles = []
    for group, (text, marker, key_size, color, size, width, _) in GROUPS.items():
        if number := sum(name[0] == group for name in points):
            show(ax, group, size, width)
            text = "Top design" if group == "T" and number < 17 else text  # only some of them
            look = {"mfc": color, "mec": "white"} if group == "A" else {"mfc": "none", "mec": color}
            look |= {"ls": "none", "marker": marker, "ms": key_size, "mew": width}
            handles.append(Line2D([], [], label=text, **look))
    costs, ratios = zip(*(point[:2] for point in points.values()), strict=True)
    ax.set_xlim(min(costs) / 1.06, max(costs) * 1.05)
    ax.set_ylim(min(0.93, min(ratios) / 1.07), max(ratios) * 1.07)
    top = [point[:2] for name, point in points.items() if name[0] == "T"]
    # With only some of the queries, the top designs can be far from the advisor's: no inset then.
    if top and max(top)[0] < 1.2 * points["Advisor"].cost:
        # The window leaves 0.02 free on each side and ends at a full hundredth.
        window = [
            (math.floor(100 * min(v) - 2) / 100, math.ceil(100 * max(v) + 2) / 100)
            for v in zip(points["Advisor"][:2], *top, strict=True)
        ]
        zoom = ax.inset_axes((0.65, 0.16, 0.34, 0.36), xlim=window[0], ylim=window[1])
        zoom.axhline(1, lw=0.6, **dashed)
        show(zoom, "T", 16, 0.7)
        show(zoom, "A", 50, 0.4)
        zoom.xaxis.set_major_locator(MaxNLocator(4, steps=[1, 2, 5, 10]))
        zoom.set_yticks([1.0, 1.1])
        zoom.tick_params(labelsize=6, length=1.5, width=0.5, pad=1)
        zoom.spines[:].set(linewidth=0.8, edgecolor="#444444")
        for line in ax.indicate_inset_zoom(zoom, edgecolor="#444444", lw=1.0, alpha=1).connectors:
            line.set_visible(False)
    p.clean_axes(ax, color="#DDDDDD", lw=0.6, ls="-", alpha=1)
    for axis in (ax.xaxis, ax.yaxis):
        axis.set_major_locator(MaxNLocator(6, steps=[1, 2.5, 5, 10]))
        axis.set_major_formatter(FormatStrFormatter("%g"))
    ax.tick_params(length=2.5, width=0.6, pad=2)
    ax.spines[["left", "bottom"]].set_linewidth(0.7)
    ax.set_xlabel("Predicted cost (billion what-if units)", fontsize=p.SIZE["axis"], labelpad=2)
    ax.set_ylabel("Measured time\n(advisor = 1)", fontsize=p.SIZE["axis"], labelpad=2)
    left, right = 0.1731, 0.99
    middle = (left + right) / 2
    place = {"loc": "upper center", "bbox_to_anchor": (middle, 1.0), "ncol": 2, "borderpad": 0.4}
    space = {"handlelength": 2.0, "handletextpad": 0.3, "columnspacing": 0.9, "borderaxespad": 0.1}
    p.legend(fig, handles, labelspacing=0.5, labelcolor=p.INK, **place, **space)
    fig.subplots_adjust(top=0.85, left=left, right=right)
    return fig


def main() -> None:
    options = p.parser(__doc__.splitlines()[0], *RECORDS)
    default = p.RECORDS / "e6_predicted_costs.csv.gz"
    options.add_argument("--costs", type=Path, default=default, help="output of designs.py price")
    args = p.read_arguments(options)
    try:
        costs, totals = read_costs(args.costs)
        points = compare(load_measurements(args.results, args.paper), costs)
    except (OSError, ValueError) as error:
        options.error(str(error))
    print_numbers(points, totals)
    p.save(draw(points), args.out, "e6_advisor")


if __name__ == "__main__":
    main()
