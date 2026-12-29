"""run.py from end to end on fake binaries: normal runs, sharing, and every failure path."""

from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

import pytest
from conftest import PARALLEL
from privdex_exp.results import load_results

HARNESS = Path(__file__).resolve().parents[1]


def leftovers(root: Path) -> list[str]:
    """Command lines of processes that still work on a test directory."""
    found = []
    for path in Path("/proc").glob("[0-9]*/cmdline"):
        try:
            text = path.read_bytes().replace(b"\0", b" ").decode()
        except OSError:
            continue
        if str(root) in text and path.parent.name != str(os.getpid()):
            found.append(text)
    return found


def test_complete_run(experiment, capsys) -> None:
    assert experiment.run(*PARALLEL) == 0
    printed = capsys.readouterr().out
    assert "ignored settings of the shell: MALLOC_ARENA_MAX, PRIVDEX_SCAN_PLANNER" in printed
    assert "ORQ_s1: 1/3 Q6 7 ms (mean of 2 runs)" in printed
    out = experiment.root / "out"
    rows = load_results([out / "results.csv"])
    assert len(rows) == 3 * 2 * 3 * 2  # arms, seeds, queries, runs
    assert all(r.online_ms == 7 and r.answer_ok and r.status == "ok" for r in rows)
    assert {r.query for r in rows} == {"Q6", "q2", "q3"} and {r.run for r in rows} == {1, 2}
    assert {r.rows_read for r in rows if r.arm == "ORQ"} == {None}
    assert {r.rows_read for r in rows if r.arm != "ORQ"} == {11}
    assert sorted(p.name for p in (out / "designs").iterdir()) == [
        "Fixed_s1.json",
        "Fixed_s2.json",
        "PrivDex_s1.json",
        "PrivDex_s2.json",
    ]
    chosen = json.loads((out / "designs" / "PrivDex_s2.json").read_text())
    assert chosen["indexes"][0]["seed"] == 0xF1102
    assert not (out / "snapshots").exists()
    info = json.loads((out / "run.json").read_text())
    assert info["complete"] and len(info["services"]) == 6 and info["queries"] == "Q6 q2 q3"
    assert (
        info["environment"].items()
        >= {
            "OMPI_MCA_btl_vader_single_copy_mechanism": "none",
            "PRIVDEX_COMPACT_COST_RATIO": "4.85",
            "PRIVDEX_DUMP_PLAN": "1",
            "PRIVDEX_SORT_COST_RATIO": "2.889",
        }.items()
    )


def test_selection_isolation_and_cache(experiment) -> None:
    cache = str(experiment.root / "cache")
    options = ("--arms", "PrivDex", "--seeds", "2", "--queries", "1,3", "--cache-dir", cache)
    assert experiment.run(*options, "--keep-snapshots", out="a", isolate=True) == 0
    rows = load_results([experiment.root / "a" / "results.csv"])
    assert {(r.arm, r.seed) for r in rows} == {("PrivDex", 2)}
    logs = sorted(p.name for p in (experiment.root / "a" / "logs").glob("service_*"))
    assert logs == ["service_PrivDex_s2_Q6.log", "service_PrivDex_s2_q3.log"]
    assert (experiment.root / "a" / "snapshots" / "PrivDex_s2" / "index.json").exists()
    assert experiment.run(*options, out="b") == 0
    assert not list((experiment.root / "b" / "logs").glob("advisor*"))
    assert not list((experiment.root / "b" / "logs").glob("base*"))


def test_the_command_line_replaces_the_selection_of_the_spec(experiment) -> None:
    assert experiment.run("--plan-only", out="a", select="Q6,q3") == 0
    assert experiment.run("--plan-only", "--queries", "q2", out="b", select="Q6,q3") == 0
    found = [load_results([experiment.root / out / "results.csv"]) for out in ("a", "b")]
    assert [{r.query for r in rows} for rows in found] == [{"Q6", "q3"}, {"q2"}]


def test_plan_only_starts_no_service(experiment) -> None:
    (experiment.build / "mpirun").unlink()
    assert experiment.run("--plan-only") == 0
    rows = load_results([experiment.root / "out" / "results.csv"])
    assert len(rows) == 3 * 2 * 3
    assert all(
        (r.run, r.online_ms, r.answer_ok, r.status) == (0, None, None, "planned") for r in rows
    )


def test_identical_plans_are_timed_once(experiment) -> None:
    arms = [
        {"name": "ORQ", "index": None},
        {"name": "Same", "index": None},
        {"name": "Fixed", "index": "fixed_s{seed}.json"},
    ]
    assert experiment.run("--seeds", "2", arms=arms, share_identical_plans=True) == 0
    out = experiment.root / "out"
    rows = load_results([out / "results.csv"])
    assert len(rows) == 3 * 3 * 2
    services = json.loads((out / "run.json").read_text())["services"]
    # Seed 2 starts with the second arm, which is therefore the one that is timed.
    assert {s["name"] for s in services} == {"Same_s2", "Fixed_s2"}
    shared = next(s["shared"] for s in services if s["name"] == "Same_s2")
    assert shared["Q6"] == ["Same", "ORQ"]


@pytest.mark.parametrize(
    ("fault", "message"),
    [
        ("wrong", "wrong answer"),
        ("die", "lost the service"),
        ("crash", "ended during start-up"),
        ("plan", "did not execute the predicted plans"),
        ("hang", "no answer in 1 s"),
        ("no plan", "q2 has no plan: unknown table"),
    ],
)
def test_faults_fail_the_run(experiment, monkeypatch, capsys, fault: str, message: str) -> None:
    monkeypatch.setenv("FAKE_FAULT", fault)
    assert experiment.run(*PARALLEL, "--query-timeout", "1") == 1
    assert message in capsys.readouterr().err
    out = experiment.root / "out"
    assert not (out / "results.csv").exists() and (out / "results.partial.csv").exists()
    assert json.loads((out / "run.json").read_text())["complete"] is False
    assert not (out / "snapshots").exists()
    assert leftovers(experiment.root) == []


def test_advisor_without_an_index_is_reported(experiment, monkeypatch, capsys) -> None:
    monkeypatch.setenv("FAKE_FAULT", "no index")
    assert experiment.run("--plan-only", "--seeds", "1") == 0
    assert "PrivDex_s1: no index in the design" in capsys.readouterr().out
    rows = load_results([experiment.root / "out" / "results.csv"])
    assert {r.rows_read for r in rows if r.arm == "PrivDex"} == {None}


def test_refused_before_anything_runs(experiment, capsys) -> None:
    def refused(message: str, *arguments: str, **changes: object) -> None:
        assert experiment.run(*arguments, **changes) == 1
        assert message in capsys.readouterr().err
        assert not (experiment.root / "out").exists()

    refused("not in", "--arms", "ORQ,Oracle")
    refused("--seeds", "--seeds", "0xF1101")
    refused("fixed_s3.json not found", "--seeds", "3")
    refused("no query named", "--queries", "q9")
    refused("may not use CPUs", "--cpu-list", "100000")
    refused("available", "--jobs", "2", "--cpus-per-service", "100000")
    refused("schema.json not found: see data/README.md", dataset="missing")
    (experiment.root / "data" / "toy" / "t.tbl").unlink()
    refused("t.tbl not found: see data/README.md")
    (experiment.build / "privdex").unlink()
    refused("no privdex:")


def test_output_directory_must_be_new(experiment, capsys) -> None:
    (experiment.root / "out").mkdir()
    (experiment.root / "out" / "old").touch()
    assert experiment.run() == 1
    assert "not empty" in capsys.readouterr().err


def test_busy_port_is_refused(experiment, capsys) -> None:
    with socket.create_server(("127.0.0.1", 0), reuse_port=True) as server:
        assert experiment.run("--port-base", str(server.getsockname()[1])) == 1
    assert "is in use" in capsys.readouterr().err


def start(experiment, *prefix: str, **changes: object) -> subprocess.Popen:
    """run.py as a process of its own, returned once its first services are at work."""
    command = [*prefix, sys.executable, str(HARNESS / "run.py")]
    (experiment.root / "tmp").mkdir()
    run = subprocess.Popen(
        [*command, *experiment.arguments(*PARALLEL, **changes)],
        env={**os.environ, "TMPDIR": str(experiment.root / "tmp")},
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        preexec_fn=lambda: signal.signal(signal.SIGHUP, signal.SIG_DFL),
    )
    first = ["ORQ", "Fixed"] if PARALLEL else ["ORQ"]
    logs = [experiment.root / "out" / "logs" / f"service_{arm}_s1.log" for arm in first]
    deadline = time.monotonic() + 30
    while not all(log.exists() and "lowered plan" in log.read_text() for log in logs):
        assert time.monotonic() < deadline and run.poll() is None
        time.sleep(0.05)
    return run


@pytest.mark.parametrize(
    "signals", ["INT", "TERM", "HUP", "INT INT", "INT INT INT INT INT", "HUP TERM"]
)
def test_interrupt_stops_everything(experiment, monkeypatch, signals: str) -> None:
    """Also when more signals arrive while the services, which need a second to end, are stopped."""
    monkeypatch.setenv("FAKE_FAULT", "hang")
    run = start(experiment)
    for name in signals.split():
        run.send_signal(signal.Signals[f"SIG{name}"])
        time.sleep(0.3)
    assert "interrupted" in run.communicate(timeout=30)[1] and run.returncode == 130
    assert leftovers(experiment.root) == []
    assert not list((experiment.root / "tmp").iterdir())
    assert not (experiment.root / "out" / "snapshots").exists()
    assert not (experiment.root / "out" / "results.csv").exists()


def test_nohup_run_survives_its_terminal(experiment) -> None:
    run = start(experiment, "nohup", settle_seconds=0.5)
    run.send_signal(signal.SIGHUP)
    run.communicate(timeout=60)
    assert run.returncode == 0 and (experiment.root / "out" / "results.csv").exists()
