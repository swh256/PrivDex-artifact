#!/usr/bin/env python3
"""Run one experiment spec: build the index snapshots, start the MPC services, time the queries.

    python3 experiments/run.py SPEC.json --out OUT

OUT gets results.csv (one line per timed run), run.json, designs/ and logs/.
results.csv appears only when every query of every arm and seed ran and gave the right answer;
after any error the exit code is non-zero and the finished rows stay in results.partial.csv.
"""

from __future__ import annotations

import argparse
import os
import signal
import sys
from concurrent.futures import ThreadPoolExecutor
from dataclasses import replace
from pathlib import Path

from privdex_exp.results import load_results, workload_times
from privdex_exp.runner import Options, Runner
from privdex_exp.service import Processes, RunError, plan_slots
from privdex_exp.spec import (
    Spec,
    SpecError,
    load_spec,
    parse_numbers,
    parse_seeds,
    select_queries,
)

ROOT = Path(__file__).resolve().parents[1]


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    """Command line; experiments/README.md explains when to use what."""
    first_line = __doc__.splitlines()[0]
    parser = argparse.ArgumentParser(description=first_line, allow_abbrev=False)
    parser.add_argument("spec", type=Path, help="experiment spec (JSON)")
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--data-dir", type=Path, default=ROOT / "data")
    parser.add_argument(
        "--cache-dir", type=Path, help="base snapshots, designs (default OUT/cache)"
    )
    parser.add_argument("--seeds", help="seed labels, e.g. 1,2 or 1-5 (default: the spec's)")
    parser.add_argument("--arms", help="subset of the spec's arms, e.g. ORQ,PrivDex")
    parser.add_argument("--queries", help="names, positions, a-b or sample:N, comma-separated")
    parser.add_argument("--shard", help="i/n: every n-th selected query, starting with the i-th")
    parser.add_argument("--jobs", type=int, default=1, help="services that run at the same time")
    parser.add_argument("--cpus-per-service", type=int, help="CPUs of each (default: all/jobs)")
    parser.add_argument("--cpu-list", help="CPUs to use, e.g. 64-79 (default: all allowed ones)")
    parser.add_argument("--port-base", type=int, default=9200, help="service i uses port base+i")
    parser.add_argument("--plan-only", action="store_true", help="only predict the plans; no MPC")
    parser.add_argument("--threads", type=int, help="advisor threads (default: all used CPUs)")
    parser.add_argument("--keep-snapshots", action="store_true", help="keep OUT/snapshots")
    parser.add_argument("--query-timeout", type=float, default=7200.0, help="seconds per query")
    return parser.parse_args(argv)


def apply_selection(spec: Spec, args: argparse.Namespace) -> Spec:
    """The part of the spec that the command line asks for."""
    arms, seeds = spec.arms, spec.seeds
    if args.arms:
        wanted = [name.strip() for name in args.arms.split(",")]
        if unknown := set(wanted) - {arm.name for arm in arms}:
            raise SpecError(f"--arms: {sorted(unknown)} not in {[arm.name for arm in arms]}")
        arms = [arm for arm in arms if arm.name in wanted]
    if args.seeds:
        seeds = parse_seeds(args.seeds)
    queries = select_queries(spec.queries, args.queries or spec.select, args.shard)
    return replace(spec, arms=arms, seeds=seeds, queries=queries)


def make_options(args: argparse.Namespace) -> Options:
    """Check the machine-related arguments."""
    cpus = allowed = os.sched_getaffinity(0)
    if args.cpu_list:
        cpus = set(parse_numbers("--cpu-list", args.cpu_list))
    if forbidden := cpus - allowed:
        raise RunError(f"--cpu-list: this process may not use CPUs {sorted(forbidden)}")
    layout = args.jobs, args.cpus_per_service, args.port_base, args.plan_only
    slots = plan_slots(tuple(sorted(cpus)), *layout)
    out = args.out.resolve()
    return Options(
        out=out,
        build_dir=args.build_dir.resolve(),
        data_dir=args.data_dir.resolve(),
        cache_dir=(args.cache_dir or out / "cache").resolve(),
        slots=slots,
        threads=args.threads or sum(len(slot.cpus) for slot in slots),
        plan_only=args.plan_only,
        keep_snapshots=args.keep_snapshots,
        query_timeout_s=args.query_timeout,
    )


def print_summary(results: Path, spec: Spec) -> None:
    """Workload time per arm, averaged over the seeds."""
    times = workload_times(load_results([results]), spec.aggregate)
    for arm in spec.arms:
        by_seed = times[spec.workload, arm.name]
        mean_s = sum(by_seed.values()) / len(by_seed) / 1000
        print(f"{spec.workload} {arm.name:16} {mean_s:10.2f} s, mean of {len(by_seed)} seeds")


def catch_signals() -> None:
    """Turn the first signal into KeyboardInterrupt; later ones must not cut the clean-up short."""
    # A shell may start background jobs with SIGINT ignored, so set a handler in any case.
    numbers = [signal.SIGINT, signal.SIGTERM]
    if signal.getsignal(signal.SIGHUP) != signal.SIG_IGN:  # nohup: go on without the terminal
        numbers.append(signal.SIGHUP)

    def interrupt(*_: object) -> None:
        for number in numbers:
            # Not SIG_IGN: a process that starts at this very moment would inherit it.
            signal.signal(number, lambda *_: None)
        raise KeyboardInterrupt

    for number in numbers:
        signal.signal(number, interrupt)


def main(argv: list[str] | None = None) -> int:
    """Exit code 0 only after a complete run; 130 after Ctrl-C, SIGTERM or SIGHUP."""
    args = parse_args(argv)
    catch_signals()
    processes = Processes()
    try:
        spec = apply_selection(load_spec(args.spec), args)
        runner = Runner(spec, make_options(args), processes)
        # KeyboardInterrupt always hits the main thread. The run has a thread of its own, so that
        # the code that starts processes or removes files is never broken off half-way.
        with ThreadPoolExecutor(max_workers=1) as thread:
            try:
                results = thread.submit(runner.run).result()
            finally:
                processes.stop_all()
        if not args.plan_only:
            print_summary(results, spec)
    except (SpecError, RunError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("interrupted: all services stopped", file=sys.stderr)
        return 130
    print(f"wrote {results}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
