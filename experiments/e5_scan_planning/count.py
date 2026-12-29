#!/usr/bin/env python3
"""Count the rows that three scan planners read for the multi-attribute queries Q6 and S1 to S8.

    python3 experiments/e5_scan_planning/count.py --snapshot out/tpch_sf1 --out out/e5/counts.csv

For every index in indexes.json and every seed, the script builds the index and asks
privdex_probe_dump which physical ranges each planner would scan. Nothing runs under MPC.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from privdex_exp.spec import SpecError, parse_seeds, read_queries, seed_value  # noqa: E402

QUERIES = ("Q6", "S1", "S2", "S3", "S4", "S5", "S6", "S7", "S8")
COLUMNS = ("query", "index", "seed", "planner", "key_intervals", "scans", "rows_read")
PLANNERS = {"snap": "DP-Planning", "split_all": "Separate", "merge_all": "Merge All"}
FAMILY = {"hilbert": "IDX2", "lex_composite": "IDX3"}
# The index budget of the advisor's designs: 3 x (1 - 0.3333333333).
BUDGET = {"epsilon": 2.0000000001, "delta": 1e-8}
CONDITION = re.compile(r"(\w+) (>=|<=|=|<|>) (?:date '([\d-]+)'|(\d+))")
Box = dict[str, list]  # attribute -> inclusive [low, high]; None is an open end


def query_box(sql: str) -> Box:
    """The WHERE clause as a box; dates are YYYYMMDD integers, as in the snapshot."""
    where = sql.partition(" where ")[2]
    if CONDITION.sub("", where).replace(" and ", "").strip():
        raise ValueError(f"not a conjunction of comparisons with constants: {where}")
    box: Box = {}
    for column, operator, date, number in CONDITION.findall(where):
        value = int(date.replace("-", "") or number)
        ends = box.setdefault(column, [None, None])
        if operator in (">", ">=", "="):
            ends[0] = value + (operator == ">")
        if operator in ("<", "<=", "="):
            ends[1] = value - (operator == "<")
    return box


def run_tool(program: Path, *flags: str) -> str:
    """Standard output of a program that must succeed."""
    done = subprocess.run([str(program), *flags], capture_output=True, text=True)
    if done.returncode != 0:
        raise RuntimeError(f"{program.name} failed with code {done.returncode}: {done.stderr}")
    return done.stdout


def build_index(args: argparse.Namespace, table: str, index: dict, seed: int, work: Path) -> dict:
    """Make `work` a snapshot with this one index and return its manifest."""
    # For IDX2 and IDX3, privdex_mkindex only reads the shares of the tables, so links will do.
    for server in ("server0", "server1"):
        (work / server).mkdir()
        for shares in (args.snapshot / server).resolve().iterdir():
            (work / server / shares.name).symlink_to(shares)
    (work / "dict").symlink_to((args.snapshot / "dict").resolve())
    shutil.copyfile(args.snapshot / "manifest.json", work / "manifest.json")
    widths = index["bin_widths"]
    entry = {"kind": index["kind"], "table": table, "ordered_columns": list(widths), **BUDGET}
    entry["ordered_bin_widths"] = list(widths.values())
    config = work / "design.json"
    config.write_text(json.dumps({"indexes": [entry]}))
    flags = f"--snapshot={work}", f"--config={config}", f"--insecure_seeded_rng={seed_value(seed)}"
    run_tool(args.build_dir / "privdex_mkindex", *flags)
    return json.loads((work / "manifest.json").read_text())


def count(
    args: argparse.Namespace, boxes: dict[str, Box], table: str, index: dict, seed: int
) -> list[tuple]:
    """Lines of the output file for one index and one seed."""
    widths, lines = index["bin_widths"], []
    name = " ".join([FAMILY[index["kind"]], *(f"{c}:{width}" for c, width in widths.items())])
    with tempfile.TemporaryDirectory(prefix="snapshot_", dir=args.out.parent) as directory:
        manifest = build_index(args, table, index, seed, Path(directory))
        (built,) = manifest["auxiliary"]
        columns = next(t["columns"] for t in manifest["tables"] if t["name"] == table)
        domain = {c["name"]: (c["domain_min"], c["domain_max"]) for c in columns}
        for query, conditions in boxes.items():
            box = {column: ends for column, ends in conditions.items() if column in widths}
            if index["kind"] == "lex_composite":
                # When its first attribute has no condition, IDX3 looks into each of its bins.
                box.setdefault(next(iter(widths)), [None, None])
            flags = [f"--snapshot={directory}", f"--aux={built['name']}"]
            for column, (low, high) in box.items():
                first, last = domain[column]
                low, high = first if low is None else low, last if high is None else high
                flags.append(f"--range={column}:{low}:{high}")
            _header, *records = run_tool(args.build_dir / "privdex_probe_dump", *flags).split("\n")
            for record in map(json.loads, filter(None, records)):
                if planner := PLANNERS.get(record["policy"]):
                    numbers = (record[k] for k in ("logical_intervals", "windows", "rows_read_sum"))
                    lines.append((query, name, seed, planner, *numbers))
    print(f"seed {seed}, {name}: {', '.join(boxes)}", flush=True)
    return lines


def main() -> None:
    """Command line."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--snapshot", type=Path, required=True, help="TPC-H without an index")
    parser.add_argument("--out", type=Path, required=True, help="CSV file to write")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--queries", default=",".join(QUERIES), help="default: %(default)s")
    parser.add_argument("--seeds", default="1-5", help="labels, e.g. 1,2 (default: %(default)s)")
    parser.add_argument("--jobs", type=int, default=4, help="indexes at a time (default: 4)")
    args = parser.parse_args()
    chosen = args.queries.split(",")
    if unknown := set(chosen) - set(QUERIES):
        parser.error(f"--queries: {sorted(unknown)} not in {', '.join(QUERIES)}")
    for needed in (args.build_dir / "privdex_mkindex", args.snapshot / "manifest.json"):
        if not needed.is_file():
            parser.error(f"{needed} not found")
    try:
        seeds = parse_seeds(args.seeds)
    except SpecError as error:
        parser.error(str(error))
    args.out.parent.mkdir(parents=True, exist_ok=True)
    sql = {q.name: q.sql for q in read_queries(ROOT / "workloads" / "micro.sql")}

    with ThreadPoolExecutor(args.jobs) as pool:
        futures = []
        for group in json.loads((HERE / "indexes.json").read_text()):
            boxes = {name: query_box(sql[name]) for name in chosen if name in group["queries"]}
            for index in group["indexes"] if boxes else []:
                for seed in seeds:
                    futures.append(pool.submit(count, args, boxes, group["table"], index, seed))
        try:
            lines = [line for future in futures for line in future.result()]
        except BaseException:
            pool.shutdown(cancel_futures=True)
            raise
    lines.sort(key=lambda line: chosen.index(line[0]))
    with args.out.open("w", newline="") as file:
        csv.writer(file, lineterminator="\n").writerows([COLUMNS, *lines])
    print(f"wrote {args.out}: {len(lines)} counts")


if __name__ == "__main__":
    main()
