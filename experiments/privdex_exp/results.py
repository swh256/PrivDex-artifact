"""results.csv: written during a run, read by the plot scripts."""

from __future__ import annotations

import csv
import gzip
import io
import statistics
import sys
from collections import defaultdict
from collections.abc import Iterable
from dataclasses import astuple, dataclass, fields
from pathlib import Path


@dataclass(frozen=True)
class Row:
    """One timed run (status `ok`), or one predicted plan (status `planned`, run 0, no time).

    `rows_read` counts the physical rows that the index scans of the plan read. It is None when the
    plan has no index scan, and it leaves out tables that the plan reads in full.
    """

    workload: str
    query: str
    arm: str
    seed: int
    run: int
    online_ms: float | None
    rows_read: int | None
    plan_hash: str
    answer_ok: bool | None
    status: str


COLUMNS = tuple(f.name for f in fields(Row))
AGGREGATES = {"mean": statistics.fmean, "median": statistics.median}
QueryKey = tuple[str, str, str, int]  # workload, query, arm, seed


class ResultWriter:
    """Appends to results.partial.csv; only a complete run turns it into results.csv."""

    def __init__(self, out: Path) -> None:
        self.partial, self.final = out / "results.partial.csv", out / "results.csv"
        self.count = 0
        self._append([COLUMNS])

    def _append(self, lines: Iterable[tuple]) -> None:
        with self.partial.open("a", newline="") as fh:
            csv.writer(fh, lineterminator="\n").writerows(lines)

    def add(self, rows: list[Row]) -> None:
        """Write rows at once, so that an interrupted run leaves what it measured."""
        self._append(map(astuple, rows))
        self.count += len(rows)

    def finish(self, expected: int) -> Path:
        """Check that no row is missing and give the file its final name."""
        if self.count != expected or expected == 0:
            raise ValueError(f"{self.partial}: {self.count} rows, expected {expected}")
        return self.partial.rename(self.final)


def load_results(paths: Iterable[Path | str], paper: Iterable[Path | str] = ()) -> list[Row]:
    """Read results.csv or results.csv.gz files, for example the shards of one experiment.

    Raises ValueError for an empty file, other columns, a failed run or wrong answer, and a run
    that occurs twice, so that no figure is drawn from broken records by accident. A plot script
    names the paper's records of its figure in `paper`: a run that covers only a part of them is
    fine, but it is reported on stderr.
    """
    rows = _read_files(paths)
    if paper != paths:
        _report_gaps(rows, paper)
    return rows


def load_measurements(
    paths: Iterable[Path | str], paper: Iterable[Path | str] = ()
) -> list[list[Row]]:
    """Like load_results, for a figure whose reference arm was timed anew in each measurement.

    Files with the same arms are parts of one measurement, for example one file per seed. Raises
    ValueError unless all measurements have the same queries and seeds.
    """
    parts: dict[frozenset[str], list[Path | str]] = defaultdict(list)
    for path in paths:
        parts[frozenset(row.arm for row in _read_files([path]))].append(path)
    measurements = [_read_files(files) for files in parts.values()]
    covered = [{(row.workload, row.query, row.seed) for row in rows} for rows in measurements]
    for arms, found in zip(parts, covered, strict=True):
        if gap := sorted(set.union(*covered) - found):
            names = ", ".join(sorted(arms))
            lacks = ", ".join(f"{query} seed {seed}" for _, query, seed in gap[:5])
            raise ValueError(f"{names}: no run of {lacks}, which other files have")
    if paper != paths:
        _report_gaps([row for rows in measurements for row in rows], paper)
    return measurements


def _report_gaps(rows: list[Row], paper: Iterable[Path | str]) -> None:
    # File by file, because the records of a reference arm may repeat in several files.
    needed = [row for path in paper for row in _read_files([path])]
    for gap in missing_records(rows, needed):
        print(f"warning: only a part of the paper's records: {gap}", file=sys.stderr)


def _read_files(paths: Iterable[Path | str]) -> list[Row]:
    rows: dict[tuple, Row] = {}
    for path in map(Path, paths):
        data = path.read_bytes()
        text = (gzip.decompress(data) if path.suffix == ".gz" else data).decode()
        reader = csv.DictReader(io.StringIO(text))
        if tuple(reader.fieldnames or ()) != COLUMNS:
            raise ValueError(f"{path}: columns {reader.fieldnames}, expected {list(COLUMNS)}")
        before = len(rows)
        for record in reader:
            values = dict(record)
            values["seed"], values["run"] = int(record["seed"]), int(record["run"])
            values["rows_read"] = int(record["rows_read"]) if record["rows_read"] else None
            values["online_ms"] = float(record["online_ms"]) if record["online_ms"] else None
            values["answer_ok"] = {"": None, "true": True}.get(record["answer_ok"].lower(), False)
            row = Row(**values)
            key = (row.workload, row.query, row.arm, row.seed, row.run)
            if row.status not in ("ok", "planned") or row.answer_ok is False:
                raise ValueError(f"{path}: not a valid measurement: {record}")
            if key in rows:
                raise ValueError(f"{path}: {key} occurs twice")
            rows[key] = row
        if len(rows) == before:
            raise ValueError(f"{path}: no rows")
    return list(rows.values())


def missing_records(rows: list[Row], paper: list[Row]) -> list[str]:
    """What `rows` lacks compared with `paper`: one line for each workload with a gap."""
    needed = {(r.workload, r.query, r.arm, r.seed) for r in paper}
    found = {(r.workload, r.query, r.arm, r.seed) for r in rows}
    # A count without a time does not cover a record that has a time.
    timed = {(r.workload, r.query, r.arm, r.seed) for r in rows if r.online_ms is not None}
    found -= {
        (r.workload, r.query, r.arm, r.seed) for r in paper if r.online_ms is not None
    } - timed
    gaps = []
    for workload in sorted({key[0] for key in needed - found}):
        want = {key for key in needed if key[0] == workload}
        have = want & found
        parts = [
            f"{len({key[i] for key in have})} of {len({key[i] for key in want})} {name}"
            for i, name in enumerate(("queries", "arms", "seeds"), start=1)
        ]
        gaps.append(f"{workload}: {len(have)} of {len(want)} records, {', '.join(parts)}")
    return gaps


def query_times(rows: list[Row], how: str = "mean") -> dict[QueryKey, float]:
    """Online time in ms per query, arm and seed: the mean or median over the runs.

    Raises ValueError when a row has no time, as every row of a --plan-only run.
    """
    runs: dict[QueryKey, list[float]] = defaultdict(list)
    for row in rows:
        if row.online_ms is None:
            raise ValueError(
                f"no time for {row.workload} {row.query} {row.arm}: a --plan-only run?"
            )
        runs[row.workload, row.query, row.arm, row.seed].append(row.online_ms)
    return {key: AGGREGATES[how](times) for key, times in runs.items()}


def workload_times(rows: list[Row], how: str = "mean") -> dict[tuple[str, str], dict[int, float]]:
    """(workload, arm) -> {seed: online time of all queries in ms}.

    Raises ValueError unless every arm of a workload has the same seeds and every seed the same
    queries, because sums over different queries do not compare.
    """
    sums: dict[tuple[str, str], dict[int, float]] = defaultdict(lambda: defaultdict(float))
    covered: dict[str, dict[tuple[str, int], set[str]]] = defaultdict(lambda: defaultdict(set))
    for (workload, query, arm, seed), ms in query_times(rows, how).items():
        sums[workload, arm][seed] += ms
        covered[workload][arm, seed].add(query)
    for workload, cells in covered.items():
        arms, seeds = {arm for arm, _ in cells}, {seed for _, seed in cells}
        same_queries = len(set(map(frozenset, cells.values()))) == 1
        if not same_queries or len(cells) < len(arms) * len(seeds):
            sizes = {f"{arm} seed {seed}": len(q) for (arm, seed), q in sorted(cells.items())}
            raise ValueError(f"{workload}: arms or seeds cover different queries: {sizes}")
    return {key: dict(sorted(by_seed.items())) for key, by_seed in sums.items()}
