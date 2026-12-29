#!/usr/bin/env python3
"""Measure the cost model's unit costs on this machine.

Runs the operators behind the four cost classes one after the other, single
threaded and with the flags the experiments use, and prints their unit costs
relative to one row-wise step: the `cost_model` block for the advisor's
parameter file and the two environment variables the service's planner reads.
Do not run anything else on the machine at the same time.

    c_row      slope of filter time over n (always 1 after normalization)
    c_pair     slope of pairwise-join time over the number of pairs
    c_q        median sort time per n*log2(n) at n = 2^20
    c_compact  slope of compaction time over n
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import statistics
import subprocess
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
FLAGS = ["--bmt_method=bmt_fixed", "--disable_multi_thread=true"]
SORT_FLAGS = ["--orq_sort=quicksort", "--shuffle_corr=dealer"]
ENVIRONMENT = {**os.environ, "OMPI_MCA_btl_vader_single_copy_mechanism": "none"}

# log2 of the operator input sizes; joins are (left, right).
FULL = {"filter": [16, 18, 20], "join": [(12, 12), (14, 12), (14, 14)], "sort": 20}
FULL["compact"] = [16, 18, 20, 22]
QUICK = {"filter": [12, 14, 16], "join": [(8, 8), (10, 8), (10, 10)], "sort": 14}
QUICK["compact"] = [12, 14, 16]


def run_mpi(binary: Path, args: list[str]) -> str:
    """Run one benchmark on three ranks and return its stdout."""
    command = ["mpirun", "--oversubscribe", "-np", "3", str(binary), *args, *FLAGS]
    done = subprocess.run(command, env=ENVIRONMENT, capture_output=True, text=True)
    if done.returncode != 0:
        raise SystemExit(f"{' '.join(command)} failed\n{done.stdout}{done.stderr}")
    return done.stdout


def operator_ms(build: Path, operator: str, sizes: dict[str, int], repeat: int) -> float:
    """Median time of filter_less or join_eq, from privdex_cost_model_calibrate."""
    args = [f"--{name}={value}" for name, value in sizes.items()]
    out = run_mpi(
        build / "privdex_cost_model_calibrate", [*args, "--warmup=1", f"--repeat={repeat}"]
    )
    # Table row: name (class), units, median ms, mean ms, us per unit.
    match = re.search(rf"^{operator} \(\w+\)\s+\d+\s+([\d.]+)", out, re.MULTILINE)
    if match is None:
        raise SystemExit(f"no {operator} row in the output:\n{out}")
    return float(match.group(1))


def table_ms(build: Path, operation: str, rows: int, repeat: int) -> list[float]:
    """Times of sorting or compacting a table with four payload columns."""
    args = [f"--bench-op={operation}", f"--bench-rows={rows}", "--bench-payloads=4"]
    args += ["--bench-warmup=1", f"--bench-repeat={repeat}", "--bench-check=0", *SORT_FLAGS]
    times = re.findall(r"wall_ms=([\d.]+)", run_mpi(build / "privdex_sort_bench", args))
    if len(times) != repeat:
        raise SystemExit(f"{operation}, {rows} rows: expected {repeat} times, got {len(times)}")
    return [float(t) for t in times]


def slope(points: list[tuple[int, float]]) -> float:
    """Least-squares slope in microseconds per unit of (units, milliseconds) points."""
    units, times = zip(*points, strict=True)
    return statistics.linear_regression(units, times).slope * 1e3


def main() -> None:
    """Measure, print and optionally store the constants."""
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--build-dir", type=Path, default=REPO_ROOT / "build")
    parser.add_argument("--repeat", type=int, default=5, help="runs per filter and join size")
    parser.add_argument("--sort-repeat", type=int, default=10, help="runs per sort and compaction")
    parser.add_argument("--quick", action="store_true", help="small sizes, only to try the script")
    parser.add_argument("--json-out", type=Path, help="write constants and raw times to this file")
    args = parser.parse_args()
    sizes = QUICK if args.quick else FULL
    raw: dict[str, list] = {"filter": [], "join": [], "sort": [], "compact": []}

    for bits in sizes["filter"]:
        inputs = {"filter-rows": 1 << bits, "join-left": 64, "join-right": 64}
        ms = operator_ms(args.build_dir, "filter_less", inputs, args.repeat)
        raw["filter"].append((1 << bits, ms))
        print(f"filter   2^{bits} rows: {ms:.2f} ms", flush=True)
    for left, right in sizes["join"]:
        inputs = {"filter-rows": 1024, "join-left": 1 << left, "join-right": 1 << right}
        ms = operator_ms(args.build_dir, "join_eq", inputs, args.repeat)
        raw["join"].append((1 << (left + right), ms))
        print(f"join     2^{left} x 2^{right} rows: {ms:.2f} ms", flush=True)
    rows = 1 << sizes["sort"]
    raw["sort"] = [(rows, ms) for ms in table_ms(args.build_dir, "sort", rows, args.sort_repeat)]
    sort_ms = statistics.median(ms for _, ms in raw["sort"])
    print(f"sort     2^{sizes['sort']} rows: {sort_ms:.1f} ms (median)", flush=True)
    for bits in sizes["compact"]:
        times = table_ms(args.build_dir, "compact", 1 << bits, args.sort_repeat)
        raw["compact"] += [(1 << bits, ms) for ms in times]
        print(f"compact  2^{bits} rows: {statistics.median(times):.1f} ms (median)", flush=True)

    unit_us = {
        "c_pair": slope(raw["join"]),
        "c_row": slope(raw["filter"]),
        "c_q": sort_ms * 1e3 / (rows * math.log2(rows)),
        "c_compact": slope(raw["compact"]),
    }
    ratio = {name: round(value / unit_us["c_row"], 4) for name, value in unit_us.items()}
    print("\nunit costs in microseconds:", {k: round(v, 4) for k, v in unit_us.items()})
    print('advisor parameter file: "cost_model":', json.dumps(ratio))
    print(
        f"service environment: PRIVDEX_SORT_COST_RATIO={ratio['c_q']} "
        f"PRIVDEX_COMPACT_COST_RATIO={ratio['c_compact']}"
    )
    if args.json_out:
        result = {"cost_model": ratio, "unit_us": unit_us, "raw_ms": raw}
        args.json_out.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
