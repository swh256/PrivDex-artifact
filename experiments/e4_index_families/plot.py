#!/usr/bin/env python3
"""Index families on three TPC-H queries: tuples read on M1 and Q6, online time on Q12."""

from __future__ import annotations

import math
import sys
from collections import defaultdict
from pathlib import Path
from statistics import fmean

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import Patch, Polygon  # noqa: E402
from matplotlib.transforms import Bbox, blended_transform_factory  # noqa: E402
from privdex_exp import load_results, query_times  # noqa: E402
from privdex_exp import plotting as p  # noqa: E402

ARMS = ("ORQ", "IDX1", "IDX2", "IDX3")
PANELS = {"M1": "(a) M1", "Q6": "(b) Q6", "Q12_MAIL": "(c) Q12"}
LINEITEM = 6_001_215  # rows of lineitem; a plan without an index scan reads all of them


def seed_values(rows: list) -> dict[str, dict[str, list[float]]]:
    """Query -> arm -> one value per seed: rows read, or for Q12 the median time in seconds."""
    values: dict = defaultdict(lambda: defaultdict(dict))
    for r in rows:
        if r.query in ("M1", "Q6"):
            values[r.query][r.arm][r.seed] = LINEITEM if r.rows_read is None else r.rows_read
    times = query_times([r for r in rows if r.query == "Q12_MAIL"], "median")
    for (_workload, query, arm, seed), ms in times.items():
        values[query][arm][seed] = ms / 1000
    return {q: {arm: list(v.values()) for arm, v in arms.items()} for q, arms in values.items()}


def print_numbers(values: dict[str, dict[str, list[float]]]) -> None:
    """The bars and their labels, and the range over the seeds."""
    for query, title in PANELS.items():
        arms = values.get(query, {})
        for arm in [arm for arm in ARMS if arm in arms]:
            mean, least = fmean(arms[arm]), min(map(fmean, arms.values()))
            form = ",.2f" if query == "Q12_MAIL" else ",.0f"
            low, high = (f"{end(arms[arm]):{form}}" for end in (min, max))
            unit = "seconds" if query == "Q12_MAIL" else "tuples read"
            print(
                f"{title} {arm:5}{mean:>12{form}} {unit}, {p.ratio(mean / least):>5} the lowest bar"
                f" (seeds: {len(arms[arm])}, {low} to {high})"
            )


def draw(panels: dict[str, dict[str, float]]) -> plt.Figure:
    """panels: title -> arm -> height of the bar."""
    width, height, left = 3.33, 2.30, 0.54  # inches, as all sizes here
    span = width - left - 0.02
    half = (span - 0.06) / 2
    fig = plt.figure(figsize=(width, height))

    def axes(x: float, w: float, bottom: float, h: float, **share) -> plt.Axes:
        return fig.add_axes((x / width, bottom / height, w / width, h / height), **share)

    a = axes(left, half, 1.20, 0.92)
    b = axes(left + half + 0.06, half, 1.20, 0.92, sharey=a)
    c = axes(left, span, 0.21, 0.72)
    for ax in (a, c):
        p.decade_axis(ax)
    placed, titles = [], {}
    for ax, (title, bars) in zip((a, b, c), panels.items(), strict=True):
        least = min(bars.values())
        for i, (arm, value) in enumerate(bars.items()):
            bar = ax.bar(i, value, 0.64, zorder=2, **p.fill(arm))[0]
            label = p.bar_label(ax, i, value, p.ratio(value / least), gap=1.5, bbox=p.WIDE_MASK)
            placed.append((ax, bar, label, value, value == least))
        ax.set_xticks(range(len(bars)), list(bars))
        ax.set_xlim(-0.5, len(bars) - 0.5)
        titles[ax] = p.inner_text(ax, 0.015, 0.98, title, bbox=p.WIDE_MASK)
        p.clean_axes(ax)
    b.tick_params(labelleft=False)
    a.set_ylabel("Tuples read", fontsize=p.SIZE["axis"], color=p.INK)
    c.set_ylabel("Online time (s)", fontsize=p.SIZE["axis"], color=p.INK)
    place = {"loc": "upper center", "bbox_to_anchor": ((left + span / 2) / width, 1.0)}
    handles = [Patch(label=arm, **p.fill(arm)) for arm in ARMS]
    p.legend(fig, handles, borderaxespad=0, labelcolor=p.INK, **place)

    # Log axes: from a third of the lowest bar to where every label ends 2 pt below the title.
    for row in ((a, b), (c,)):
        mine = [entry for entry in placed if entry[0] in row]
        low = min(value for *_, value, _ in mine) / 3
        row[0].set_ylim(low, max(value for *_, value, _ in mine))
        fig.canvas.draw()
        tops = []
        for ax, _bar, label, value, _ in mine:
            above = label.get_bbox_patch().get_window_extent().y1
            above -= ax.transData.transform((0, value))[1]
            title_foot = titles[ax].get_bbox_patch().get_window_extent().y0
            room = title_foot - 2 * fig.dpi / 72 - above - ax.bbox.y0
            tops.append(math.log10(value / low) * ax.bbox.height / room)
        row[0].set_ylim(low, low * 10 ** max(tops))

    # Both y labels at the x of the farther one.
    fig.canvas.draw()
    x = min(ax.yaxis.label.get_position()[0] for ax in (a, c)) / fig.bbox.width
    for ax in (a, c):
        ax.yaxis.set_label_coords(x, 0.5, blended_transform_factory(fig.transFigure, ax.transAxes))
    fig.canvas.draw()
    for ax, bar, label, _value, lowest in placed:
        if lowest:
            dashed_box(ax, bar, label)
    return fig


def dashed_box(ax: plt.Axes, bar: plt.Rectangle, label: plt.Annotation) -> None:
    """Three dashed sides around a bar and its label.

    The dashes are matplotlib's, stretched by at most a quarter so that the path up, across and
    down starts and ends on a whole dash and has a dash at each corner.
    """
    fig, line = ax.figure, 0.8
    pad = (1.0 + line / 2) * fig.dpi / 72
    ink = Bbox.union(
        [Bbox.intersection(bar.get_window_extent(), ax.bbox), label.get_window_extent()]
    )
    points = [(ink.x0 - pad, ink.y0), (ink.x1 + pad, ink.y1 + pad)]
    (x0, _), (x1, y1) = ax.transAxes.inverted().transform(points)
    height, width = (ink.y1 + pad - ax.bbox.y0) * 72 / fig.dpi, (ink.width + 2 * pad) * 72 / fig.dpi

    dash, gap = 3.7 * line, 1.6 * line
    share, length, fits = dash / (dash + gap), 2 * height + width, []
    for number in range(1, int(length * 1.25 / (dash + gap)) + 2):
        period = length / (number - 1 + share)
        stretch = max(period / (dash + gap), (dash + gap) / period)
        if stretch <= 1.25 and 0.5 <= height % period <= share * period - 0.5:
            fits.append((stretch, period))
    period = min(fits, default=(1, dash + gap))[1]
    dashes = (share * period / line, (1 - share) * period / line)
    look = {"fill": False, "snap": False, "linewidth": line, "edgecolor": "black"}
    corners = [(x0, 0), (x0, y1), (x1, y1), (x1, 0)]
    box = Polygon(corners, closed=False, transform=ax.transAxes, linestyle=(0, dashes), **look)
    fig.add_artist(box)


def main() -> None:
    """Command line."""
    options = p.parser(__doc__, "e4_index_families.csv.gz")
    args = p.read_arguments(options)
    try:
        values = seed_values(load_results(args.results, args.paper))
    except (OSError, ValueError) as error:
        options.error(str(error))
    print_numbers(values)
    missing = [f"{q} {arm}" for q in PANELS for arm in ARMS if arm not in values.get(q, {})]
    if missing:
        options.error(f"no figure: these bars have no results yet: {', '.join(missing)}")
    bars = {title: {arm: fmean(values[q][arm]) for arm in ARMS} for q, title in PANELS.items()}
    p.save(draw(bars), args.out, "e4_index_families")


if __name__ == "__main__":
    main()
