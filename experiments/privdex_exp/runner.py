"""Runs a spec, seed by seed: designs, index snapshots, predicted plans, then the timed queries."""

from __future__ import annotations

import hashlib
import json
import os
import platform
import shutil
import subprocess
import tempfile
import threading
import time
from collections.abc import Callable
from concurrent.futures import FIRST_EXCEPTION, ThreadPoolExecutor, wait
from dataclasses import dataclass, field
from pathlib import Path
from queue import SimpleQueue

from .plans import Plan, executed_plans, predict_plans
from .results import AGGREGATES, ResultWriter, Row
from .service import Processes, RunError, Service, Slot, port_is_free
from .spec import COST_VARIABLES, Arm, Query, Spec, seed_value

BINARIES = ["privdex"]
BINARIES += [f"privdex_{tool}" for tool in ("mksnapshot", "mkindex", "advisor", "plan_dump")]
# privdex_plan_dump puts the same hint in front, so both plan the same text.
ROUTE_HINT = "/*+ privdex:route=orq */ "
# Settings that a caller's shell may hold and that would change the experiment: switches of the
# planner, the memory allocator, preloaded libraries.
DROPPED_VARIABLES = ("PRIVDEX_", "MALLOC_", "GLIBC_TUNABLES", "LD_PRELOAD")
# What run.json records: the harness's own settings and those of Open MPI (since version 5 also
# with the prefixes PMIX_ and PRTE_).
RECORDED_VARIABLES = ("PRIVDEX_", "OMPI_", "PMIX_", "PRTE_")
HOW_TO_GET_DATA = "see data/README.md for how to make the data"


@dataclass(frozen=True)
class Options:
    """How to run a spec on this machine."""

    out: Path
    build_dir: Path
    data_dir: Path
    cache_dir: Path
    slots: list[Slot]
    threads: int
    plan_only: bool = False
    keep_snapshots: bool = False
    query_timeout_s: float = 7200.0


@dataclass
class Snapshot:
    """The dataset with one index design. Arms with the same design share it."""

    path: Path
    name: str
    design: Path | None  # None: no index, and `path` is the base snapshot
    arms: list[str] = field(default_factory=list)
    plans: dict[str, Plan] = field(default_factory=dict)
    pending: int = 0  # services that still need the files


@dataclass(frozen=True)
class Cell:
    """The work of one service: queries of one arm. The time of a query counts for the arms in
    `members`, which are more than the arm itself only with share_identical_plans."""

    name: str
    seed: int
    snapshot: Snapshot
    queries: list[Query]
    members: dict[str, list[str]]


def log(message: str) -> None:
    """One line on stdout, visible at once also through a pipe."""
    print(time.strftime("%H:%M:%S"), message, flush=True)


def file_hash(*paths: Path) -> str:
    """SHA-256 over the contents of the files, in the given order."""
    digest = hashlib.sha256()
    for path in paths:
        with path.open("rb") as fh:
            while chunk := fh.read(1 << 20):
                digest.update(chunk)
    return digest.hexdigest()


class Runner:
    """One execution of a spec into a new output directory."""

    def __init__(self, spec: Spec, options: Options, processes: Processes) -> None:
        self.spec, self.opt, self.processes = spec, options, processes
        self.lock = threading.Lock()
        self.services: list[dict] = []
        self.free_slots: SimpleQueue[Slot] = SimpleQueue()
        for slot in options.slots:
            self.free_slots.put(slot)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(DROPPED_VARIABLES)}
        if dropped := sorted(set(os.environ) - set(self.env)):
            log(f"ignored settings of the shell: {', '.join(dropped)}")
        # Open MPI's single-copy transport needs ptrace rights that containers often deny, and
        # large messages then hang, so it is off unless the caller sets it.
        self.env.setdefault("OMPI_MCA_btl_vader_single_copy_mechanism", "none")
        self.env |= {COST_VARIABLES[key]: str(ratio) for key, ratio in spec.cost_env.items()}
        self.service_env = {**self.env, "PRIVDEX_DUMP_PLAN": "1"}

    def run(self) -> Path:
        """Execute the spec and return the path of results.csv."""
        spec, opt = self.spec, self.opt
        self._check_inputs()
        os.sched_setaffinity(0, [cpu for slot in opt.slots for cpu in slot.cpus])
        for path in (opt.out / "designs", opt.out / "logs", opt.out / "snapshots", opt.cache_dir):
            path.mkdir(parents=True, exist_ok=True)
        (opt.out / "queries.sql").write_text("".join(f"{q.sql};\n" for q in spec.queries))
        self.hashes = {name: file_hash(opt.build_dir / name) for name in BINARIES}
        self.hashes["queries"] = file_hash(spec.queries_file)
        self.hashes["data"] = file_hash(self.schema, *self.data_files)
        self.writer = ResultWriter(opt.out)
        self._write_run_info(complete=False)
        try:
            base = self._base_snapshot()
            for seed in spec.seeds:
                self._run_seed(base, seed)
        finally:
            if not opt.keep_snapshots:
                shutil.rmtree(opt.out / "snapshots", ignore_errors=True)
        runs = 1 if opt.plan_only else spec.runs
        results = self.writer.finish(len(spec.seeds) * len(spec.arms) * len(spec.queries) * runs)
        self._write_run_info(complete=True)
        return results

    # Preparation ---------------------------------------------------------------------------------

    def _check_inputs(self) -> None:
        opt = self.opt
        if missing := [name for name in BINARIES if not (opt.build_dir / name).is_file()]:
            raise RunError(f"{opt.build_dir} has no {', '.join(missing)}: build the system first")
        self.mpi_version = None
        if not opt.plan_only:
            if not shutil.which("mpirun"):
                raise RunError("mpirun not found: timed runs need Open MPI")
            version = subprocess.check_output(["mpirun", "--version"], text=True)
            self.mpi_version = version.partition("\n")[0]
            for slot in opt.slots:
                if not port_is_free(slot.port):
                    raise RunError(f"port {slot.port} is in use; choose another --port-base")
        if opt.out.exists() and any(opt.out.iterdir()):
            raise RunError(f"{opt.out} is not empty: every run needs a new directory")
        self.dataset = opt.data_dir / self.spec.dataset
        self.schema = self.dataset / "schema.json"
        if not self.schema.is_file():
            raise RunError(f"{self.schema} not found: {HOW_TO_GET_DATA}")
        self.data_files: list[Path] = []
        for table in json.loads(self.schema.read_text())["tables"]:
            file = self.dataset / table["path"]
            if not file.is_file():
                raise RunError(f"{file} not found: {HOW_TO_GET_DATA}")
            self.data_files.append(file)
        for arm in self.spec.arms:
            for seed in self.spec.seeds:
                if arm.index and not arm.index_config(seed).is_file():
                    raise RunError(f"arm {arm.name}: {arm.index_config(seed)} not found")

    def _write_run_info(self, complete: bool) -> None:
        """run.json: everything needed to repeat the run or to judge its times."""
        spec, opt = self.spec, self.opt
        settings = {k: v for k, v in self.service_env.items() if k.startswith(RECORDED_VARIABLES)}
        cpuinfo = Path("/proc/cpuinfo").read_text().splitlines()
        model = next((x.split(":", 1)[1].strip() for x in cpuinfo if "model name" in x), "unknown")
        memory_kb = int(Path("/proc/meminfo").read_text().split()[1])
        info = {
            "complete": complete,
            "spec": json.loads(spec.path.read_text()),
            "seeds": {label: hex(seed_value(label)) for label in spec.seeds},
            "arms": [arm.name for arm in spec.arms],
            "queries": " ".join(q.name for q in spec.queries),
            "plan_only": opt.plan_only,
            "service_flags": spec.service_flags,
            "environment": dict(sorted(settings.items())),
            "machine": {
                "cpu": model,
                "cpus": os.cpu_count(),
                "memory_gb": round(memory_kb / 2**20, 1),
                "kernel": platform.release(),
                "python": platform.python_version(),
                "mpi": self.mpi_version,
            },
            "slots": [slot.cpus for slot in opt.slots],
            "advisor_threads": opt.threads,
            "sha256": self.hashes,
            "services": self.services,
        }
        (opt.out / "run.json").write_text(json.dumps(info, indent=1) + "\n")

    def _tool(self, name: str, args: list[str], log_name: str) -> None:
        command = [str(self.opt.build_dir / name), *args]
        self.processes.run(command, self.env, self.opt.out / "logs" / f"{log_name}.log")

    def _cached(self, kind: str, inputs: list[str], build: Callable[[Path], None]) -> Path:
        """A file or directory in the cache, named after everything it depends on."""
        key = hashlib.sha256("\n".join(inputs).encode()).hexdigest()[:16]
        path = self.opt.cache_dir / f"{kind}-{key}"
        if path.exists():
            log(f"{kind}: using {path}")
            return path
        started = time.monotonic()
        log(f"{kind}: building {path}")
        with tempfile.TemporaryDirectory(prefix="building_", dir=path.parent) as directory:
            partial = Path(directory) / kind
            build(partial)
            try:
                partial.rename(path)
            except OSError:
                if not path.exists():  # otherwise another run was faster
                    raise
        log(f"{kind}: done in {time.monotonic() - started:.0f} s")
        return path

    def _base_snapshot(self) -> Path:
        """The dataset as secret shares, without an index. Free of noise, so all seeds share it."""
        inputs = [self.hashes["privdex_mksnapshot"], self.hashes["data"]]

        def build(path: Path) -> None:
            args = [f"--schema={self.schema}", f"--input={self.dataset}", f"--output={path}"]
            self._tool("privdex_mksnapshot", args, "base")

        return self._cached("base", inputs, build)

    def _design(self, arm: Arm, seed: int) -> Path | None:
        """The index configuration of an arm, copied or selected into designs/."""

        def select(path: Path) -> None:
            args = [f"--schema={self.schema}", f"--input={self.dataset}", f"--output={path}"]
            args += [f"--workload={self.spec.queries_file}", f"--params={arm.advisor}"]
            args += [f"--insecure_seeded_rng={seed_value(seed)}", f"--threads={self.opt.threads}"]
            self._tool("privdex_advisor", [*args, "--report-cost"], f"advisor_{arm.name}_s{seed}")

        if arm.advisor:
            inputs = [self.hashes[name] for name in ("privdex_advisor", "queries", "data")]
            source = self._cached("design", [*inputs, file_hash(arm.advisor), str(seed)], select)
        elif arm.index:
            source = arm.index_config(seed)
        else:
            return None
        design = self.opt.out / "designs" / f"{arm.name}_s{seed}.json"
        shutil.copyfile(source, design)
        if json.loads(design.read_text())["indexes"]:
            return design
        log(f"{design.stem}: no index in the design; this arm equals the system without an index")
        return None

    def _snapshots(self, base: Path, seed: int) -> list[Snapshot]:
        """One snapshot per distinct design of a seed, with the plan of every query on it."""
        by_design: dict[str, Snapshot] = {}
        for arm in self.spec.arms:
            design = self._design(arm, seed)
            name = f"{arm.name}_s{seed}"
            path = self.opt.out / "snapshots" / name if design else base
            key = design.read_text() if design else ""
            by_design.setdefault(key, Snapshot(path, name, design)).arms.append(arm.name)

        def prepare(snapshot: Snapshot, _: Slot) -> None:
            logs = self.opt.out / "logs"
            if snapshot.design:
                # reflink shares unchanged blocks where the file system can, and copies elsewhere.
                copy = ["cp", "-r", "--reflink=auto", str(base), str(snapshot.path)]
                self.processes.run(copy, self.env, logs / f"copy_{snapshot.name}.log")
                args = [f"--snapshot={snapshot.path}", f"--config={snapshot.design}"]
                args.append(f"--insecure_seeded_rng={seed_value(seed)}")
                self._tool("privdex_mkindex", args, f"mkindex_{snapshot.name}")
            tool = self.opt.build_dir / "privdex_plan_dump"
            command = [str(tool), f"--snapshot={snapshot.path}"]
            command.append(f"--queries={self.opt.out / 'queries.sql'}")
            path = logs / f"plans_{snapshot.name}.log"
            names = [q.name for q in self.spec.queries]
            snapshot.plans = predict_plans(self.processes, command, self.env, path, names)

        self._in_parallel(prepare, list(by_design.values()))
        return list(by_design.values())

    def _drop(self, snapshot: Snapshot) -> None:
        if snapshot.design and not self.opt.keep_snapshots:
            shutil.rmtree(snapshot.path, ignore_errors=True)

    # Measurement ---------------------------------------------------------------------------------

    def _run_seed(self, base: Path, seed: int) -> None:
        snapshots = self._snapshots(base, seed)
        if self.opt.plan_only:
            for snapshot in snapshots:
                for query in self.spec.queries:
                    self._record(seed, query, snapshot.plans[query.name], snapshot.arms)
        cells = [] if self.opt.plan_only else self._cells(seed, snapshots)
        for snapshot in snapshots:
            if snapshot.pending == 0:
                self._drop(snapshot)
        log(f"seed {seed}: {len(snapshots)} designs, {len(cells)} services to time")
        self._in_parallel(self._run_cell, cells)

    def _cells(self, seed: int, snapshots: list[Snapshot]) -> list[Cell]:
        """Distribute the queries of one seed over services.

        The order of the arms rotates with the seed, so that no arm always starts first. The cells
        of one query are neighbours, so that parallel services time its arms side by side.
        """
        by_arm = {name: snapshot for snapshot in snapshots for name in snapshot.arms}
        arms = [arm.name for arm in self.spec.arms]
        shift = (seed - 1) % len(arms)
        arms = arms[shift:] + arms[:shift]
        members: dict[str, dict[str, list[str]]] = {arm: {} for arm in arms}
        for query in self.spec.queries:
            first: dict[str, str] = {}
            for arm in arms:
                digest = by_arm[arm].plans[query.name].digest
                timed = first.setdefault(digest, arm) if self.spec.share_identical_plans else arm
                members[timed].setdefault(query.name, []).append(arm)
        cells = []
        isolate, queries = self.spec.isolate, self.spec.queries
        for group in [[q] for q in queries] if isolate else [queries]:
            for arm in arms:
                if own := [q for q in group if q.name in members[arm]]:
                    name = f"{arm}_s{seed}_{own[0].name}" if isolate else f"{arm}_s{seed}"
                    cells.append(Cell(name, seed, by_arm[arm], own, members[arm]))
                    by_arm[arm].pending += 1
        return cells

    def _run_cell(self, cell: Cell, slot: Slot) -> None:
        spec, snapshot = self.spec, cell.snapshot
        path = self.opt.out / "logs" / f"service_{cell.name}.log"
        binary = str(self.opt.build_dir / "privdex")
        command = [binary, f"--snapshot={snapshot.path}", *spec.service_flags]
        with Service(
            self.processes, slot, command, self.service_env, path, self.opt.query_timeout_s
        ) as service:
            log(f"{cell.name}: ready on CPUs {slot.cpus[0]}-{slot.cpus[-1]}")
            self.processes.stopped.wait(spec.settle_seconds)
            for position, query in enumerate(cell.queries, start=1):
                times = []
                for run in range(1 - spec.warmup, spec.runs + 1):
                    ms = self._time_query(service, query, cell.name)
                    if run >= 1:
                        times.append(ms)
                        plan, arms = snapshot.plans[query.name], cell.members[query.name]
                        self._record(cell.seed, query, plan, arms, run, ms)
                if len(cell.queries) <= 100 or position % 100 == 0:
                    time_ms = f"{AGGREGATES[spec.aggregate](times):.0f} ms"
                    note = f" ({spec.aggregate} of {spec.runs} runs)" if spec.runs > 1 else ""
                    log(f"{cell.name}: {position}/{len(cell.queries)} {query.name} {time_ms}{note}")
        # This also catches a service that did not get its own queries, which two runs with the
        # same port base could cause.
        executions = spec.warmup + spec.runs
        planned = [snapshot.plans[q.name].digest for q in cell.queries for _ in range(executions)]
        if executed_plans(path.read_text(errors="replace")) != planned:
            raise RunError(f"{path}: the service did not execute the predicted plans")
        shared = {q.name: cell.members[q.name] for q in cell.queries}
        shared = {name: arms for name, arms in shared.items() if len(arms) > 1}
        memory = round(service.peak_memory_gb, 1)
        with self.lock:
            info = {"name": cell.name, "slot": slot.index, "peak_memory_gb": memory}
            self.services.append({**info, "shared": shared} if shared else info)
            snapshot.pending -= 1
            if snapshot.pending == 0:
                self._drop(snapshot)
        log(f"{cell.name}: {len(cell.queries)} queries done, peak memory {memory} GiB")

    def _time_query(self, service: Service, query: Query, cell: str) -> float:
        """Online time in ms as the gateway measures it: planning, MPC and decoding the result."""
        reply = service.ask(ROUTE_HINT + query.sql)
        if reply.get("status") != "ok":
            raise RunError(f"{cell}, {query.name}: {reply.get('code')}: {reply.get('message')}")
        if self.spec.expected:
            # Rows with equal sort keys may come back in any order.
            answer, truth = reply["result"]["rows"], self.spec.expected[query.name]
            if sorted(map(json.dumps, answer)) != sorted(map(json.dumps, truth)):
                raise RunError(f"{cell}, {query.name}: wrong answer {answer[:5]}, not {truth[:5]}")
        return float(reply["elapsed_ms"])

    def _record(
        self,
        seed: int,
        query: Query,
        plan: Plan,
        arms: list[str],
        run: int = 0,
        ms: float | None = None,
    ) -> None:
        """One line per arm; run 0 without a time is a predicted plan."""
        answer_ok = True if run and self.spec.expected else None
        end = (run, ms, plan.rows_read, plan.digest, answer_ok, "ok" if run else "planned")
        with self.lock:
            self.writer.add([Row(self.spec.workload, query.name, arm, seed, *end) for arm in arms])

    def _in_parallel(self, work: Callable[..., None], items: list) -> None:
        """work(item, slot) for all items, one item per slot at a time; the first error ends all."""

        def on_slot(item: object) -> None:
            slot = self.free_slots.get()
            try:
                work(item, slot)
            finally:
                self.free_slots.put(slot)

        with ThreadPoolExecutor(max_workers=len(self.opt.slots)) as pool:
            futures = [pool.submit(on_slot, item) for item in items]
            try:
                for future in wait(futures, return_when=FIRST_EXCEPTION).done:
                    future.result()
            except BaseException:
                pool.shutdown(wait=False, cancel_futures=True)
                self.processes.stop_all()
                raise
