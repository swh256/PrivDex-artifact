#!/usr/bin/env python3
"""Tests of privdex_plan_dump on the snapshot of privdex_mkfixture (no indexes, no MPC).

They cover what the experiment harness relies on: positional query names, one JSON line
per statement even for a failing one, JSON only on stdout, per-step charges that add up
to the plan price, and exit code 2 for a missing or invalid planner configuration.

Run: python3 tools/planner/test_plan_dump.py (PRIVDEX_BUILD_DIR selects the build tree)
"""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

BUILD = Path(os.environ.get("PRIVDEX_BUILD_DIR", Path(__file__).resolve().parents[2] / "build"))
COST = {"PRIVDEX_SORT_COST_RATIO": "2.8890", "PRIVDEX_COMPACT_COST_RATIO": "4.8500"}

SQL = """-- header comment; with a semicolon
SELECT COUNT(*) FROM orders WHERE o_quantity < 3;
SELECT SUM(o_quantity)
  FROM orders;  -- trailing comment
SELECT no_such_column FROM orders;
SELECT COUNT(*) FROM customers WHERE c_nation_id = 1; SELECT COUNT(*) FROM orders;
"""


class PlanDumpTest(unittest.TestCase):
    """One shared fixture snapshot; every test runs the program on it."""

    @classmethod
    def setUpClass(cls) -> None:
        """Write the fixture snapshot."""
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.work = Path(directory.name)
        cls.snapshot = cls.work / "snapshot"
        subprocess.run(
            [BUILD / "privdex_mkfixture", f"--output={cls.snapshot}"],
            check=True,
            capture_output=True,
        )

    def dump(self, sql: str, env: dict[str, str], *args: str) -> subprocess.CompletedProcess:
        """Run the program on the given statements with only `env` as PRIVDEX_* settings."""
        queries = self.work / "queries.sql"
        queries.write_text(sql)
        base = {k: v for k, v in os.environ.items() if not k.startswith("PRIVDEX_")}
        return subprocess.run(
            [
                BUILD / "privdex_plan_dump",
                f"--snapshot={self.snapshot}",
                f"--queries={queries}",
                *args,
            ],
            env={**base, **env},
            capture_output=True,
            text=True,
        )

    def test_one_line_per_statement(self) -> None:
        """Names are positional, a failing statement gets a line, charges sum to the price."""
        done = self.dump(SQL, COST)
        self.assertEqual(done.returncode, 0, done.stderr)
        header, *queries = [json.loads(line) for line in done.stdout.splitlines()]
        self.assertEqual((header["type"], header["n_queries"]), ("header", 5))
        self.assertEqual(header["cost_model"]["c_q"], 2.889)
        self.assertEqual(header["cost_model"]["c_compact"], 4.85)
        self.assertEqual(header["env"], COST)
        self.assertEqual([q["query"] for q in queries], [f"query_{i}" for i in range(1, 6)])
        self.assertEqual([q["status"] for q in queries], ["ok", "ok", "error", "ok", "ok"])
        self.assertTrue(queries[2]["error_code"])
        for query in (q for q in queries if q["status"] == "ok"):
            self.assertEqual((query["route"], query["sites"]), ("orq", 0))
            self.assertEqual(query["price_check"], "no_sites")
            self.assertEqual(len(query["steps_fnv64"]), 16)
            self.assertEqual(query["step_price_check"], "match")
            total = 0.0  # Added in step order like the program; sum() rounds differently.
            for step in query["step_prices"]:
                self.assertIn(step["class"], ("row", "sort", "compact", "pair"))
                total += step["charge"]
            self.assertEqual(total, query["price"])

    def test_only_selects_by_name(self) -> None:
        """--only keeps the positional name, --dump-dir writes the plan text."""
        done = self.dump(SQL, COST, "--only=query_4", f"--dump-dir={self.work}/plans")
        self.assertEqual(done.returncode, 0, done.stderr)
        names = [json.loads(line).get("query") for line in done.stdout.splitlines()]
        self.assertEqual(names[1:], ["query_4"])
        plan = (self.work / "plans/query_4.plan.txt").read_text()
        self.assertTrue(plan.startswith("LoweredPlan ("))
        self.assertEqual(self.dump(SQL, COST, "--only=query_9").returncode, 1)

    def test_configuration_errors(self) -> None:
        """Missing or invalid planner settings end with exit code 2."""
        bad_settings = [
            {},
            {**COST, "PRIVDEX_SORT_COST_RATIO": "abc"},
            {**COST, "PRIVDEX_EXECUTION_ROUTE": "base"},
            {**COST, "PRIVDEX_SCAN_PLANNER": "split_all"},
            {**COST, "PRIVDEX_SCAN_PLANNER": "Snap"},
            {**COST, "PRIVDEX_SCAN_PLANNER": "merge-all"},
        ]
        for env in bad_settings:
            with self.subTest(env=env):
                self.assertEqual(self.dump(SQL, env).returncode, 2)
        self.assertEqual(self.dump("SELECT COUNT(*) FROM orders", COST).returncode, 1)

    def test_accepted_settings(self) -> None:
        """The scan planner is echoed; the compiled constants need an explicit flag."""
        done = self.dump(SQL, {**COST, "PRIVDEX_SCAN_PLANNER": "merge_all"})
        self.assertEqual(done.returncode, 0, done.stderr)
        header = json.loads(done.stdout.splitlines()[0])
        self.assertEqual(header["env"]["PRIVDEX_SCAN_PLANNER"], "merge_all")
        done = self.dump(SQL, {}, "--allow-compiled-cost-defaults")
        self.assertEqual(done.returncode, 0, done.stderr)
        model = json.loads(done.stdout.splitlines()[0])["cost_model"]
        self.assertEqual(
            (model["c_q_source"], model["c_q"], model["c_compact"]), ("compiled", 4.3, 41.0)
        )


if __name__ == "__main__":
    unittest.main()
