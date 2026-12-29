"""The figure of E9: ratios per seed, over-read, plain joins, incomplete results."""

from __future__ import annotations

import csv
from pathlib import Path

import pytest

pytest.importorskip("matplotlib")
from privdex_exp import COLUMNS, sweep  # noqa: E402
from privdex_exp.plans import PLAN_MARK, executed_plans  # noqa: E402

ARMS = {index: {1: f"{index}_low", 2: f"{index}_default"} for index in sweep.INDEXES}
SCAN = "  [{}] IndexGather -> c_0  aux=idx base={} windows=1 rows={} cols=[a->c_0]\n"


def service_log(orders: int | None, lineitem: list[int]) -> str:
    """A service log with one plan; `orders` is None when the plan reads that table in full."""
    scans = [("lineitem", rows) for rows in lineitem]
    scans += [("orders", orders)] if orders else []
    steps = "".join(SCAN.format(i, *scan) for i, scan in enumerate(scans))
    return f"[gateway] ready\n{PLAN_MARK}\nLoweredPlan\n{steps}[gateway] done\n"


def write_run(out: Path, cells: list[tuple]) -> list[Path]:
    """results.csv and service logs. A cell is (query, arm, seed, times, rows of orders, of
    lineitem); three times stand for three runs."""
    (out / "logs").mkdir(parents=True)
    with (out / "results.csv").open("w", newline="") as lines:
        writer = csv.writer(lines)
        writer.writerow(COLUMNS)
        for query, arm, seed, times, orders, lineitem in cells:
            log = service_log(orders, lineitem)
            (out / "logs" / f"service_{arm}_s{seed}_{query}.log").write_text(log)
            rows, digest = sum(lineitem) + (orders or 0), executed_plans(log)[0]
            for run, ms in enumerate(times, start=1):
                writer.writerow(["micro", query, arm, seed, run, ms, rows, digest, True, "ok"])
    return [out / "results.csv"]


def test_points(tmp_path: Path) -> None:
    results = write_run(
        tmp_path,
        [
            ("Q6", "IDX1_low", 1, (2000, 9000, 1000), None, [909_555]),
            ("Q6", "IDX1_default", 1, (1000,), None, [909_465]),
            ("Q6", "IDX1_low", 2, (3000,), None, [909_755]),
            ("Q6", "IDX1_default", 2, (3000,), None, [909_465]),
            ("Q12_MAIL", "IDX3_low", 1, (6000,), None, [16_526]),
            ("Q12_MAIL", "IDX3_default", 1, (3000,), 1_600_000, [15_000, 1_526]),
        ],
    )
    points = sweep.read_points(results, results, ARMS, default=2)
    assert list(points) == ["IDX1", "IDX3"]
    # Median over the runs, ratio to the same seed's default, then the mean over the seeds.
    assert points["IDX1"][0] == sweep.Point(1, "IDX1_low", 2, 2.5, 1.5, 200, False)
    assert [point.plain_join for point in points["IDX3"]] == [True, False]
    # The rows of orders do not count.
    assert [point.over_read for point in points["IDX3"]] == [1000, 1000]
    figure = sweep.draw(points, {1: "low", 2: "default"}, "setting")
    markers = [line for line in figure.axes[1].lines if line.get_marker() == "^"]
    assert [line.get_markerfacecolor() == "white" for line in markers] == [True, False]


def test_results_that_cannot_be_drawn(tmp_path: Path) -> None:
    no_default = write_run(tmp_path / "a", [("Q6", "IDX2_low", 1, (1,), None, [200_000])])
    with pytest.raises(ValueError, match="needs a run of IDX2_default"):
        sweep.read_points(no_default, no_default, ARMS, default=2)
    other = write_run(tmp_path / "b", [("Q6", "ORQ", 1, (1,), None, [200_000])])
    with pytest.raises(ValueError, match="none of the arms"):
        sweep.read_points(other, other, ARMS, default=2)
    cell = ("Q12_MAIL", "IDX3_default", 1, (1,), 1_600_000, [16_000])
    without_logs = write_run(tmp_path / "c", [cell])
    next((tmp_path / "c" / "logs").iterdir()).unlink()
    with pytest.raises(ValueError, match="unknown plan"):
        sweep.read_points(without_logs, without_logs, ARMS, default=2)
