"""Makes the harness importable and provides a small experiment that runs on the fakes."""

from __future__ import annotations

import json
import os
import socket
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent)]

import fakes  # noqa: E402
import run  # noqa: E402

CPUS = len(os.sched_getaffinity(0))
# Two services side by side; a small machine runs the same tests with one service at a time.
PARALLEL = ["--jobs", "2", "--cpus-per-service", "3"] if CPUS >= 6 else []


def free_ports(count: int) -> int:
    """First of `count` consecutive free ports, in a region that depends on the process, because
    two test runs may be active on one machine."""
    for base in range(21000 + os.getpid() % 1000 * 10, 32000, count):
        try:
            for port in range(base, base + count):
                socket.create_server(("127.0.0.1", port)).close()
        except OSError:
            continue
        return base
    raise RuntimeError("no free ports")


class Experiment:
    """A spec with three statements and three arms, plus the command line that runs it."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.build = root / "build"
        (root / "data" / "toy").mkdir(parents=True)
        (root / "data" / "toy" / "t.tbl").write_text("1\n")
        schema = {"tables": [{"name": "t", "path": "t.tbl"}]}
        (root / "data" / "toy" / "schema.json").write_text(json.dumps(schema))
        (root / "toy.sql").write_text("-- name: Q6\nselect 3;\nselect 4;\nselect 5;\n")
        (root / "answers.json").write_text("[3, 4, 5]")
        costs = {"c_pair": 0.5, "c_row": 1.0, "c_q": 2.889, "c_compact": 4.85}
        (root / "params.json").write_text(json.dumps({"cost_model": costs}))
        for seed in (1, 2):
            config = {"indexes": [{"kind": "fixed", "seed": seed}]}
            (root / f"fixed_s{seed}.json").write_text(json.dumps(config))
        self.spec = {
            "workload": "toy",
            "dataset": "toy",
            "queries": "toy.sql",
            "expected": "answers.json",
            "seeds": [1, 2],
            "arms": [
                {"name": "ORQ", "index": None},
                {"name": "Fixed", "index": "fixed_s{seed}.json"},
                {"name": "PrivDex", "index": {"advisor": "params.json"}},
            ],
            "runs": 2,
            "warmup": 1,
        }

    def write_spec(self, **changes: object) -> Path:
        """The spec file, with some keys replaced or, for None, left out."""
        doc = {k: v for k, v in {**self.spec, **changes}.items() if v is not None}
        path = self.root / "spec.json"
        path.write_text(json.dumps(doc))
        return path

    def arguments(self, *more: str, out: str = "out", **changes: object) -> list[str]:
        """Command line of run.py for the (changed) spec."""
        if CPUS < 3:
            pytest.skip("a service needs 3 CPUs")
        command = [str(self.write_spec(**changes)), "--out", str(self.root / out)]
        command += ["--build-dir", str(self.build), "--data-dir", str(self.root / "data")]
        return [*command, "--port-base", str(free_ports(4)), *more]

    def run(self, *more: str, **changes: object) -> int:
        """Exit code of run.py on the (changed) spec."""
        return run.main(self.arguments(*more, **changes))


@pytest.fixture
def experiment(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Experiment:
    """An experiment whose binaries and mpirun are fakes."""
    toy = Experiment(tmp_path)
    fakes.install(toy.build)
    path = f"{toy.build}:/usr/local/bin:/usr/bin:/bin"
    monkeypatch.setenv("PATH", path)
    for name in ("PRIVDEX_SCAN_PLANNER", "MALLOC_ARENA_MAX"):
        monkeypatch.setenv(name, "left over in the shell")
    return toy
