#!/usr/bin/env python3
"""Table 3, the offline cost: prints it and writes it as LaTeX.

    python3 experiments/offline_cost/table.py

Times and sizes come from measure.py. The online time that a workload saves over ORQ comes from the
records of E1.
"""

from __future__ import annotations

import argparse
import csv
import statistics
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from privdex_exp import load_results, workload_times  # noqa: E402

RECORDS = ROOT / "results" / "paper"
NAMES = {"tpch": "TPC-H", "forest": "Forest", "census": "Census"}
HEADER = ("Workload", "Advisor runtime (s)", "Peak memory (GB)", "Index build (s)")
HEADER += ("Index storage (KB)", "Saved time (s)")
MIB = 1024**2


@dataclass(frozen=True)
class Cost:
    """One line of the table: means over the seeds, and the largest peak memory."""

    workload: str
    seeds: int
    candidates: int
    advisor_s: float
    advisor_range: tuple[float, float]
    peak_gb: float  # of the advisor and the index build, whichever is larger
    sharing_s: float
    build_s: float
    storage_kb: float
    saved_s: float


def online_seconds(workload: str) -> dict[str, float]:
    """Arm -> online time of the workload in E1, mean over the seeds."""
    rows = load_results([RECORDS / f"e1_{workload}.csv.gz"])
    return {
        arm: statistics.fmean(by_seed.values()) / 1000
        for (_, arm), by_seed in workload_times(rows, "mean").items()
    }


def read_costs(path: Path) -> list[Cost]:
    """The lines of measure.py, summarized for each workload."""
    by_workload: dict[str, list[dict[str, str]]] = defaultdict(list)
    with path.open(newline="") as file:
        for row in csv.DictReader(file):
            by_workload[row["workload"]].append(row)
    if not by_workload:
        raise ValueError(f"{path} has no measurements")
    costs = []
    for workload, rows in by_workload.items():
        if len({row["seed"] for row in rows}) < len(rows):
            raise ValueError(f"{path}: {workload} has a seed twice")

        def values(column: str, rows: list[dict[str, str]] = rows) -> list[float]:
            return [float(row[column]) for row in rows]

        (candidates,) = {int(row["candidates"]) for row in rows}
        online = online_seconds(workload)
        advisor = values("advisor_s")
        costs.append(
            Cost(
                workload,
                len(rows),
                candidates,
                statistics.fmean(advisor),
                (min(advisor), max(advisor)),
                max(values("advisor_peak_mib") + values("build_peak_mib")) * MIB / 1e9,
                statistics.fmean(values("sharing_s")),
                statistics.fmean(values("build_s")),
                statistics.fmean(values("index_storage_bytes")) / 1000,
                online["ORQ"] - online["PrivDex"],
            )
        )
    order = list(NAMES)
    return sorted(costs, key=lambda cost: order.index(cost.workload))


def cells(cost: Cost) -> list[str]:
    """The printed values of one line."""
    return [
        NAMES[cost.workload],
        f"{cost.advisor_s:.0f}",
        f"{cost.peak_gb:.1f}",
        f"{cost.build_s:.1f}",
        f"{cost.storage_kb:.0f}",
        f"{cost.saved_s:,.0f}",
    ]


def latex(costs: list[Cost]) -> str:
    """A tabular with the same values."""
    rows = [" & ".join(cells(cost)).replace(",", "{,}") + r" \\" for cost in costs]
    head = [r"\begin{tabular}{@{}lrrrrr@{}}", r"\toprule", " & ".join(HEADER) + r" \\", r"\midrule"]
    return "\n".join([*head, *rows, r"\bottomrule", r"\end{tabular}", ""])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    paper = RECORDS / "offline_cost.csv"
    parser.add_argument("--results", type=Path, default=paper, metavar="FILE")
    parser.add_argument("--out", type=Path, metavar="DIR", help="default: as the plot scripts")
    args = parser.parse_args()
    costs = read_costs(args.results)
    table = [list(HEADER), *map(cells, costs)]
    widths = [max(len(line[i]) for line in table) for i in range(len(HEADER))]
    for line in table:
        numbers = (c.rjust(w) for c, w in zip(line[1:], widths[1:], strict=True))
        print(line[0].ljust(widths[0]), *numbers)
    print()
    for cost in costs:
        low, high = cost.advisor_range
        print(
            f"{NAMES[cost.workload]}: {cost.seeds} seeds, {cost.candidates:,} candidate indexes, "
            f"advisor {low:.1f} to {high:.1f} s; "
            f"secret sharing {cost.sharing_s:.1f} s, which ORQ needs too; advisor and build are "
            f"{100 * (cost.advisor_s + cost.build_s) / cost.saved_s:.2f} % of the time saved"
        )
    out = args.out or Path("out/figures" if args.results == paper else "out/my_figures")
    out.mkdir(parents=True, exist_ok=True)
    path = out / "offline_cost.tex"
    path.write_text(latex(costs))
    print(f"wrote {path}")


if __name__ == "__main__":
    main()
