"""CPU and port planning, clean-up of processes, plan hashes."""

from __future__ import annotations

import os
import socket
import sys
from pathlib import Path

import pytest
from privdex_exp.plans import executed_plans, fnv64
from privdex_exp.service import (
    Processes,
    RunError,
    plan_slots,
    port_is_free,
    session_pids,
)


def test_slots_are_disjoint() -> None:
    slots = plan_slots(tuple(range(64, 74)), 3, None, 9200)
    assert [slot.port for slot in slots] == [9200, 9201, 9202]
    assert [slot.cpus for slot in slots] == [(64, 65, 66), (67, 68, 69), (70, 71, 72)]


@pytest.mark.parametrize(
    ("cpus", "jobs", "share", "port"),
    [(8, 0, None, 9200), (8, 3, None, 9200), (8, 2, 5, 9200), (8, 1, 2, 9200), (8, 2, 4, 65535)],
)
def test_impossible_requests(cpus: int, jobs: int, share: int | None, port: int) -> None:
    with pytest.raises(RunError):
        plan_slots(tuple(range(cpus)), jobs, share, port)


def test_plans_need_one_cpu_per_job() -> None:
    assert [slot.cpus for slot in plan_slots((4, 5, 6), 3, None, 9200, True)] == [(4,), (5,), (6,)]
    with pytest.raises(RunError, match="at least 1 per job"):
        plan_slots((4, 5), 3, None, 9200, plan_only=True)


def test_busy_port_is_seen() -> None:
    with socket.create_server(("127.0.0.1", 0), reuse_port=True) as server:
        port = server.getsockname()[1]
        assert not port_is_free(port)
    assert port_is_free(port)


def test_whole_session_is_stopped(tmp_path: Path) -> None:
    """A child in a process group of its own, as an MPI rank is, must not survive."""
    script = "import os,subprocess,time; os.setpgid(0, 0) if os.getsid(0) != os.getpid() else 0;"
    child = f"{script} time.sleep(60)"
    parent = f"{script} subprocess.Popen([{sys.executable!r}, '-c', {child!r}]); time.sleep(60)"
    processes = Processes()
    proc = processes.start([sys.executable, "-c", parent], dict(os.environ), tmp_path / "log")
    while len(session_pids(proc.pid)) < 2:
        assert proc.poll() is None
    processes.stop_all()
    assert session_pids(proc.pid) == []
    with pytest.raises(RunError):
        processes.start(["true"], {}, tmp_path / "log")


def test_failing_tool_shows_its_log(tmp_path: Path) -> None:
    with pytest.raises(RunError, match="code 3.*\n.*no such column"):
        command = ["/bin/sh", "-c", "echo no such column; exit 3"]
        Processes().run(command, dict(os.environ), tmp_path / "log")


def test_plan_hashes_of_a_log() -> None:
    assert fnv64("") == "cbf29ce484222325" and fnv64("a") == "af63dc4c8601ec8c"
    steps = "LoweredPlan (1 steps)\n  [0] Scan\n"
    mark = "[planner] auxiliary x APPLIED: y\n[planner] lowered plan:\n"
    log = (
        f"[server 0] ready\n{mark}{steps}  auxiliary rewrites:\n    why\n{mark}{steps}[gateway] x\n"
    )
    assert executed_plans(log) == [fnv64(steps)] * 2
