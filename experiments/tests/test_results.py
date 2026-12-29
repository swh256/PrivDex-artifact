"""Reading and combining results files."""

from __future__ import annotations

import gzip
from pathlib import Path

import pytest
from privdex_exp.results import (
    COLUMNS,
    ResultWriter,
    Row,
    load_measurements,
    load_results,
    missing_records,
    query_times,
    workload_times,
)


def row(query: str, arm: str, seed: int, run: int, ms: float | None, **changes: object) -> Row:
    values = {"rows_read": 3, "plan_hash": "00ff", "answer_ok": True, "status": "ok", **changes}
    return Row("toy", query, arm, seed, run, ms, **values)


ROWS = [
    row("q1", "A", 1, 1, 1012428.0),
    row("q1", "A", 1, 2, 10.0, answer_ok=None),
    row("q1", "A", 1, 3, 20.0),
    row("q2", "A", 1, 1, 5.5, rows_read=None),
]


def write(out: Path, rows: list[Row]) -> Path:
    out.mkdir()
    writer = ResultWriter(out)
    writer.add(rows)
    return writer.finish(len(rows))


def test_round_trip_also_compressed(tmp_path: Path) -> None:
    path = write(tmp_path / "a", ROWS)
    assert path.read_text().splitlines()[0] == ",".join(COLUMNS)
    assert not (tmp_path / "a" / "results.partial.csv").exists()
    packed = tmp_path / "packed.csv.gz"
    packed.write_bytes(gzip.compress(path.read_bytes()))
    assert load_results([path]) == load_results([str(packed)]) == ROWS


def test_missing_rows_do_not_become_results(tmp_path: Path) -> None:
    writer = ResultWriter(tmp_path)
    writer.add(ROWS[:1])
    with pytest.raises(ValueError, match="1 rows, expected 2"):
        writer.finish(2)
    assert not (tmp_path / "results.csv").exists()


def test_mean_median_and_totals() -> None:
    assert query_times(ROWS, "median")["toy", "q1", "A", 1] == 20.0
    assert query_times(ROWS[1:3])["toy", "q1", "A", 1] == 15.0
    assert workload_times(ROWS, "median") == {("toy", "A"): {1: 25.5}}


def test_totals_need_equal_queries() -> None:
    with pytest.raises(ValueError, match="different queries"):
        workload_times([*ROWS, row("q1", "B", 1, 1, 1.0)])
    with pytest.raises(ValueError, match="different queries"):
        workload_times(
            [row("q1", arm, seed, 1, 1.0) for arm, seed in (("A", 1), ("A", 2), ("B", 1))]
        )


def test_predicted_plans_have_no_times() -> None:
    with pytest.raises(ValueError, match="plan-only"):
        query_times([*ROWS, row("q3", "A", 1, 0, None, answer_ok=None, status="planned")])


def test_a_partial_run_is_reported(tmp_path: Path, capsys) -> None:
    paper = write(
        tmp_path / "paper", [row(q, a, s, 1, 1.0) for q in "xyz" for a in "AB" for s in (1, 2)]
    )
    mine = write(tmp_path / "mine", [row(q, a, 1, 1, 1.0) for q in "xy" for a in "AB"])
    assert len(load_results([mine], paper=[paper])) == 4
    gap = "toy: 4 of 12 records, 2 of 3 queries, 2 of 2 arms, 1 of 2 seeds"
    assert gap in capsys.readouterr().err
    load_results([paper], paper=[paper])
    load_results([paper, write(tmp_path / "more", [row("w", "A", 1, 1, 1.0)])], paper=[paper])
    assert capsys.readouterr().err == ""
    assert missing_records([], load_results([mine])) == [
        "toy: 0 of 4 records, 0 of 2 queries, 0 of 2 arms, 0 of 1 seeds"
    ]


def test_a_count_does_not_cover_a_timed_record(tmp_path: Path, capsys) -> None:
    paper = write(tmp_path / "paper", [row(q, "A", s, 1, 1.0) for q in "xy" for s in (1, 2)])
    planned = [
        row(q, "A", s, 0, None, answer_ok=None, status="planned") for q in "xy" for s in (1, 2)
    ]
    counts = write(tmp_path / "counts", planned)
    timed = write(tmp_path / "timed", [row("x", "A", 1, 1, 1.0)])
    load_results([counts, timed], paper=[paper])
    assert "toy: 1 of 4 records, 1 of 2 queries" in capsys.readouterr().err
    load_results([counts], paper=[counts])
    assert capsys.readouterr().err == ""


def test_measurements_with_their_own_reference_runs(tmp_path: Path, capsys) -> None:
    """Files with the same arms belong together; the reference arm A occurs in both measurements."""
    files = [
        write(
            tmp_path / f"{arm}{seed}", [row(q, a, seed, 1, 1.0) for q in "xy" for a in ("A", arm)]
        )
        for arm in "BC"
        for seed in (1, 2)
    ]
    measurements = load_measurements(files, paper=files)
    assert [{(r.arm, r.seed) for r in rows} for rows in measurements] == [
        {(a, seed) for a in ("A", arm) for seed in (1, 2)} for arm in "BC"
    ]
    assert capsys.readouterr().err == ""
    with pytest.raises(ValueError, match="A, C: no run of x seed 2, y seed 2, which other files"):
        load_measurements(files[:3])
    with pytest.raises(ValueError, match="occurs twice"):
        load_measurements([*files, files[0]])
    load_measurements([files[0]], paper=files)
    assert "toy: 4 of 12 records, 2 of 2 queries, 2 of 3 arms" in capsys.readouterr().err


@pytest.mark.parametrize(
    "rows",
    [
        [],
        [row("q1", "A", 1, 1, 1.0, answer_ok=False)],
        [row("q1", "A", 1, 1, 1.0, status="failed")],
        [ROWS[0], ROWS[0]],
    ],
)
def test_broken_files_are_refused(tmp_path: Path, rows: list[Row]) -> None:
    writer = ResultWriter(tmp_path)
    writer.add(rows)
    with pytest.raises(ValueError):
        load_results([writer.partial])


def test_other_columns_are_refused(tmp_path: Path) -> None:
    (tmp_path / "x.csv").write_text("query,ms\nq1,3\n")
    with pytest.raises(ValueError, match="columns"):
        load_results([tmp_path / "x.csv"])
