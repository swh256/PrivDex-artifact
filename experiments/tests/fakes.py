"""Stand-ins for the binaries and for mpirun, so that the harness is tested without MPC.

`python3 fakes.py <tool> <arguments>` plays one program. `install` writes small launchers for all
of them into a directory. FAKE_FAULT, set by a test, makes one of them misbehave.
"""

from __future__ import annotations

import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

from privdex_exp.plans import fnv64

TOOLS = ("privdex", "privdex_mksnapshot", "privdex_mkindex", "privdex_advisor", "privdex_plan_dump")


def install(directory: Path) -> None:
    """Create executable launchers for the tools and for mpirun."""
    directory.mkdir(parents=True, exist_ok=True)
    harness = Path(__file__).resolve().parents[1]
    for name in (*TOOLS, "mpirun"):
        launcher = directory / name
        launcher.write_text(
            f'#!/bin/sh\nPYTHONPATH="{harness}" exec "{sys.executable}" "{__file__}" {name} "$@"\n'
        )
        launcher.chmod(0o755)


def plan_text(sql: str, snapshot: Path) -> str:
    """A plan that depends on the statement and on the index configuration of the snapshot."""
    index = snapshot / "index.json"
    kind = json.loads(index.read_text())["indexes"][0]["kind"] if index.exists() else "none"
    return f"LoweredPlan (1 steps)\n  [0] {kind} {sql}\n"


def serve(options: dict[str, str]) -> None:
    """The gateway: answers `select <number>` with that number after a few milliseconds."""
    fault = os.environ.get("FAKE_FAULT", "")
    if fault == "crash":
        raise SystemExit("fake service: crash at start-up")
    server = socket.create_server(("127.0.0.1", int(options["port"])))
    client, _ = server.accept()
    while header := client.recv(4, socket.MSG_WAITALL):
        sql = client.recv(struct.unpack("!I", header)[0], socket.MSG_WAITALL).decode()
        if sql == "exit":
            return
        sql = sql.removeprefix("/*+ privdex:route=orq */ ")
        reply: dict = {"status": "error", "code": "PARSE", "message": "parse error"}
        if sql.startswith("select"):
            planned = sql + " otherwise" if fault == "plan" else sql
            text = plan_text(planned, Path(options["snapshot"]))
            print(f"[planner] lowered plan:\n{text}", end="", file=sys.stderr, flush=True)
            if fault == "hang":  # and take a second to end, as ranks with much memory do
                signal.signal(signal.SIGTERM, lambda *_: (time.sleep(1), os._exit(1)))
                time.sleep(60)
            if fault == "die":
                raise SystemExit("fake service: died")
            answer = int(sql.split()[1]) + (fault == "wrong")
            reply = {"status": "ok", "result": {"rows": [[answer]]}, "elapsed_ms": 7}
        data = json.dumps(reply).encode()
        client.sendall(struct.pack("!I", len(data)) + data)


def main(tool: str, arguments: list[str]) -> None:
    """Play one program."""
    if tool == "mpirun":
        if arguments == ["--version"]:
            print("fake MPI 1.0")
            return
        start = next(i for i, a in enumerate(arguments) if a.endswith("/privdex"))
        raise SystemExit(subprocess.call(arguments[start:]))
    assert not {"PRIVDEX_SCAN_PLANNER", "MALLOC_ARENA_MAX"} & set(os.environ)
    options = dict(a.removeprefix("--").split("=", 1) for a in arguments if "=" in a)
    if tool == "privdex":
        serve(options)
    elif tool == "privdex_mksnapshot":
        Path(options["output"]).mkdir()
    elif tool == "privdex_mkindex":
        shutil.copy(options["config"], Path(options["snapshot"]) / "index.json")
    elif tool == "privdex_advisor":
        index = {"kind": "chosen", "seed": int(options["insecure_seeded_rng"])}
        indexes = [] if os.environ.get("FAKE_FAULT") == "no index" else [index]
        Path(options["output"]).write_text(json.dumps({"indexes": indexes}))
    elif tool == "privdex_plan_dump":
        assert os.environ["PRIVDEX_SORT_COST_RATIO"] == "2.889"
        print(json.dumps({"type": "header"}))
        for sql in Path(options["queries"]).read_text().split(";\n")[:-1]:
            text = plan_text(sql, Path(options["snapshot"]))
            steps = [] if "none" in text else [{"rows": 5}, {"rows": 6}]
            record = {"type": "query", "status": "ok", "gather_steps": steps}
            if os.environ.get("FAKE_FAULT") == "no plan" and sql == "select 4":
                record |= {"status": "error", "error": "unknown table"}
            print(json.dumps({**record, "steps_fnv64": fnv64(text)}))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:])
