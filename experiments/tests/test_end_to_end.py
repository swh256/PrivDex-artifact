"""A real run on a tiny random table: snapshot, advisor, indexes, three MPC ranks, true answers.

Needs the built system, Open MPI and 3 CPUs, and is skipped without them. BUILD_DIR names another
build directory than build/.
"""

from __future__ import annotations

import json
import os
import random
import shutil
from pathlib import Path

import pytest
import run
from conftest import CPUS, free_ports
from privdex_exp.results import load_results

BUILD = Path(os.environ.get("BUILD_DIR", Path(__file__).resolve().parents[2] / "build")).resolve()
ROWS, DOMAIN = 4096, 1000
BOXES = [(100, 180, 0, 999), (400, 650, 300, 420), (0, 999, 990, 999)]


@pytest.mark.skipif(not (BUILD / "privdex").exists(), reason=f"no build in {BUILD}")
@pytest.mark.skipif(not shutil.which("mpirun"), reason="Open MPI is not installed")
@pytest.mark.skipif(CPUS < 3, reason="a service needs 3 CPUs")
def test_tiny_dataset(tmp_path: Path) -> None:
    rng = random.Random(1)
    table = [(i, rng.randrange(DOMAIN), rng.randrange(DOMAIN)) for i in range(ROWS)]
    data = tmp_path / "data" / "tiny"
    data.mkdir(parents=True)
    (data / "points.tbl").write_text("".join(f"{i}|{a}|{b}\n" for i, a, b in table))
    columns = [
        {"name": name, "type": "int32", "domain_min": 0, "domain_max": size - 1}
        for name, size in (("id", ROWS), ("a", DOMAIN), ("b", DOMAIN))
    ]
    points = {"name": "points", "role": "fact", "path": "points.tbl", "columns": columns}
    schema = {"benchmark": "tiny", "delimiter": "|", "has_header": False, "tables": [points]}
    (data / "schema.json").write_text(json.dumps(schema))

    where = "select count(*) from points where a >= {} and a <= {} and b >= {} and b <= {};\n"
    (tmp_path / "tiny.sql").write_text("".join(where.format(*box) for box in BOXES))
    answers = [sum(p <= a <= q and r <= b <= s for _, a, b in table) for p, q, r, s in BOXES]
    (tmp_path / "answers.json").write_text(json.dumps(answers))
    entry = {"table": "points", "epsilon": 2.0, "delta": 1e-8}
    idx1 = {**entry, "kind": "dp_range_tree", "column": "a", "bin_width": 40}
    idx2 = {**entry, "kind": "hilbert", "ordered_columns": ["a", "b"]}
    idx2["ordered_bin_widths"] = [125, 125]
    for name, index in (("idx1", idx1), ("idx2", idx2)):
        (tmp_path / f"{name}.json").write_text(json.dumps({"indexes": [index]}))
    params = {
        "privacy": {"epsilon_total": 3.0, "delta_total": 1e-8, "select_fraction": 1 / 3},
        "selection": {"sensitivity_margin": 10.0},
        "candidate": {"n_min": 1024},
        "cost_model": {"c_pair": 0.4329, "c_row": 1.0, "c_q": 2.889, "c_compact": 4.85},
        "physical": {
            "idx1": {"rows_per_bin": 256},
            "idx2": {"hilbert_bits": 3},
            "idx6": {"hilbert_bits": 3},
        },
    }
    (tmp_path / "advisor.json").write_text(json.dumps(params))
    spec = {
        "workload": "tiny",
        "dataset": "tiny",
        "queries": "tiny.sql",
        "expected": "answers.json",
        "seeds": [1],
        "arms": [
            {"name": "ORQ", "index": None},
            {"name": "IDX1", "index": "idx1.json"},
            {"name": "IDX2", "index": "idx2.json"},
            {"name": "PrivDex", "index": {"advisor": "advisor.json"}},
        ],
    }
    (tmp_path / "spec.json").write_text(json.dumps(spec))
    arguments = [str(tmp_path / "spec.json"), "--out", str(tmp_path / "out")]
    arguments += ["--build-dir", str(BUILD), "--data-dir", str(tmp_path / "data")]
    assert run.main([*arguments, "--port-base", str(free_ports(1))]) == 0

    rows = load_results([tmp_path / "out" / "results.csv"])
    assert len(rows) == 4 * len(BOXES) and all(r.answer_ok and r.online_ms > 0 for r in rows)
    read = {(r.arm, r.query): r.rows_read for r in rows}
    assert all(read["ORQ", q] is None for q in ("q1", "q2", "q3"))
    # The first box is narrow in `a`: an index on `a` reads its rows and some noise, not the table.
    in_range = sum(100 <= a <= 180 for _, a, _ in table)
    assert in_range <= read["IDX1", "q1"] < ROWS
