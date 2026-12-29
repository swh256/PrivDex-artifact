#!/usr/bin/env python3
"""Rows read by three scan planners on multi-attribute queries, relative to DP-Planning."""

from __future__ import annotations

import csv
import math
import sys
from collections import defaultdict
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import Patch, Polygon  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

OURS, OTHERS = "DP-Planning", ("Separate", "Merge All")
WIDTH, GAP = 0.27, 0.015  # of a bar; one query takes 1
STEP = 3  # of the ticks
LOOKS = {
    "DP-Planning (ours)": p.fill("PrivDex"),
    "Separate": p.fill("#7F8C9A"),
    "Merge All": p.fill("ORQ") | {"hatch": "////"},  # dense, because the bars are thin
}


def read_counts(paths: list[Path]) -> dict[tuple[str, str], dict[str, dict[str, int]]]:
    """(query, index) -> seed -> planner -> rows read, for lookups with two or more key intervals.

    A lookup of one interval leaves nothing to plan: every planner scans the same range. Raises
    ValueError when a file is not an output of count.py.
    """
    counts: dict = defaultdict(lambda: defaultdict(dict))
    for path in paths:
        with path.open(newline="") as file:
            lines = csv.DictReader(file)
            if "key_intervals" not in (lines.fieldnames or ()):
                raise ValueError(f"{path}: not an output of count.py")
            for line in lines:
                if int(line["key_intervals"]) >= 2:
                    seeds = counts[line["query"], line["index"]]
                    seeds[line["seed"]][line["planner"]] = int(line["rows_read"])
    return counts


def query_ratios(counts: dict) -> dict[str, dict[str, list[float]]]:
    """Query -> planner -> one ratio to DP-Planning per index, the median over the seeds."""
    ratios: dict = defaultdict(lambda: defaultdict(list))
    for (query, _index), seeds in sorted(counts.items()):
        for planner in OTHERS:
            by_seed = [rows[planner] / rows[OURS] for rows in seeds.values()]
            ratios[query][planner].append(median(by_seed))
    return ratios


def print_numbers(counts: dict, ratios: dict[str, dict[str, list[float]]]) -> None:
    """The height of every bar, and how often another planner reads less than DP-Planning."""
    print("rows read / rows read by DP-Planning, median of the indexes (range over the indexes)")
    for query, planners in ratios.items():
        bars = [f"{o} {median(r):.2f} ({min(r):.2f} to {max(r):.2f})" for o, r in planners.items()]
        print(f"{query}: {', '.join(bars)}; indexes: {len(planners[OTHERS[0]])}")
    lookups = [rows for seeds in counts.values() for rows in seeds.values()]
    fewer = sum(rows[other] < rows[OURS] for rows in lookups for other in OTHERS)
    print(f"another planner reads fewer rows: {fewer} of {len(OTHERS) * len(lookups)} comparisons")


def draw(queries: dict[str, list[float]]) -> plt.Figure:
    """queries: name -> rows read by Separate and by Merge All over those of DP-Planning."""
    plt.rcParams["hatch.linewidth"] = 0.6  # points
    fig, ax = plt.subplots(figsize=(3.4, 1.4), layout="constrained")
    *_, second, highest = sorted(ratio for ratios in queries.values() for ratio in ratios)
    # The highest bar is cut if it is far above all others.
    top = STEP * math.ceil((second if highest > 2 * second else highest) / STEP)
    for i, ratios in enumerate(queries.values()):
        for k, (look, height) in enumerate(zip(LOOKS.values(), [1, *ratios], strict=True)):
            x = i + (k - 1) * (WIDTH + GAP)
            ax.bar(x, height, WIDTH, zorder=3, **look)
            if height > top:
                left, right = x - WIDTH / 2 - 0.06, x + WIDTH / 2 + 0.06
                low, high, slant = 0.855 * top, 0.905 * top, 0.02 * top
                band = [(left, low), (right, low + slant), (right, high + slant), (left, high)]
                ax.add_patch(Polygon(band, facecolor="white", edgecolor="none", zorder=4))
                style = {"fontsize": p.SIZE["label"], "color": p.INK, "bbox": p.MASK, "zorder": 5}
                place = {"ha": "left", "va": "center"}
                ax.text(right + 0.06, 0.875 * top, f"{height:.0f}x", **place, **style)
    ax.set_ylim(0, top)
    ax.set_yticks(range(0, top + 1, STEP))
    ax.set_xticks(range(len(queries)), list(queries))
    ax.set_xlim(-0.5, len(queries) - 0.5)
    ax.set_xlabel("Different queries", fontsize=p.SIZE["axis"])
    # The title is longer than the axis, so it ends near its top and leaves the legend free.
    title = {"y": 1.031, "ha": "right", "multialignment": "center", "fontsize": p.SIZE["axis"]}
    ax.set_ylabel("Tuples read\n(DP-Planning = 1)", **title)
    p.clean_axes(ax)
    ax.spines["bottom"].set_zorder(3.5)  # above the bars, below the cut
    p.legend(fig, [Patch(label=label, **look) for label, look in LOOKS.items()])
    return fig


def main() -> None:
    """Command line."""
    options = p.parser(__doc__, "e5_scan_planning.csv")
    args = p.read_arguments(options)
    try:
        counts, paper = read_counts(args.results), read_counts(args.paper)
    except (OSError, ValueError) as error:
        options.error(str(error))
    if not counts:
        options.error("no figure: no lookup with two or more key intervals in the results")
    lookups, needed = (sum(map(len, data.values())) for data in (counts, paper))
    if lookups < needed:
        print(f"warning: only {lookups} of the paper's {needed} lookups", file=sys.stderr)
    ratios = query_ratios(counts)
    print_numbers(counts, ratios)
    bars = {q: [median(planners[o]) for o in OTHERS] for q, planners in ratios.items()}
    p.save(draw(bars), args.out, "e5_scan_planning")


if __name__ == "__main__":
    main()
