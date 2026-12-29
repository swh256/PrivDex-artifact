"""The offline cost: sizes from a manifest, one process measured, the table, the shipped records."""

from __future__ import annotations

import csv
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import measure  # noqa: E402
import table  # noqa: E402


def write_records(path: Path, lines: list[dict]) -> Path:
    default = dict.fromkeys(measure.COLUMNS, 1)
    with path.open("w", newline="") as file:
        writer = csv.DictWriter(file, measure.COLUMNS)
        writer.writeheader()
        writer.writerows(default | line for line in lines)
    return path


def test_index_storage_of_each_index_family() -> None:
    one_column = {"descriptor": {"tree_lower": [0] * 16, "tree_upper": [0] * 16}}
    grid = {"descriptor": {"tree_file": "trees/x.trees", "tree_len": 2048}}
    assert measure.index_storage_bytes({"auxiliary": [one_column, grid]}) == 4 * (32 + 4096)
    assert measure.index_storage_bytes({"auxiliary": []}) == 0


def test_peak_memory_belongs_to_the_one_process(tmp_path: Path) -> None:
    small = [sys.executable, "-c", "pass"]
    large = [sys.executable, "-c", "x = b'1' * (800 << 20)"]
    peaks = [measure.run_alone(c, tmp_path / "log")[2] for c in (small, large, small)]
    # A new process starts with the memory of the one that starts it. Here that is pytest, which
    # needs a few hundred MiB when it has loaded the other tests.
    assert 800 <= peaks[1] < 900
    assert peaks[2] < 700


def test_a_failed_step_stops_the_run(tmp_path: Path) -> None:
    command = [sys.executable, "-c", "raise SystemExit('no such table')"]
    with pytest.raises(SystemExit, match="no such table"):
        measure.run_alone(command, tmp_path / "log")


def test_the_table_takes_means_and_the_largest_peak(tmp_path: Path) -> None:
    lines = [
        {"workload": "census", "seed": 1, "advisor_s": 10, "advisor_peak_mib": 2048},
        {"workload": "census", "seed": 2, "advisor_s": 20, "build_peak_mib": 4096},
    ]
    (cost,) = table.read_costs(write_records(tmp_path / "x.csv", lines))
    assert (cost.advisor_s, cost.advisor_range, cost.peak_gb) == (15, (10, 20), 4.294967296)
    assert r"Census & 15 & 4.3 & 1.0 & 0 & 22{,}726 \\" in table.latex([cost])


def test_the_shipped_records_give_the_table_of_the_paper() -> None:
    assert [table.cells(cost) for cost in table.read_costs(table.RECORDS / "offline_cost.csv")] == [
        ["TPC-H", "48", "2.5", "5.3", "82", "1,740"],
        ["Forest", "154", "0.4", "0.3", "8", "18,281"],
        ["Census", "15", "0.4", "1.0", "66", "22,726"],
    ]


def test_a_repeated_seed_is_refused(tmp_path: Path) -> None:
    records = write_records(tmp_path / "x.csv", [{"workload": "census", "seed": 1}] * 2)
    with pytest.raises(ValueError, match="twice"):
        table.read_costs(records)


def test_shipped_records_are_complete() -> None:
    with (table.RECORDS / "offline_cost.csv").open(newline="") as file:
        rows = list(csv.DictReader(file))
    assert tuple(rows[0]) == measure.COLUMNS
    found = sorted((row["workload"], int(row["seed"])) for row in rows)
    assert found == sorted((w, seed) for w in measure.WORKLOADS for seed in range(1, 6))
    for workload in measure.WORKLOADS:
        # The candidates come from the schema and the queries, not from the seed.
        assert len({row["candidates"] for row in rows if row["workload"] == workload}) == 1
