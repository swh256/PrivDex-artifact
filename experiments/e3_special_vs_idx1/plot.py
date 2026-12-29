#!/usr/bin/env python3
"""SPECIAL index and IDX1 on the same columns and bins: (a) tuples read, (b) online time.

    python3 experiments/e3_special_vs_idx1/plot.py [--results FILE ...] [--out DIR]

(a) The same one-month range at five positions in the date domain, mean over the seeds.
(b) Time of the SPECIAL index over IDX1's, means over the seeds, for M1 and the TPC-H workload.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from statistics import fmean

import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Patch
from matplotlib.ticker import FuncFormatter, MultipleLocator

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from privdex_exp import Row, load_results, workload_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

MATCHING_ROWS = Path(__file__).resolve().parents[2] / "workloads" / "matching_rows.json"
RECORDS = ("e3_tuples_read.csv.gz", "e3_m1_time.csv.gz", "e2_ablation_rule.csv.gz")
SPECIAL, IDX1 = "SPECIAL+rule", "IDX1+rule"  # the arms, named as in the ablation
MONTHS = {"M1_1992": 1992, "M1_1994": 1994, "M1": 1995, "M1_1996": 1996, "M1_1997": 1997}


def tuples_read(rows: list[Row]) -> dict[str, tuple[float, float, int]]:
    """Month -> tuples that the SPECIAL index and IDX1 read (seed means), and matching tuples."""
    matching = json.loads(MATCHING_ROWS.read_text())
    result = {}
    for query, year in MONTHS.items():
        # A plan has the same count in every run, so planned and timed rows may be mixed.
        count = {(r.arm, r.seed): r.rows_read for r in rows if r.query == query}
        reads = [[n for (arm, _), n in count.items() if arm == name] for name in (SPECIAL, IDX1)]
        if all(reads):
            result[f"Sep {year}"] = (*map(fmean, reads), matching[query]["rows"])
    return result


def online_times(rows: list[Row]) -> dict[str, list[dict[int, float]]]:
    """Query or workload -> {seed: ms} with the SPECIAL index, and the same with IDX1."""
    timed = [r for r in rows if r.status == "ok" and r.arm in (SPECIAL, IDX1)]
    m1 = workload_times([r for r in timed if r.query == "M1"], "median")
    tpch = workload_times([r for r in timed if r.workload == "tpch"])
    pairs = {
        "M1 (Sep 1995)": [m1.get(("micro", arm)) for arm in (SPECIAL, IDX1)],
        "TPC-H@SF1": [tpch.get(("tpch", arm)) for arm in (SPECIAL, IDX1)],
    }
    return {name: pair for name, pair in pairs.items() if all(pair)}


def draw(months: dict[str, tuple[float, float, int]], ratios: dict[str, float]) -> plt.Figure:
    """Tuples read in each month above, ratios of the online times below."""
    ratio = {"height_ratios": (1.35, 1.0)}
    fig, (reads, time) = plt.subplots(
        2, 1, figsize=(3.4, 2.3), layout="constrained", gridspec_kw=ratio
    )
    dashes = {"color": p.INK, "lw": 0.9, "ls": (0, (2, 1.5))}
    labels, width, gap = [], 0.36, 0.02
    for i, (special, idx1, true) in enumerate(months.values()):
        left, right = i - (width + gap) / 2, i + (width + gap) / 2
        reads.bar(left, special / 1e3, width, zorder=3, **p.fill("SPECIAL"))
        reads.bar(right, idx1 / 1e3, width, zorder=3, **p.fill("IDX1"))
        reads.plot([i - width - gap, i + width + gap], [true / 1e3] * 2, zorder=4, **dashes)
        labels.append(p.bar_label(reads, left, special / 1e3, p.ratio(special / idx1)))
    reads.set_xticks(range(len(months)), months)
    reads.set_xlim(-0.6, len(months) - 0.4)
    reads.yaxis.set_major_locator(MultipleLocator(250))
    reads.set_ylabel("Tuples read (k)", fontsize=p.SIZE["axis"])
    for i, value in enumerate(ratios.values()):
        time.bar(i, value, 0.34, zorder=3, **p.fill("SPECIAL"))
        labels.append(p.bar_label(time, i, value, p.ratio(value)))
    time.axhline(1, **p.AT_ONE)
    style = {"fontsize": p.SIZE["tick"], "color": "#555555", "ha": "left"}
    p.bar_label(time, -0.52, 1, "IDX1", gap=1.5, **style)
    time.set_xticks(range(len(ratios)), ratios)
    time.set_xlim(-0.55, len(ratios) - 0.45)
    time.yaxis.set_major_locator(MultipleLocator(2))
    time.yaxis.set_major_formatter(FuncFormatter(lambda value, _: f"{value:.2f}"))
    time.set_ylabel("Online time", fontsize=p.SIZE["axis"])
    for ax, letter in ((reads, "(a)"), (time, "(b)")):
        p.inner_text(ax, 0.015, 0.98, letter)
        p.clean_axes(ax)
    handles = [
        Patch(label="SPECIAL index", **p.fill("SPECIAL")),
        Patch(label="IDX1 (ours)", **p.fill("IDX1")),
        Line2D([], [], label="true tuples", **dashes),
    ]
    p.legend(fig, handles)
    p.fit_tops(labels)
    fig.align_ylabels([reads, time])
    return fig


def main() -> None:
    options = p.parser(__doc__.splitlines()[0], *RECORDS)
    args, ratios = p.read_arguments(options), {}
    try:
        rows = load_results(args.results, args.paper)
        months, times = tuples_read(rows), online_times(rows)
    except (OSError, ValueError) as error:
        options.error(str(error))
    print("(a) tuples read, means over the seeds")
    print("            SPECIAL index        IDX1   ratio  matching")
    for month, (special, idx1, true) in months.items():
        print(f"{month:13} {special:11,.1f} {idx1:11,.1f} {special / idx1:7.4f} {true:9,}")
    print("(b) online time in ms, means over the seeds")
    print("              SPECIAL index          IDX1   ratio  seed by seed")
    for name, (special, idx1) in times.items():
        seeds = [special[seed] / idx1[seed] for seed in special]
        means = fmean(special.values()), fmean(idx1.values())
        ratios[name] = means[0] / means[1]
        numbers = f"{means[0]:13,.1f} {means[1]:13,.1f} {ratios[name]:7.4f}"
        print(f"{name:13} {numbers}  {min(seeds):.2f} to {max(seeds):.2f} ({len(seeds)} seeds)")
    if not months or not ratios:
        missing = "times" if months else "tuple counts of the one-month ranges"
        options.error(f"no figure: the results lack {missing} for {SPECIAL} and {IDX1}")
    p.save(draw(months, ratios), args.out, "e3_special_vs_idx1")


if __name__ == "__main__":
    main()
