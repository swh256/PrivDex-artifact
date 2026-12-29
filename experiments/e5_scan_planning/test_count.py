"""The counting script: how it reads the queries, and that the shipped counts are complete."""

from __future__ import annotations

import csv
import json
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import count  # noqa: E402


def test_query_box() -> None:
    sql = "select sum(x) from t where d >= date '1994-01-01' and d < date '1995-01-01' and q < 24"
    assert count.query_box(sql) == {"d": [19940101, 19950100], "q": [None, 23]}
    assert count.query_box("select 1 from t where a = 6 and b > 3") == {"a": [6, 6], "b": [4, None]}


def test_only_conjunctions() -> None:
    with pytest.raises(ValueError, match="not a conjunction"):
        count.query_box("select 1 from t where a = 6 or b = 3")


def test_shipped_counts_are_complete() -> None:
    groups = json.loads((HERE / "indexes.json").read_text())
    pairs = [(q, len(g["indexes"])) for g in groups for q in g["queries"]]
    path = count.ROOT / "results" / "paper" / "e5_scan_planning.csv"
    with path.open(newline="") as file:
        lines = list(csv.DictReader(file))
    assert tuple(lines[0]) == count.COLUMNS
    found = {(line["query"], line["index"], line["seed"], line["planner"]) for line in lines}
    assert len(found) == len(lines) == sum(n for _, n in pairs) * 5 * len(count.PLANNERS)
    assert [q for q in count.QUERIES if q not in dict(pairs)] == []
