#!/usr/bin/env python3
"""Tests of privdex_probe_dump on a small generated table with a hilbert and a
lex_composite index (no MPC).

They check that all scan planners start from the same key intervals, that the rows read
are ordered as expected (snap <= endpoint <= merge_all), that only split_all windows
overlap, and that the windows equal those privdex_plan_dump lowers for the same query.

Run: python3 tools/planner/test_probe_dump.py (PRIVDEX_BUILD_DIR selects the build tree)
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

BUILD = Path(os.environ.get("PRIVDEX_BUILD_DIR", Path(__file__).resolve().parents[2] / "build"))
COST = {"PRIVDEX_SORT_COST_RATIO": "2.8890", "PRIVDEX_COMPACT_COST_RATIO": "4.8500"}
KINDS = ("hilbert", "lex_composite")
POLICIES = ["snap", "endpoint", "merge_all", "split_all"]
# A box that decomposes into several key intervals under both linearizations.
BOX = ["--range=a:3:9", "--range=b:2:11"]
SQL = "SELECT SUM(v) FROM t WHERE a >= 3 AND a <= 9 AND b >= 2 AND b <= 11;\n"


def run(program: str, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    """Run one of the build tree's programs with only `env` as PRIVDEX_* settings."""
    base = {k: v for k, v in os.environ.items() if not k.startswith("PRIVDEX_")}
    return subprocess.run(
        [str(BUILD / program), *args], env={**base, **(env or {})}, capture_output=True, text=True
    )


def build_snapshots(root: Path) -> dict[str, Path]:
    """Write a 16 x 16 table and one indexed snapshot per kind."""
    # 40 rows per cell, but none for b >= 12 in even columns. Shape and epsilon are chosen so
    # that the scan planners differ (checked by test_policies_differ).
    rows = [
        (a, b, (7 * a + 3 * b + k) % 101)
        for a in range(16)
        for b in range(16)
        for k in range(40)
        if not (b >= 12 and a % 2 == 0)
    ]
    (root / "raw").mkdir()
    (root / "raw/t.tbl").write_text("a|b|v\n" + "".join(f"{a}|{b}|{v}\n" for a, b, v in rows))
    columns = [
        {"name": name, "type": "int32", "domain_min": 0, "domain_max": high}
        for name, high in (("a", 15), ("b", 15), ("v", 100))
    ]
    table = {"name": "t", "role": "fact", "path": "raw/t.tbl", "columns": columns}
    schema = root / "schema.json"
    schema.write_text(json.dumps({"delimiter": "|", "has_header": True, "tables": [table]}))
    base = root / "base"
    done = run(
        "privdex_mksnapshot",
        f"--schema={schema}",
        f"--input={root}",
        f"--output={base}",
        "--seed=11",
    )
    assert done.returncode == 0, done.stderr
    snapshots = {}
    for kind in KINDS:
        snapshots[kind] = root / kind
        shutil.copytree(base, snapshots[kind])
        index = {"kind": kind, "table": "t", "ordered_columns": ["a", "b"]}
        index |= {"ordered_bin_widths": [1, 1], "epsilon": 64.0, "delta": 1e-8}
        config = root / f"{kind}.json"
        config.write_text(json.dumps({"indexes": [index]}))
        done = run(
            "privdex_mkindex",
            f"--snapshot={snapshots[kind]}",
            f"--config={config}",
            "--seed=0xF1101",
        )
        assert done.returncode == 0, done.stderr
    return snapshots


class ProbeDumpTest(unittest.TestCase):
    """Two shared snapshots, one per index kind."""

    @classmethod
    def setUpClass(cls) -> None:
        """Build the snapshots."""
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.work = Path(directory.name)
        cls.snapshots = build_snapshots(cls.work)

    def probe(self, kind: str, *arguments: str) -> subprocess.CompletedProcess:
        """Run the program on the kind's only index; a later --aux replaces it."""
        manifest = json.loads((self.snapshots[kind] / "manifest.json").read_text())
        (index,) = manifest["auxiliary"]
        return run(
            "privdex_probe_dump",
            f"--snapshot={self.snapshots[kind]}",
            f"--aux={index['name']}",
            *arguments,
        )

    def policies(self, kind: str) -> dict[str, dict]:
        """The program's line for each scan planner on the query box."""
        done = self.probe(kind, *BOX)
        self.assertEqual(done.returncode, 0, done.stderr)
        header, *lines = [json.loads(line) for line in done.stdout.splitlines()]
        self.assertEqual(header["type"], "header")
        self.assertEqual([c["constrained"] for c in header["box"]], [True, True])
        self.assertEqual([line["policy"] for line in lines], POLICIES)
        return {line["policy"]: line for line in lines}

    def test_row_counts(self) -> None:
        """Same key intervals for all; rows read are ordered; only split_all may overlap."""
        for kind in KINDS:
            with self.subTest(kind=kind):
                rows = self.policies(kind)
                (intervals,) = {r["logical_intervals"] for r in rows.values()}
                self.assertGreater(intervals, 1)
                for policy, r in rows.items():
                    self.assertEqual(r["rows_read_sum"], sum(size for _, size in r["window_list"]))
                    self.assertLessEqual(r["windows"], intervals)
                    if policy != "split_all":
                        self.assertEqual(r["rows_read_union"], r["rows_read_sum"])
                read = {policy: r["rows_read_sum"] for policy, r in rows.items()}
                self.assertEqual(rows["merge_all"]["windows"], 1)
                self.assertGreater(rows["snap"]["windows"], 1)
                self.assertIs(rows["split_all"]["executable_in_mpc"], False)
                self.assertLessEqual(read["snap"], read["endpoint"])
                self.assertLessEqual(read["endpoint"], read["merge_all"])
                self.assertLessEqual(read["endpoint"], read["split_all"])

    def test_windows_equal_lowered_plan(self) -> None:
        """The three planners the service can run produce exactly these windows."""
        queries = self.work / "queries.sql"
        queries.write_text(SQL)
        for kind in KINDS:
            rows = self.policies(kind)
            for policy in ("snap", "endpoint", "merge_all"):
                with self.subTest(kind=kind, policy=policy):
                    done = run(
                        "privdex_plan_dump",
                        f"--snapshot={self.snapshots[kind]}",
                        f"--queries={queries}",
                        env={**COST, "PRIVDEX_SCAN_PLANNER": policy},
                    )
                    self.assertEqual(done.returncode, 0, done.stderr)
                    (gather,) = json.loads(done.stdout.splitlines()[1])["gather_steps"]
                    self.assertEqual(gather["windows"], rows[policy]["window_list"])

    def test_policies_differ(self) -> None:
        """The comparisons above only mean something if the planners do not coincide."""
        rows = [self.policies(kind) for kind in KINDS]
        for r in rows:
            self.assertGreater(r["merge_all"]["rows_read_sum"], r["snap"]["rows_read_sum"])
        self.assertTrue(
            any(r["endpoint"]["rows_read_sum"] > r["snap"]["rows_read_sum"] for r in rows)
        )
        self.assertTrue(
            any(r["split_all"]["rows_read_sum"] > r["split_all"]["rows_read_union"] for r in rows)
        )

    def test_usage_errors(self) -> None:
        """Bad arguments exit 1, as does a lex_composite box without its leading column."""
        bad_arguments = [
            [],
            ["--aux=no_such_index", *BOX],
            ["--bogus", *BOX],
            ["--range=v:0:5"],
            ["--range=a:0"],
            ["--range=a:0:x"],
            ["--range=a:0:5", "--range=a:1:2"],
        ]
        for arguments in bad_arguments:
            with self.subTest(arguments=arguments):
                self.assertEqual(self.probe("hilbert", *arguments).returncode, 1)
        self.assertEqual(self.probe("lex_composite", "--range=b:0:5").returncode, 1)
        self.assertEqual(self.probe("lex_composite", "--range=a:0:5").returncode, 0)


if __name__ == "__main__":
    unittest.main()
