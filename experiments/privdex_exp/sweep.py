"""The two-panel figure of E9: one setting of a fixed index varies.

Panel (a) shows the online time over that of the default setting with the same seed, averaged over
the seeds. Panel (b) shows the over-read: the rows of lineitem that the index scans read minus the
rows that satisfy the query's predicates on the index's columns. A hollow marker is a plain join.
"""

from __future__ import annotations

import csv
import json
import re
import statistics
from collections.abc import Iterable, Mapping
from dataclasses import dataclass
from pathlib import Path

import matplotlib.pyplot as plt
from matplotlib.figure import Figure
from matplotlib.lines import Line2D
from matplotlib.ticker import FuncFormatter, MultipleLocator

from . import plotting
from .plans import PLAN_MARK, executed_plans
from .results import load_results, query_times

MATCHING_ROWS = Path(__file__).resolve().parents[2] / "workloads" / "matching_rows.json"
LINEITEM_ROWS = plotting.RECORDS / "e9_lineitem_rows.csv"
LINEITEM_SCAN = re.compile(r"\] IndexGather .* base=lineitem .* rows=(\d+)")


@dataclass(frozen=True)
class Index:
    """What the sweeps do with one index family."""

    query: str
    join: bool
    matching: str  # entry of matching_rows.json for the predicates on the index's columns
    legend: str
    marker: str
    line: str


INDEXES = {
    "IDX1": Index("Q6", False, "Q6_shipdate", "IDX1 (Q6)", "o", "-"),
    "IDX2": Index("Q6", False, "Q6", "IDX2 (Q6)", "s", "--"),
    "IDX3": Index("Q12_MAIL", True, "Q12_MAIL", "IDX3 (Q12)", "^", "-."),
}


@dataclass(frozen=True)
class Point:
    """One setting of one index; the numbers are means over the seeds."""

    x: float
    arm: str
    seeds: int
    seconds: float
    ratio: float  # online time over that of the default setting
    over_read: float
    plain_join: bool  # the planner rejected the bucket join


def lineitem_rows(results: Iterable[Path]) -> dict[str, int]:
    """Plan hash -> rows of lineitem that the plan's index scans read, for the plans of Q12_MAIL.

    `rows_read` in the results adds up all tables, and a bucket join reads orders through an index
    too. The share of lineitem comes from the plans that the services print: they are in logs/ next
    to a run's results.csv, and LINEITEM_ROWS has those behind the paper's records.
    """
    with LINEITEM_ROWS.open(newline="") as lines:
        rows = {r["plan_hash"]: int(r["lineitem_rows"]) for r in csv.DictReader(lines)}
    for path in results:
        for log in sorted((path.parent / "logs").glob("service_*.log")):
            text = log.read_text(errors="replace")
            for digest, plan in zip(executed_plans(text), text.split(PLAN_MARK)[1:], strict=True):
                rows[digest] = sum(map(int, LINEITEM_SCAN.findall(plan)))
    return rows


def read_points(
    results: list[Path], paper: list[Path], arms: Mapping[str, Mapping[float, str]], default: float
) -> dict[str, list[Point]]:
    """The points of each index that the results contain. `arms`: index -> {x: name of the arm}.

    Raises ValueError when they do not suffice for a figure.
    """
    rows = load_results(results, paper)
    times = {key[1:]: ms / 1000 for key, ms in query_times(rows, "median").items()}
    plans = {(row.query, row.arm, row.seed): row for row in rows}
    of_lineitem = lineitem_rows(results)
    matching = json.loads(MATCHING_ROWS.read_text())

    points: dict[str, list[Point]] = {}
    for name, index in INDEXES.items():
        for x, arm in arms[name].items():
            cells = []  # one per seed: seconds, ratio, over-read, whether it is a plain join
            for key in sorted(key for key in times if key[:2] == (index.query, arm)):
                plan, seed = plans[key], key[2]
                reference = times.get((index.query, arms[name][default], seed))
                if reference is None:
                    raise ValueError(f"{arm}, seed {seed}: needs a run of {arms[name][default]}")
                read = of_lineitem.get(plan.plan_hash) if index.join else plan.rows_read
                if read is None:
                    raise ValueError(f"{arm}, seed {seed}: unknown plan; keep results.csv in OUT")
                over_read = read - matching[index.matching]["rows"]
                # A plain join reads orders in full, a bucket join through an index.
                plain_join = index.join and plan.rows_read == read
                cells.append((times[key], times[key] / reference, over_read, plain_join))
            if cells:
                *numbers, plain = zip(*cells, strict=True)
                means = map(statistics.fmean, numbers)
                points.setdefault(name, []).append(Point(x, arm, len(cells), *means, all(plain)))
    if not points:
        raise ValueError("the results have none of the arms of this figure")
    return points


def print_points(points: Mapping[str, list[Point]]) -> None:
    """The numbers behind the figure."""
    print(f"{'arm':14}{'seeds':>5}{'time (s)':>10}{'/ default':>10}{'over-read':>11}")
    for point in (point for series in points.values() for point in series):
        numbers = f"{point.seconds:10.2f}{point.ratio:9.2f}x{point.over_read:11,.0f}"
        note = "  plain join" if point.plain_join else ""
        print(f"{point.arm:14}{point.seeds:5}{numbers}{note}")


def main(
    title: str,
    name: str,
    arms: Mapping[str, Mapping[float, str]],
    default: float,
    ticks: Mapping[float, str],
    xlabel: str,
) -> None:
    """The plot script of one sweep; `name` is the name of its records and of its figure."""
    options = plotting.parser(title, f"{name}.csv.gz")
    args = plotting.read_arguments(options)
    try:
        points = read_points(args.results, args.paper, arms, default)
    except (OSError, ValueError) as error:
        options.error(str(error))
    print_points(points)
    plotting.save(draw(points, ticks, xlabel), args.out, name)


def draw(points: Mapping[str, list[Point]], ticks: Mapping[float, str], xlabel: str) -> Figure:
    """The figure; `ticks` maps the x positions to their labels."""
    shape = {"height_ratios": [1, 1], "hspace": 0.12}
    size = (241 / 72, 2.0)  # width: one column of the paper
    fig, (time, reads) = plt.subplots(2, 1, figsize=size, sharex=True, gridspec_kw=shape)
    fig.subplots_adjust(top=0.88)
    handles = []
    for name, series in points.items():
        color, index = plotting.COLOR[name], INDEXES[name]
        line = {"color": color, "ls": index.line, "lw": 1.4}
        marker = {"marker": index.marker, "ms": 4.6}
        for ax, values in (
            (time, [point.ratio for point in series]),
            (reads, [point.over_read for point in series]),
        ):
            ax.plot([point.x for point in series], values, zorder=3, **line)
            for point, value in zip(series, values, strict=True):
                face = "white" if point.plain_join else color
                ax.plot(point.x, value, mew=1.1, mfc=face, mec=color, zorder=4, **marker)
        handles.append(Line2D([], [], label=index.legend, **line, **marker))
    every = [point for series in points.values() for point in series]
    ratios = [point.ratio for point in every]
    bottom = min(0.6, 0.9 * min(ratios))
    time.set_ylim(bottom, bottom + (max(ratios) - bottom) / 0.74)  # room for the panel letter
    time.axhline(1, **{**plotting.AT_ONE, "ls": "--"})
    time.yaxis.set_major_locator(MultipleLocator(0.5))
    time.yaxis.set_major_formatter(FuncFormatter(lambda value, _: f"{value:g}"))
    plotting.decade_axis(reads)
    over_reads = [point.over_read for point in every]
    reads.set_ylim(min(over_reads) / 1.8, max(over_reads) * 6)
    reads.set_xticks(list(ticks), ticks.values())
    text = {"fontsize": plotting.SIZE["axis"], "color": plotting.INK}
    time.set_ylabel("Online time\n(default = 1)", **text)
    reads.set_ylabel("Over-read\ntuples", **text)
    reads.set_xlabel(xlabel, **text)
    for ax, letter in ((time, "(a)"), (reads, "(b)")):
        plotting.clean_axes(ax, color="#DDDDDD", lw=0.6, alpha=1)
        ax.tick_params(colors=plotting.INK, length=2.5, width=0.6)
        plotting.inner_text(ax, 0.02, 0.96, letter, bbox=plotting.WIDE_MASK)
    place = {"loc": "upper center", "bbox_to_anchor": (0.5, 1.0), "borderpad": 0.4}
    space = {"handlelength": 1.9, "handletextpad": 0.5, "columnspacing": 0.9}
    plotting.legend(fig, handles, labelcolor=plotting.INK, **place, **space)
    return fig
