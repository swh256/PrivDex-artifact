"""The plot style: number formats, label placement, reproducible files, command line."""

from __future__ import annotations

import gzip
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

import pytest

pytest.importorskip("matplotlib")
from matplotlib import pyplot as plt  # noqa: E402
from privdex_exp import plotting  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def two_bars() -> tuple[plt.Figure, list]:
    """Bars of 40 and 2,000 with their labels, on a small canvas."""
    figure, ax = plt.subplots(figsize=(3.4, 1.5), layout="constrained")
    labels = []
    for x, (name, height) in enumerate({"PrivDex": 40, "ORQ": 2000}.items()):
        ax.bar(x, height, **plotting.fill(name))
        labels.append(plotting.bar_label(ax, x, height, plotting.ratio(height / 40)))
    plotting.clean_axes(ax)
    return figure, labels


@pytest.mark.parametrize(
    ("value", "text"),
    [
        (1, "1x"),
        (1.0004, "1.00x"),
        (0.504, "0.50x"),
        (9.994, "9.99x"),
        (9.996, "10.0x"),
        (63.86, "63.9x"),
        (99.96, "100x"),
        (1234.5, "1,234x"),
    ],
)
def test_ratio(value: float, text: str) -> None:
    assert plotting.ratio(value) == text


def test_short_number() -> None:
    values = (0.5, 100, 1000, 10000, 2500000)
    assert [plotting.short_number(v) for v in values] == ["0.5", "100", "1k", "10k", "2.5M"]


def test_fill_takes_names_and_colors() -> None:
    assert plotting.fill("ORQ")["hatch"] == "//"
    assert plotting.fill("#123456")["facecolor"] == "#123456"
    assert plotting.fill("#123456")["hatch"] is None


def test_fit_tops_ends_the_axis_three_points_above_the_highest_label() -> None:
    figure, labels = two_bars()
    plotting.fit_tops(labels)
    figure.canvas.draw()
    ax = figure.axes[0]
    tops = [label.get_bbox_patch().get_window_extent().y1 for label in labels]
    assert ax.get_ylim()[0] == 0
    assert (ax.bbox.y1 - max(tops)) * 72 / figure.dpi == pytest.approx(3, abs=0.2)
    plt.close(figure)


def test_equal_figures_give_equal_files(tmp_path: Path) -> None:
    for name in ("first", "second"):
        figure, _ = two_bars()
        plotting.save(figure, tmp_path / name, "figure")
        assert not plt.fignum_exists(figure.number)
    for suffix in ("png", "pdf"):
        files = [tmp_path / name / f"figure.{suffix}" for name in ("first", "second")]
        assert files[0].read_bytes() == files[1].read_bytes()
    assert b"CreationDate" not in files[0].read_bytes()


def test_command_line(monkeypatch) -> None:
    parser = plotting.parser("Draws a figure.", "e1.csv.gz", "e2.csv")
    records = [ROOT / "results" / "paper" / name for name in ("e1.csv.gz", "e2.csv")]

    def arguments(*command: str) -> tuple:
        monkeypatch.setattr(sys, "argv", ["plot.py", *command])
        args = plotting.read_arguments(parser)
        assert args.paper == records
        return args.results, args.out

    own = [Path("a.csv"), Path("b.csv")]
    assert arguments() == (records, Path("out/figures"))
    assert arguments("--results", "a.csv", "b.csv") == (own, Path("out/my_figures"))
    assert arguments("--results", "a.csv", "b.csv", "--out", "x") == (own, Path("x"))


def test_e2_refuses_an_incomplete_full_run(tmp_path: Path) -> None:
    """The full run of E2 gives one file per call. A sum without one of them would be wrong."""
    files = []
    for name in ("rule", "advisor"):
        packed = ROOT / "results" / "paper" / f"e2_ablation_{name}.csv.gz"
        header, *lines = gzip.decompress(packed.read_bytes()).decode().splitlines()
        calls = defaultdict(list)
        for line in lines:
            _, query, _, seed, *_ = line.split(",")
            calls[f"{name}_s{seed}_{query}.csv"].append(line)
        for file, own in calls.items():
            files.append(tmp_path / file)
            files[-1].write_text("\n".join([header, *own, ""]))
    assert len(files) == 50

    def plot(paths: list[Path]) -> subprocess.CompletedProcess:
        script = ROOT / "experiments" / "e2_ablation" / "plot.py"
        command = [sys.executable, script, "--out", tmp_path / "figures", "--results", *paths]
        return subprocess.run(command, capture_output=True, text=True)

    for missing, message in (
        ("rule_s3_Q10.csv", "IDX1+rule, PrivDex, SPECIAL+rule: no run of Q10 seed 3"),
        ("advisor_s1_Q12.csv", "PrivDex, SPECIAL+advisor: no run of Q12 seed 1"),
    ):
        done = plot([path for path in files if path.name != missing])
        assert done.returncode == 2 and f"error: {message}" in done.stderr
    assert not (tmp_path / "figures").exists()
    done = plot(files)
    assert done.returncode == 0 and done.stderr == ""
    assert all(ratio in done.stdout for ratio in ("1.6828", "1.6452", "1.3905"))
