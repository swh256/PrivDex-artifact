#!/usr/bin/env python3
"""Measure what PrivDex costs once, before the first query: sharing, index selection, index build.

    python3 experiments/offline_cost/measure.py --out out/offline

For every workload and seed it runs, one after another and nothing else beside them,

    sharing    privdex_mksnapshot   the tables as secret shares, without an index
    advisor    privdex_advisor      the private selection of the indexes
    build      privdex_mkindex      the selected indexes, added to the snapshot

and writes the wall time, CPU time and peak memory of each process to OUT/offline_cost.csv.
Nothing runs under MPC.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from privdex_exp.runner import DROPPED_VARIABLES, file_hash  # noqa: E402
from privdex_exp.spec import SpecError, parse_seeds, seed_value  # noqa: E402

PARAMS = ROOT / "tools" / "advisor" / "advisor_params.json"
WORKLOADS = {  # name -> (dataset below the data directory, queries)
    "tpch": ("tpch/sf1", "tpch5.sql"),
    "forest": ("forest", "forest.sql"),
    "census": ("census", "census.sql"),
}
STEPS = {
    "sharing": "privdex_mksnapshot",
    "advisor": "privdex_advisor",
    "build": "privdex_mkindex",
}
COLUMNS = ("workload", "seed", "candidates")
COLUMNS += tuple(f"{s}_{what}" for s in STEPS for what in ("s", "cpu_s", "peak_mib"))
COLUMNS += ("index_storage_bytes", "design_sha256")
BYTES_PER_COUNT = 4  # the snapshot stores them as 32-bit integers


def run_alone(command: list[str], log: Path) -> tuple[float, float, float]:
    """Wall seconds, CPU seconds and peak resident memory in MiB of one process."""
    env = {k: v for k, v in os.environ.items() if not k.startswith(DROPPED_VARIABLES)}
    with log.open("w") as messages:
        started = time.monotonic()
        process = subprocess.Popen(command, env=env, stdout=messages, stderr=messages)
        try:
            _, status, usage = os.wait4(process.pid, 0)
        except BaseException:
            process.kill()
            raise
        seconds = time.monotonic() - started
        process.returncode = os.waitstatus_to_exitcode(status)
    if process.returncode:
        raise SystemExit(f"{' '.join(command)} failed:\n{log.read_text()[-2000:]}")
    return seconds, usage.ru_utime + usage.ru_stime, usage.ru_maxrss / 1024


def index_storage_bytes(manifest: dict) -> int:
    """Storage of the indexes of a snapshot on each server, without the table that they sort.

    An index is a tree with two numbers per node, a lower and an upper bound.
    """
    counts = 0
    for index in manifest["auxiliary"]:
        descriptor = index["descriptor"]
        if "tree_file" in descriptor:  # IDX2, IDX3
            counts += 2 * descriptor["tree_len"]
        else:  # IDX1
            counts += len(descriptor["tree_lower"]) + len(descriptor["tree_upper"])
    return BYTES_PER_COUNT * counts


def read_once(directory: Path) -> None:
    """Bring the input into the page cache, so that no time includes the first read of the disk."""
    for path in sorted(p for p in directory.rglob("*") if p.is_file()):
        with path.open("rb") as file:
            while file.read(1 << 24):
                pass


def measure(workload: str, seed: int, args: argparse.Namespace) -> list:
    """The three steps for one workload and seed: one line of the output file."""
    dataset, queries = WORKLOADS[workload]
    data, name = args.data_dir.resolve() / dataset, f"{workload}_s{seed}"
    read_once(data)
    snapshot = args.out / "snapshot"
    design = args.out / "designs" / f"{name}.json"
    source = [f"--schema={data / 'schema.json'}", f"--input={data}"]
    random = f"--insecure_seeded_rng={seed_value(seed)}"
    flags = {
        "sharing": [*source, f"--output={snapshot}"],
        "advisor": [
            *source,
            f"--workload={ROOT / 'workloads' / queries}",
            f"--params={PARAMS}",
            f"--output={design}",
            f"--threads={args.threads}",
            random,
        ],
        "build": [f"--snapshot={snapshot}", f"--config={design}", random],
    }
    costs: list[str] = []
    try:
        for step, binary in STEPS.items():
            log = args.out / "logs" / f"{name}_{step}.log"
            command = [str(args.build_dir.resolve() / binary), *flags[step]]
            seconds, cpu_seconds, peak = run_alone(command, log)
            costs += [f"{seconds:.3f}", f"{cpu_seconds:.3f}", f"{peak:.1f}"]
        index_storage = index_storage_bytes(json.loads((snapshot / "manifest.json").read_text()))
    finally:
        shutil.rmtree(snapshot, ignore_errors=True)
    messages = (args.out / "logs" / f"{name}_advisor.log").read_text()
    candidates = re.search(r" candidates=(\d+) ", messages)
    if candidates is None:
        raise SystemExit(f"{name}: the advisor did not report its candidates")
    return [workload, seed, candidates[1], *costs, index_storage, file_hash(design)]


def machine(args: argparse.Namespace) -> dict:
    """What the times depend on."""
    cpu = re.search(r"model name\s*: (.*)", Path("/proc/cpuinfo").read_text())
    return {
        "host": platform.node(),
        "cpu": cpu[1] if cpu else platform.processor(),
        "cpus_used": sorted(os.sched_getaffinity(0)),
        "advisor_threads": args.threads,
        "load_at_start": os.getloadavg(),
        "sha256": {b: file_hash(args.build_dir / b) for b in STEPS.values()}
        | {"advisor_params": hashlib.sha256(PARAMS.read_bytes()).hexdigest()},
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path, required=True, help="new directory")
    parser.add_argument("--workloads", default=",".join(WORKLOADS), help="default: all three")
    parser.add_argument("--seeds", default="1-5", help="seed labels (default 1-5)")
    parser.add_argument("--threads", type=int, default=32, help="of the advisor (default 32)")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--data-dir", type=Path, default=ROOT / "data")
    args = parser.parse_args()
    if args.out.exists():
        parser.error(f"{args.out} exists")
    if missing := [b for b in STEPS.values() if not (args.build_dir / b).is_file()]:
        parser.error(f"{args.build_dir} lacks {', '.join(missing)}: build the system first")
    workloads = args.workloads.split(",")
    if unknown := set(workloads) - set(WORKLOADS):
        parser.error(f"unknown workload: {', '.join(sorted(unknown))}")
    try:
        seeds = parse_seeds(args.seeds)
    except SpecError as error:
        parser.error(str(error))
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) < args.threads:
        parser.error(f"{args.threads} threads need as many CPUs, but only {len(cpus)} are usable")
    os.sched_setaffinity(0, cpus[: args.threads])
    for name in ("designs", "logs"):
        (args.out / name).mkdir(parents=True)
    (args.out / "machine.json").write_text(json.dumps(machine(args), indent=1) + "\n")
    partial = args.out / "offline_cost.partial.csv"
    with partial.open("w", newline="") as file:
        table = csv.writer(file, lineterminator="\n")
        table.writerow(COLUMNS)
        for seed in seeds:
            for workload in workloads:
                line = measure(workload, seed, args)
                table.writerow(line)
                file.flush()
                print(*(f"{c}={v}" for c, v in zip(COLUMNS, line, strict=True)), flush=True)
    print(f"wrote {partial.rename(args.out / 'offline_cost.csv')}")


if __name__ == "__main__":
    main()
