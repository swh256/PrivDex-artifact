#!/usr/bin/env python3
"""Select index designs with the private advisor under different selection budgets.

    python3 experiments/e7_selection_budget/selections.py --out out/e7/selections.csv

One line per run of privdex_advisor: the selected design and its predicted cost. Method PrivDex is
the advisor as it is. Method Naive clips every gain to the workload's cost U without an index and
scales the noise to U. One run per workload selects without noise. Nothing runs under MPC.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from privdex_exp.spec import SpecError, parse_seeds, seed_value  # noqa: E402

PARAMS = ROOT / "tools" / "advisor" / "advisor_params.json"
WORKLOADS = {  # name -> (dataset below the data directory, queries)
    "tpch": ("tpch/sf1", "tpch5.sql"),
    "forest": ("forest", "forest.sql"),
    "census": ("census", "census.sql"),
}
METHODS = ("PrivDex", "Naive")
WITHOUT_NOISE = "without noise"
BUDGETS = (0.001, 0.003, 0.01, 0.03, 0.1, 0.3, 1.0, 10.0, 100.0)  # eps_sel
INDEX_BUDGET = 2.0  # eps_idx
KINDS = {"dp_range_tree": "IDX1", "hilbert": "IDX2", "lex_composite": "IDX3"}
COLUMNS = ("workload", "method", "eps_sel", "seed", "predicted_cost", "indexes")


def parameters(method: str, eps_sel: float, cost_without_index: float) -> dict:
    """The advisor's parameter file for one run."""
    params = json.loads(PARAMS.read_text())
    total = INDEX_BUDGET + eps_sel
    params["privacy"] |= {"epsilon_total": total, "select_fraction": eps_sel / total}
    if method == "Naive":
        bound = {"gain_sensitivity_override": cost_without_index, "clip_bound": cost_without_index}
        params["selection"] |= bound
    elif method == WITHOUT_NOISE:
        # The noise is proportional to this value, so it is practically zero.
        params["selection"]["gain_sensitivity_override"] = 1e-9
    return params


def short_form(design: Path) -> str:
    """The indexes of a design in one line, sorted by table."""
    parts = []
    for entry in json.loads(design.read_text())["indexes"]:
        columns = entry.get("ordered_columns") or [entry["column"]]
        parts.append(f"{entry['table']}: {KINDS[entry['kind']]}({' '.join(columns)})")
    return "; ".join(sorted(parts))


class Advisor:
    """Calls privdex_advisor for one workload."""

    def __init__(self, workload: str, args: argparse.Namespace, work_dir: Path) -> None:
        dataset, queries = WORKLOADS[workload]
        data = args.data_dir.resolve() / dataset
        self.workload, self.work_dir = workload, work_dir
        self.command = [str(args.build_dir.resolve() / "privdex_advisor")]
        self.command += [f"--schema={data / 'schema.json'}", f"--input={data}", "--report-cost"]
        self.command += [f"--workload={ROOT / 'workloads' / queries}", f"--threads={args.threads}"]
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("PRIVDEX_")}
        self.cost_without_index, cost, design = self.run(parameters(WITHOUT_NOISE, 1.0, 0.0), 1)
        self.reference = [workload, WITHOUT_NOISE, "", "", cost, design]

    def run(self, params: dict, seed: int) -> tuple[float, int, str]:
        """Predicted cost without an index and with the selected design, and this design."""
        with tempfile.TemporaryDirectory(dir=self.work_dir) as directory:
            source, design = Path(directory) / "params.json", Path(directory) / "design.json"
            source.write_text(json.dumps(params))
            flags = [f"--params={source}", f"--output={design}", f"--seed={seed_value(seed)}"]
            command = [*self.command, *flags]
            done = subprocess.run(command, env=self.env, capture_output=True, text=True)
            costs = re.search(r"cost_empty=(\S+) cost_selected=(\S+)", done.stderr)
            if done.returncode or costs is None:
                raise SystemExit(f"{' '.join(command)} failed:\n{done.stderr[-2000:]}")
            return float(costs[1]), round(float(costs[2])), short_form(design)

    def select(self, method: str, eps_sel: float, seed: int) -> list:
        """One line of the output file."""
        params = parameters(method, eps_sel, self.cost_without_index)
        _, cost, design = self.run(params, seed)
        return [self.workload, method, f"{eps_sel:g}", seed, cost, design]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path, required=True, help="new CSV file")
    parser.add_argument("--workloads", default=",".join(WORKLOADS), help="default: all three")
    parser.add_argument("--methods", default=",".join(METHODS), help="default: both")
    parser.add_argument("--budgets", default=",".join(f"{b:g}" for b in BUDGETS), help="eps_sel")
    parser.add_argument("--seeds", default="1-20", help="seed labels (default 1-20)")
    parser.add_argument("--jobs", type=int, default=1, help="runs of the advisor at once")
    parser.add_argument("--threads", type=int, default=4, help="threads of each run (default 4)")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--data-dir", type=Path, default=ROOT / "data")
    args = parser.parse_args()
    if args.out.exists():
        parser.error(f"{args.out} exists")
    if not (args.build_dir / "privdex_advisor").is_file():
        parser.error(f"{args.build_dir} has no privdex_advisor: build the system first")
    workloads, methods = args.workloads.split(","), args.methods.split(",")
    if unknown := (set(workloads) - set(WORKLOADS)) | (set(methods) - set(METHODS)):
        parser.error(f"unknown: {', '.join(sorted(unknown))}")
    try:
        seeds, budgets = parse_seeds(args.seeds), [float(b) for b in args.budgets.split(",")]
    except (SpecError, ValueError) as error:
        parser.error(str(error))
    rows = []
    with tempfile.TemporaryDirectory(prefix="privdex_") as directory:
        for workload in workloads:
            advisor = Advisor(workload, args, Path(directory))
            rows.append(advisor.reference)
            runs = [(m, b, s) for m in methods for b in budgets for s in seeds]
            with ThreadPoolExecutor(args.jobs) as pool:
                rows += pool.map(lambda run, advisor=advisor: advisor.select(*run), runs)
            print(f"{workload}: {len(runs)} selections", flush=True)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("w", newline="") as file:
        table = csv.writer(file, lineterminator="\n")
        table.writerow(COLUMNS)
        table.writerows(rows)
    print(f"wrote {len(rows)} lines to {args.out}")


if __name__ == "__main__":
    main()
