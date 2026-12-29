#!/usr/bin/env python3
"""Compare PrivDex answers with plaintext SQLite answers on a small star schema.

For the base snapshot and for one snapshot per index kind, the script starts the
three-rank MPC service, sends every query of queries.sql over TCP and requires
exactly the rows SQLite returns. It also requires that the planner uses each
index for at least one query, so an unused index cannot pass unnoticed.
"""

from __future__ import annotations

import argparse
import json
import os
import random
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
REGIONS = ["EAST", "NORTH", "SOUTH", "WEST"]
KINDS = ["BOOK", "FOOD", "TOOL"]

# The test compares answers; the budget is chosen so that every index is used on these
# small tables.
BUDGET = {"epsilon": 32.0, "delta": 1e-8}
DESIGNS: dict[str, dict | None] = {
    "no index": None,
    "dp_range_tree": {"column": "s_day", "bin_width": 4},
    "hilbert": {"ordered_columns": ["s_day", "s_quantity"], "ordered_bin_widths": [12, 1]},
    "lex_composite": {"ordered_columns": ["s_customer", "s_day"], "ordered_bin_widths": [8, 12]},
    "special_index": {"column": "s_day", "bin_width": 4},
}

ENVIRONMENT = {
    **os.environ,
    "PRIVDEX_SORT_COST_RATIO": "2.8890",
    "PRIVDEX_COMPACT_COST_RATIO": "4.8500",
    # Large shared-memory messages fail in containers that restrict ptrace.
    "OMPI_MCA_btl_vader_single_copy_mechanism": "none",
}


def integer(name: str, low: int, high: int, key: bool = False) -> dict:
    """Schema entry of an integer column with its declared public domain."""
    column = {"name": name, "type": "int32", "domain_min": low, "domain_max": high}
    return {**column, "is_primary_key": True} if key else column


SCHEMA = {
    "customer": [
        integer("c_id", 1, 64, key=True),
        integer("c_tier", 1, 3),
        {"name": "c_region", "type": "string", "vocabulary": REGIONS},
    ],
    "item": [
        integer("i_id", 1, 32, key=True),
        {"name": "i_kind", "type": "string", "vocabulary": KINDS},
    ],
    "sales": [
        integer("s_id", 1, 4000, key=True),
        integer("s_customer", 1, 64),
        integer("s_item", 1, 32),
        integer("s_day", 0, 383),
        integer("s_quantity", 0, 31),
        integer("s_amount", 0, 1000),
    ],
}


def generate_tables() -> dict[str, list[tuple]]:
    """Deterministic rows for the three tables."""
    rng = random.Random(7)
    return {
        "customer": [(k, rng.randint(1, 3), rng.choice(REGIONS)) for k in range(1, 65)],
        "item": [(k, rng.choice(KINDS)) for k in range(1, 33)],
        "sales": [
            (
                k,
                rng.randint(1, 64),
                rng.randint(1, 32),
                rng.randint(0, 383),
                rng.randint(0, 9),
                rng.randint(0, 1000),
            )
            for k in range(1, 4001)
        ],
    }


def load_queries(path: Path) -> dict[str, str]:
    """Read the named statements of queries.sql."""
    queries: dict[str, str] = {}
    name = None
    for line in path.read_text().splitlines():
        if line.startswith("-- name:"):
            name = line.split(":", 1)[1].strip()
            queries[name] = ""
        elif name and line.strip() and not line.startswith("--"):
            queries[name] += line + "\n"
    return queries


def sqlite_answers(tables: dict[str, list[tuple]], queries: dict[str, str]) -> dict[str, list]:
    """Plaintext reference answers."""
    db = sqlite3.connect(":memory:")
    for table, columns in SCHEMA.items():
        db.execute(f"CREATE TABLE {table} ({', '.join(c['name'] for c in columns)})")
        marks = ", ".join("?" * len(columns))
        db.executemany(f"INSERT INTO {table} VALUES ({marks})", tables[table])
    return {name: [list(row) for row in db.execute(sql)] for name, sql in queries.items()}


def run(command: list[str | Path]) -> str:
    """Run a tool and return its stdout; fail with its output on any error."""
    argv = [str(part) for part in command]
    done = subprocess.run(argv, env=ENVIRONMENT, capture_output=True, text=True)
    if done.returncode != 0:
        raise SystemExit(f"{argv[0]} exited with {done.returncode}\n{done.stdout}{done.stderr}")
    return done.stdout


def build_snapshot(build_dir: Path, work: Path, tables: dict[str, list[tuple]]) -> Path:
    """Write the raw tables and the schema, and secret-share them."""
    raw = work / "raw"
    raw.mkdir(parents=True)
    specs = []
    for table, columns in SCHEMA.items():
        lines = ["|".join(c["name"] for c in columns)]
        lines += ["|".join(map(str, row)) for row in tables[table]]
        (raw / f"{table}.tbl").write_text("\n".join(lines) + "\n")
        role = "fact" if table == "sales" else "dimension"
        specs.append({"name": table, "role": role, "path": f"raw/{table}.tbl", "columns": columns})
    schema = work / "schema.json"
    schema.write_text(json.dumps({"delimiter": "|", "has_header": True, "tables": specs}, indent=2))
    snapshot = work / "snapshot"
    run(
        [
            build_dir / "privdex_mksnapshot",
            f"--schema={schema}",
            f"--input={work}",
            f"--output={snapshot}",
            "--seed=12345",
        ]
    )
    return snapshot


def add_index(build_dir: Path, base: Path, work: Path, kind: str, design: dict) -> Path:
    """Copy the base snapshot and build one private index on the sales table in it."""
    snapshot = work / f"snapshot_{kind}"
    shutil.copytree(base, snapshot)
    config = work / f"{kind}.json"
    config.write_text(
        json.dumps({"indexes": [{"kind": kind, "table": "sales", **design, **BUDGET}]}, indent=2)
    )
    run([build_dir / "privdex_mkindex", f"--snapshot={snapshot}", f"--config={config}", "--seed=1"])
    return snapshot


def queries_using_index(build_dir: Path, snapshot: Path, queries: dict[str, str]) -> set[str]:
    """Names of the queries whose lowered plan reads through the index."""
    path = snapshot.parent / "queries.sql"
    path.write_text("".join(queries.values()))
    plans = run([build_dir / "privdex_plan_dump", f"--snapshot={snapshot}", f"--queries={path}"])
    lines = [json.loads(line) for line in plans.splitlines()]
    entries = [line for line in lines if line["type"] != "header"]
    return {name for name, entry in zip(queries, entries, strict=True) if entry["gather_steps"]}


class Service:
    """The three MPC processes on one snapshot, and a TCP connection to the gateway."""

    def __init__(self, build_dir: Path, snapshot: Path, log: Path, bmt_method: str) -> None:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        command = ["mpirun", "-np", "3", "--oversubscribe", "--bind-to", "none"]
        command += [str(build_dir / "privdex"), f"--snapshot={snapshot}", f"--port={port}"]
        command += [f"--bmt_method={bmt_method}", "--orq_sort=quicksort"]
        command += ["--disable_multi_thread=true"]
        self.log = log
        with log.open("w") as out:
            self.process = subprocess.Popen(
                command, env=ENVIRONMENT, stdout=out, stderr=subprocess.STDOUT
            )
        deadline = time.monotonic() + 120
        while True:
            try:
                self.connection = socket.create_connection(("127.0.0.1", port), timeout=300)
                return
            except OSError:
                if self.process.poll() is not None or time.monotonic() > deadline:
                    self.process.kill()
                    raise SystemExit(f"the service did not start:\n{log.read_text()}") from None
                time.sleep(0.1)

    def query(self, sql: str) -> dict:
        """Send one statement (4-byte length prefix) and return the JSON answer."""
        self._send(sql)
        (size,) = struct.unpack("!I", self._receive(4))
        return json.loads(self._receive(size))

    def stop(self) -> None:
        """Ask the service to exit and require a clean exit."""
        self._send("exit")
        self.connection.close()
        if self.process.wait(timeout=60) != 0:
            raise SystemExit(f"the service exited with an error:\n{self.log.read_text()}")

    def _send(self, text: str) -> None:
        payload = text.encode()
        self.connection.sendall(struct.pack("!I", len(payload)) + payload)

    def _receive(self, size: int) -> bytes:
        data = b""
        while len(data) < size:
            chunk = self.connection.recv(size - len(data))
            if not chunk:
                raise SystemExit(f"the service closed the connection:\n{self.log.read_text()}")
            data += chunk
        return data


def main() -> int:
    """Run every design; exit 1 if any answer differs or an index is never used."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=REPO_ROOT / "build")
    parser.add_argument("--keep", type=Path, help="keep data, snapshots and logs in this folder")
    parser.add_argument(
        "--bmt-method",
        choices=("bmt_fixed", "bmt_jit"),
        default="bmt_fixed",
        help="fixed multiplication triples as in the experiments (fast), "
        "or triples generated by oblivious transfer (slower)",
    )
    args = parser.parse_args()
    build_dir = args.build_dir.resolve()

    tables = generate_tables()
    queries = load_queries(HERE / "queries.sql")
    expected = sqlite_answers(tables, queries)
    failures = 0
    with tempfile.TemporaryDirectory(prefix="privdex_e2e_") as temporary:
        work = args.keep.resolve() if args.keep else Path(temporary)
        base = build_snapshot(build_dir, work, tables)
        for kind, design in DESIGNS.items():
            if design is None:
                snapshot, indexed = base, set()
            else:
                snapshot = add_index(build_dir, base, work, kind, design)
                indexed = queries_using_index(build_dir, snapshot, queries)
                if not indexed:
                    print(f"FAIL {kind}: no query uses the index")
                    failures += 1
            log = work / f"service_{kind.replace(' ', '_')}.log"
            service = Service(build_dir, snapshot, log, args.bmt_method)
            wrong = 0
            for name, sql in queries.items():
                answer = service.query(sql)
                rows = answer.get("result", {}).get("rows")
                if answer.get("status") != "ok" or rows != expected[name]:
                    wrong += 1
                    print(f"FAIL {kind}, {name}\n  expected {expected[name]}\n  received {answer}")
            service.stop()
            failures += wrong
            print(
                f"{kind:<14} {len(queries) - wrong}/{len(queries)} answers equal SQLite's; "
                f"index used by {len(indexed)}: {', '.join(sorted(indexed)) or '-'}"
            )
    print("PASS" if failures == 0 else f"FAIL ({failures})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
