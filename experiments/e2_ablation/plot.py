#!/usr/bin/env python3
"""Ablation on TPC-H: online time of each index structure and selection method over PrivDex's.

    python3 experiments/e2_ablation/plot.py [--results FILE ...] [--out DIR]

Every arm is compared with the PrivDex runs in its own results file, which were timed next to it.
The label of a bar is the ratio of the two workload times, each a mean over the seeds.
"""

from __future__ import annotations

import sys
from collections import defaultdict
from pathlib import Path
from statistics import fmean

import matplotlib.pyplot as plt
from matplotlib.patches import Patch
from matplotlib.ticker import FuncFormatter, MaxNLocator

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from privdex_exp import Row, load_measurements, query_times, workload_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

ADVISOR_BLUE = "#7B87C6"  # the private advisor without PrivDex's index families
BARS = {  # arm -> (group, side in the group, look)
    "SPECIAL+rule": (0, -1, "SPECIAL"),
    "SPECIAL+advisor": (0, 1, ADVISOR_BLUE),
    "IDX1+rule": (1, -1, "SPECIAL"),
    "PrivDex": (1, 1, "PrivDex"),
}


def mean_seconds(rows: list[Row]) -> dict[str, dict[str, float]]:
    """Time of each query, and of all together, under each arm of a measurement: means over seeds.

    Raises ValueError when an arm lacks a query or a seed that another arm has.
    """
    times: dict = defaultdict(lambda: defaultdict(list))
    for (_, query, arm, _seed), ms in query_times(rows).items():
        times[query][arm].append(ms / 1000)
    for (_, arm), by_seed in workload_times(rows).items():
        times["all"][arm] = [ms / 1000 for ms in by_seed.values()]
    return {query: {arm: fmean(v) for arm, v in arms.items()} for query, arms in times.items()}


def compare(measurements: list[list[Row]]) -> dict[str, float]:
    """Arm -> its workload time over PrivDex's in the same measurement. Prints all times."""
    ratios = {}
    for rows in measurements:
        seconds = mean_seconds(rows)
        arms = [arm for arm in BARS if arm in seconds["all"]]
        if "PrivDex" not in arms:
            raise ValueError(f"no PrivDex runs next to {', '.join(arms)}: nothing to compare with")
        own = {arm: seconds["all"][arm] / seconds["all"]["PrivDex"] for arm in arms}
        ratios |= own
        print("time (s) ", *(f"{arm:>15}" for arm in arms))
        for query, by_arm in seconds.items():
            print(f"{query:9}", *(f"{by_arm[arm]:15,.1f}" for arm in arms))
        print("/ PrivDex", *(f"{own[arm]:15.4f}" for arm in arms), end="\n\n")
    return {arm: ratios[arm] for arm in BARS if arm in ratios}


def draw(ratios: dict[str, float]) -> plt.Figure:
    """One bar per arm: its time over PrivDex's."""
    fig, ax = plt.subplots(figsize=(3.4, 1.15), layout="constrained")
    labels, width, gap = [], 0.34, 0.02
    for arm, value in ratios.items():
        group, side, look = BARS[arm]
        x = group + side * (width + gap) / 2
        ax.bar(x, value, width, zorder=3, **p.fill(look))
        labels.append(p.bar_label(ax, x, value, p.ratio(value)))
    ax.axhline(1, **p.AT_ONE)
    ax.set_xticks([0, 1], ["SPECIAL index", "IDX1-IDX3"])
    ax.set_xlim(-0.6, 1.6)
    ax.yaxis.set_major_locator(MaxNLocator(4, steps=[1, 2, 5, 10], integer=True))
    ax.yaxis.set_major_formatter(FuncFormatter(lambda value, _: f"{value:.2f}"))
    ax.set_ylabel("Online time\n(PrivDex = 1)", fontsize=p.SIZE["axis"])
    p.clean_axes(ax)
    names = {"SPECIAL": "SPECIAL", ADVISOR_BLUE: "Private advisor", "PrivDex": "PrivDex (ours)"}
    p.legend(fig, [Patch(label=name, **p.fill(look)) for look, name in names.items()])
    p.fit_tops(labels)
    return fig


def main() -> None:
    names = ("e2_ablation_rule.csv.gz", "e2_ablation_advisor.csv.gz")
    options = p.parser(__doc__.splitlines()[0], *names)
    args = p.read_arguments(options)
    try:
        ratios = compare(load_measurements(args.results, args.paper))
    except (OSError, ValueError) as error:
        options.error(str(error))
    p.save(draw(ratios), args.out, "e2_ablation")


if __name__ == "__main__":
    main()
