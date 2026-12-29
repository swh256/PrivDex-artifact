"""Checks of the shipped query and answer files; no data needed."""

import json
import re

import pytest
from make_expected import DATASETS, HERE, MATCHING_ROWS, engine_order, read_queries

QUERY_COUNTS = {"tpch5": 5, "micro": 15, "forest": 10_000, "census": 4_151}
CONDITION = re.compile(r"(\w+) (?:>=|<=|=) (\d+)")


@pytest.mark.parametrize("workload", DATASETS)
def test_every_query_has_an_answer(workload: str) -> None:
    queries = read_queries(HERE / f"{workload}.sql")
    answers = json.loads((HERE / f"{workload}.expected.json").read_text())
    assert len(queries) == QUERY_COUNTS[workload]
    assert [query.name for query in queries] == list(answers)


@pytest.mark.parametrize("workload", ["forest", "census"])
def test_constants_lie_in_the_declared_domains(workload: str) -> None:
    schema = json.loads((HERE.parent / "data" / workload / "schema.json").read_text())
    columns = {c["name"]: c for c in schema["tables"][0]["columns"]}
    for query in read_queries(HERE / f"{workload}.sql"):
        for name, constant in CONDITION.findall(query.sql):
            assert columns[name]["domain_min"] <= int(constant) <= columns[name]["domain_max"]


def test_q6_is_the_same_in_both_files() -> None:
    texts = [{q.name: q.sql for q in read_queries(HERE / f"{w}.sql")} for w in ("tpch5", "micro")]
    assert texts[0]["Q6"] == texts[1]["Q6"]


def test_group_by_columns_come_first() -> None:
    query = "select a, sum(x) as s, b from t group by a, b order by s desc limit 3"
    assert engine_order(query, ["a", "s", "b"]) == [0, 2, 1]


def test_matching_rows_of_a_month_use_the_condition_of_its_query() -> None:
    conditions = json.loads((HERE / f"{MATCHING_ROWS}.json").read_text())
    months = {q.name: q.sql for q in read_queries(HERE / "micro.sql") if q.name.startswith("M1")}
    assert len(months) == 5
    for name, sql in months.items():
        assert sql.split(" where ")[1] == conditions[name]["where"]
        assert conditions[name]["rows"] > 0
