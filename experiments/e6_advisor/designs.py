#!/usr/bin/env python3
"""The index designs of E6 and their predicted costs.

    designs.py select --out DIR     the design that the advisor selects, without noise and per seed
    designs.py draw   --out DIR     the random designs R01 to R20
    designs.py price  --out FILE    predicted costs (CSV) of the designs in configs/ and of no index
    designs.py price --all --out FILE        ... of every possible design

A design has at most one index per table. All work is done by privdex_advisor on the plaintext data;
README.md has complete commands and their run times.
"""

from __future__ import annotations

import argparse
import csv
import itertools
import json
import math
import os
import random
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from privdex_exp.spec import SpecError, parse_seeds, read_queries, seed_value  # noqa: E402

WORKLOAD = ROOT / "workloads" / "tpch5.sql"
PARAMS = ROOT / "tools" / "advisor" / "advisor_params.json"
QUERIES = [query.name for query in read_queries(WORKLOAD)]
TABLES = ("customer", "lineitem", "orders")  # the tables that get candidate indexes
SEEDS = range(1, 21)
KINDS = {"IDX1": "dp_range_tree", "IDX2": "hilbert", "IDX3": "lex_composite"}

Index = tuple[str, str, tuple[str, ...]]  # table, kind as in the paper, columns
Design = tuple[Index, ...]  # sorted by table


def read_design(path: Path) -> tuple[Design, list[dict]]:
    """The indexes of a configuration file, in short form and as they are, sorted by table."""
    entries = sorted(json.loads(path.read_text())["indexes"], key=lambda entry: entry["table"])
    names = {kind: name for name, kind in KINDS.items()}
    design = []
    for entry in entries:
        columns = entry.get("ordered_columns") or [entry["column"]]
        design.append((entry["table"], names[entry["kind"]], tuple(columns)))
    return tuple(design), entries


def write_design(path: Path, entries: list[dict]) -> None:
    """A configuration file with one line per index."""
    keys = ["kind", "table", "column", "bin_width", "ordered_columns", "ordered_bin_widths"]
    keys += ["epsilon", "delta"]
    ordered = [{key: entry[key] for key in keys if key in entry} for entry in entries]
    lines = ",\n".join(f"    {json.dumps(entry)}" for entry in ordered)
    path.write_text(f'{{\n  "indexes": [\n{lines}\n  ]\n}}\n')


class Advisor:
    """Calls privdex_advisor for the TPC-H workload."""

    def __init__(self, build_dir: Path, data_dir: Path, work_dir: Path) -> None:
        data = data_dir / "tpch" / "sf1"
        self.command = [str(build_dir / "privdex_advisor"), f"--schema={data / 'schema.json'}"]
        self.command += [f"--input={data}", f"--workload={WORKLOAD}"]
        self.work_dir = work_dir
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("PRIVDEX_")}

    def run(self, output: Path, *flags: str, params: Path = PARAMS, trace: bool = False) -> str:
        """One call that writes a design to `output`; returns the messages of the advisor."""
        env = {**self.env, "PRIVDEX_WHATIF_TRACE": "1"} if trace else self.env
        command = [*self.command, f"--params={params}", f"--output={output}", *flags]
        done = subprocess.run(command, env=env, capture_output=True, text=True)
        if done.returncode:
            raise SystemExit(f"{' '.join(command)} failed:\n{done.stderr[-2000:]}")
        return done.stderr

    def without_noise(self, threads: int) -> tuple[list[Index], Path]:
        """All candidate indexes, in the advisor's order, and its design when no noise is added."""
        params = json.loads(PARAMS.read_text())
        # The noise is proportional to this value, so it is practically zero.
        params["selection"]["gain_sensitivity_override"] = 1e-9
        path, output = self.work_dir / "params.json", self.work_dir / "without_noise.json"
        path.write_text(json.dumps(params))
        text = self.run(output, "--debug-gains", f"--threads={threads}", params=path)
        lines = re.findall(r"^  (IDX\d) (\w+)\((.*)\) gain=", text, re.MULTILINE)
        if f" candidates={len(lines)} " not in text or {line[1] for line in lines} != set(TABLES):
            raise SystemExit(f"cannot read the candidates from the advisor's output:\n{text}")
        return [(table, kind, tuple(columns.split(","))) for kind, table, columns in lines], output

    def price(self, design: Design) -> tuple[list[int], list[dict]]:
        """Predicted cost of each query, and the design's indexes with their bin widths."""
        given = []
        for table, kind, columns in design:
            # The pricer derives the bin widths itself but refuses a file without any.
            entry = {"kind": KINDS[kind], "table": table, "epsilon": 1, "delta": 1e-8}
            if kind == "IDX1":
                entry |= {"column": columns[0], "bin_width": 1}
            else:
                entry |= {"ordered_columns": columns, "ordered_bin_widths": [1] * len(columns)}
            given.append(entry)
        with tempfile.TemporaryDirectory(dir=self.work_dir) as directory:
            source, output = Path(directory) / "given.json", Path(directory) / "priced.json"
            source.write_text(json.dumps({"indexes": given}))
            text = self.run(output, f"--price-design={source}", "--threads=1", trace=True)
            priced, entries = read_design(output)
        # Costs are in the millions or more and printed with six digits, so they are whole numbers.
        costs = [round(float(cost)) for cost in re.findall(r"query \d+ cost=(\S+)", text)]
        mean = float(re.search(r"cost_selected=(\S+)", text)[1])
        complete = len(costs) == len(QUERIES) and priced == design
        if not complete or not math.isclose(sum(costs) / len(costs), mean, rel_tol=1e-5):
            raise SystemExit(f"cannot read the cost of {design} from the advisor's output:\n{text}")
        return costs, entries


def select(advisor: Advisor, out: Path, seeds: list[int], threads: int) -> None:
    """Compare the advisor's selections with the design in configs/Advisor.json."""
    paper, _ = read_design(HERE / "configs" / "Advisor.json")
    out.mkdir(parents=True)
    _, path = advisor.without_noise(threads)
    print("without noise:", "same design" if read_design(path)[0] == paper else "OTHER DESIGN")
    equal = 0
    for seed in seeds:
        path = out / f"seed{seed}.json"
        advisor.run(path, f"--insecure_seeded_rng={seed_value(seed)}", f"--threads={threads}")
        same = read_design(path)[0] == paper
        equal += same
        print(f"seed {seed}:", "same design" if same else "OTHER DESIGN", flush=True)
    print(f"{equal} of {len(seeds)} seeds select the design in configs/Advisor.json")


def draw(advisor: Advisor, out: Path, jobs: int) -> None:
    """For each seed one random candidate per table, with the bin widths of the advisor."""
    candidates, _ = advisor.without_noise(jobs)
    designs = []
    for seed in SEEDS:
        rng = random.Random(seed_value(seed))
        designs.append(tuple(rng.choice([c for c in candidates if c[0] == t]) for t in TABLES))
    out.mkdir(parents=True)
    with ThreadPoolExecutor(jobs) as pool:
        for seed, (_, entries) in zip(SEEDS, pool.map(advisor.price, designs), strict=True):
            write_design(out / f"R{seed:02}.json", entries)
    print(f"wrote {len(designs)} designs to {out}")


def price(advisor: Advisor, out: Path, everything: bool, jobs: int) -> None:
    """Write one line per design, the cheapest first: name, index per table, cost per query."""
    files = {path.stem: read_design(path) for path in sorted((HERE / "configs").glob("*.json"))}
    names = {design: name for name, (design, _) in files.items()} | {(): "Empty"}
    designs = list(names)
    if everything:
        candidates, _ = advisor.without_noise(jobs)
        choices = [[(), *((c,) for c in candidates if c[0] == table)] for table in TABLES]
        designs = [sum(choice, ()) for choice in itertools.product(*choices)]
        if missing := [name for design, name in names.items() if design not in set(designs)]:
            raise SystemExit(f"not made of candidate indexes: {missing}")
    rows = []
    with ThreadPoolExecutor(jobs) as pool:
        for design, (costs, entries) in zip(designs, pool.map(advisor.price, designs), strict=True):
            name = names.get(design, "")
            if name in files and entries != files[name][1]:
                raise SystemExit(f"configs/{name}.json: the advisor would write {entries}")
            index = {table: f"{kind}({' '.join(columns)})" for table, kind, columns in design}
            rows.append([name, *(index.get(table, "") for table in TABLES), *costs])
            if len(rows) % 100 == 0:
                print(f"{len(rows)} of {len(designs)} designs priced", flush=True)
    # Among equal costs, designs with a name come first.
    rows.sort(key=lambda row: (sum(row[-len(QUERIES) :]), row[0] or "~", row))
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("w") as fh:
        table = csv.writer(fh, lineterminator="\n")
        table.writerow(["design", *TABLES, *QUERIES])
        table.writerows(rows)
    print(f"wrote {len(rows)} designs to {out}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=["select", "draw", "price"])
    parser.add_argument("--out", type=Path, required=True, help="new directory, or file of price")
    parser.add_argument("--all", action="store_true", help="price: every possible design")
    parser.add_argument("--seeds", default="1-20", help="select: seed labels (default 1-20)")
    parser.add_argument("--jobs", type=int, default=4, help="threads, or designs priced at once")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--data-dir", type=Path, default=ROOT / "data")
    args = parser.parse_args()
    if args.out.exists():
        parser.error(f"{args.out} exists")
    if not (args.build_dir / "privdex_advisor").is_file():
        parser.error(f"{args.build_dir} has no privdex_advisor: build the system first")
    try:
        seeds = parse_seeds(args.seeds)
    except SpecError as error:
        parser.error(str(error))
    with tempfile.TemporaryDirectory(prefix="privdex_") as directory:
        advisor = Advisor(args.build_dir.resolve(), args.data_dir.resolve(), Path(directory))
        if args.command == "select":
            select(advisor, args.out, seeds, args.jobs)
        elif args.command == "draw":
            draw(advisor, args.out, args.jobs)
        else:
            price(advisor, args.out, args.all, args.jobs)


if __name__ == "__main__":
    main()
