"""The look that the paper's figures share. Importing this module sets the process's plot style.

A color and hatch stand for the same system or index family in every figure. Text and line sizes
are in points on a canvas of about the printed width.
"""

from __future__ import annotations

import argparse
from collections.abc import Sequence
from pathlib import Path

import matplotlib
import matplotlib.pyplot as plt
from matplotlib.artist import Artist
from matplotlib.axes import Axes
from matplotlib.figure import Figure
from matplotlib.text import Annotation, Text
from matplotlib.ticker import FuncFormatter, LogLocator, NullLocator

RECORDS = Path(__file__).resolve().parents[2] / "results" / "paper"

INK = "#222222"  # of texts
COLOR = {
    "ORQ": "#B8BFC6",
    "Random": "#858585",
    "SPECIAL": "#E39A7B",
    "PrivDex": "#4A56A0",
    "IDX1": "#6C9BD1",
    "IDX2": "#66B8A8",
    "IDX3": "#9A8FC7",
}
HATCH = {"ORQ": "//", "Random": "xx", "SPECIAL": "\\\\", "IDX2": "\\\\", "IDX3": "xx"}
SIZE = {"tick": 7.4, "label": 7.6, "legend": 7.7, "axis": 8.0, "text": 8.0}
AT_ONE = {"color": "#555555", "lw": 0.8, "ls": (0, (3, 2)), "zorder": 2}  # line at the ratio 1
# White boxes that keep grid lines out of a text; the pad is in points or relative to the font size.
MASK = {"facecolor": "white", "edgecolor": "none", "pad": 0.8}
WIDE_MASK = {"facecolor": "white", "edgecolor": "none", "boxstyle": "square,pad=0.12"}

plt.switch_backend("agg")  # files only, no windows
matplotlib.rcdefaults()  # a personal matplotlibrc must not change the figures
# Font type 42 embeds TrueType fonts, which publishers ask for.
plt.rcParams.update({"font.family": "DejaVu Sans", "pdf.fonttype": 42, "figure.dpi": 220})


def parser(description: str, *records: str) -> argparse.ArgumentParser:
    """Command line of a plot script; `records` are its default inputs below results/paper/."""
    result = argparse.ArgumentParser(description=description)
    result.add_argument(
        "--results",
        type=Path,
        nargs="+",
        metavar="FILE",
        default=[RECORDS / name for name in records],
        help="results.csv or results.csv.gz files of your run (default: the paper's records)",
    )
    result.add_argument(
        "--out",
        type=Path,
        metavar="DIR",
        help="directory for the PDF and PNG files (default: out/figures, with --results "
        "out/my_figures)",
    )
    return result


def read_arguments(options: argparse.ArgumentParser) -> argparse.Namespace:
    """The arguments of a plot script; `paper` has the paper's records.

    Figures of other results go to a directory of their own, so they do not replace the paper's.
    """
    args = options.parse_args()
    args.paper = options.get_default("results")
    if args.out is None:
        args.out = Path("out/figures" if args.results == args.paper else "out/my_figures")
    return args


def fill(name: str) -> dict:
    """Patch style of a system or index family; any other color name gives that color, unhatched."""
    # Hatch lines take the edge color; the edge itself has no width.
    look = {"facecolor": COLOR.get(name, name), "hatch": HATCH.get(name)}
    return {**look, "edgecolor": "white", "linewidth": 0.0}


def ratio(value: float) -> str:
    """Label of a bar: its value over the reference bar's; the reference itself is 1x."""
    digits = 2 if value < 9.995 else 1 if value < 99.95 else 0
    return "1x" if value == 1 else f"{value:,.{digits}f}x"


def short_number(value: float, _position: int | None = None) -> str:
    """Tick label such as 100, 10k or 1M."""
    for unit, suffix in ((1e6, "M"), (1e3, "k")):
        if value >= unit:
            return f"{value / unit:g}{suffix}"
    return f"{value:g}"


def bar_label(ax: Axes, x: float, height: float, text: str, gap: float = 2, **style) -> Annotation:
    """Text `gap` points above a bar that ends at `height`; `style` replaces single settings."""
    look = {"fontsize": SIZE["label"], "color": INK, "bbox": MASK, "zorder": 5}
    place = {"textcoords": "offset points", "ha": "center", "va": "bottom"}
    return ax.annotate(text, (x, height), (0, gap), **{**look, **place, **style})


def inner_text(ax: Axes, x: float, y: float, text: str, **style) -> Text:
    """Panel letter or note whose top is at the fraction (x, y) of the axes."""
    look = {"fontsize": SIZE["text"], "color": INK, "bbox": MASK, "zorder": 5, "va": "top"}
    return ax.text(x, y, text, transform=ax.transAxes, **{**look, **style})


def clean_axes(ax: Axes, size: float = SIZE["tick"], **grid) -> None:
    """Only the left and lower spine, and a horizontal grid behind the data."""
    ax.spines[["top", "right"]].set_visible(False)
    ax.grid(axis="y", **{"lw": 0.5, "ls": "--", "alpha": 0.5, **grid})
    ax.set_axisbelow(True)
    ax.tick_params(labelsize=size)


def decade_axis(ax: Axes) -> None:
    """Logarithmic y axis with a label at every power of ten."""
    ax.set_yscale("log")
    ax.yaxis.set_major_locator(LogLocator(base=10, numticks=20))
    ax.yaxis.set_major_formatter(FuncFormatter(short_number))
    ax.yaxis.set_minor_locator(NullLocator())


def fit_tops(labels: Sequence[Annotation]) -> None:
    """Let each linear y axis start at 0 and end 3 points above its highest bar label.

    A label's height is fixed in points, not in data units, so it is measured on the drawn figure.
    New limits can change the tick labels and with them the layout, hence the repetition.
    """
    figure = labels[0].figure
    for _ in range(3):
        for ax in dict.fromkeys(label.axes for label in labels):
            figure.canvas.draw()
            tops = []
            for label in labels:
                if label.axes is ax:
                    bar_top = ax.transData.transform(label.xy)[1]
                    label_top = label.get_bbox_patch().get_window_extent().y1
                    above = label_top - bar_top + 3 * figure.dpi / 72
                    tops.append(label.xy[1] / (1 - above / ax.bbox.height))
            ax.set_ylim(0, max(tops))


def legend(figure: Figure, handles: Sequence[Artist], **style) -> None:
    """One row without a frame above the axes; `style` replaces single settings."""
    place = {"loc": "outside upper center", "ncol": len(handles), "borderpad": 0.1}
    text = {"frameon": False, "fontsize": SIZE["legend"], "labelspacing": 0.3}
    space = {"handlelength": 1.5, "handletextpad": 0.4, "columnspacing": 1.2}
    figure.legend(handles=handles, **{**place, **text, **space, **style})


def save(figure: Figure, out: Path, name: str, tight: bool = True) -> None:
    """Write NAME.png and NAME.pdf without a creation date: equal records give equal files.

    `tight` cuts the empty border; otherwise the page has the size of the figure.
    """
    border = {"bbox_inches": "tight", "pad_inches": 0.02} if tight else {}
    out.mkdir(parents=True, exist_ok=True)
    for suffix, metadata in (("png", None), ("pdf", {"CreationDate": None})):
        path = out / f"{name}.{suffix}"
        figure.savefig(path, metadata=metadata, **border)
        print(f"wrote {path}")
    plt.close(figure)
