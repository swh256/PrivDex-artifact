"""Spec files, query files, query selection and seeds."""

from __future__ import annotations

import json
from pathlib import Path

import pytest
from privdex_exp.spec import (
    OPTIONS,
    REQUIRED_KEYS,
    Query,
    SpecError,
    check_seeds,
    load_spec,
    parse_numbers,
    parse_seeds,
    read_queries,
    seed_value,
    select_queries,
)


def queries_from(tmp_path: Path, text: str) -> list[Query]:
    path = tmp_path / "queries.sql"
    path.write_text(text)
    return read_queries(path)


def test_statements_names_comments_and_quotes(tmp_path: Path) -> None:
    text = """-- a header; with a semicolon
-- name: Q6
select a -- not; the end
  from t
 where b = 'x;--y';
select 'it''s' from t; select 2;
"""
    queries = queries_from(tmp_path, text)
    assert [(q.name, q.position) for q in queries] == [("Q6", 1), ("q2", 2), ("q3", 3)]
    assert queries[0].sql == "select a from t where b = 'x;--y'"
    assert queries[1].sql == "select 'it''s' from t"


@pytest.mark.parametrize(
    "text",
    [
        "",
        "select 1",
        "-- name: a\nselect 1;\n-- name: A\nselect 2;",
        "-- name: 7\nselect 1;",
        "select 1;\n-- name: q1\nselect 2;",
    ],
)
def test_bad_query_files(tmp_path: Path, text: str) -> None:
    with pytest.raises(SpecError):
        queries_from(tmp_path, text)


def test_selection_and_shards() -> None:
    queries = [Query(f"q{i}", i, "") for i in range(1, 21)]
    names = [q.name for q in select_queries(queries, "Q5,2-3,q5", None)]
    assert names == ["q2", "q3", "q5"]
    sample = select_queries(queries, "sample:6", None)
    assert len(sample) == 6 and sample == select_queries(queries, "sample:6", None)
    shards = [select_queries(queries, None, f"{i}/3") for i in (1, 2, 3)]
    assert [q.position for q in shards[0]][:3] == [1, 4, 7]
    assert sorted(q.position for shard in shards for q in shard) == list(range(1, 21))


@pytest.mark.parametrize("bad", ["q21", "0-3", "5-4", "1-21", "sample:0", "sample:21", ""])
def test_bad_selection(bad: str) -> None:
    queries = [Query(f"q{i}", i, "") for i in range(1, 21)]
    with pytest.raises(SpecError):
        select_queries(queries, f"{bad},q1", None)


@pytest.mark.parametrize("bad", ["0/3", "4/3", "1", "1/21"])
def test_bad_shard(bad: str) -> None:
    with pytest.raises(SpecError):
        select_queries([Query(f"q{i}", i, "") for i in range(1, 21)], None, bad)


def test_unknown_query_name_shows_the_names() -> None:
    queries = [Query(name, i, "") for i, name in enumerate(("Q6", "Q12_MAIL"), start=1)]
    with pytest.raises(SpecError, match="no query named 'Q12'; the file has Q6, Q12_MAIL$"):
        select_queries(queries, "q6, Q12", None)


def test_lists_of_numbers() -> None:
    assert parse_numbers("--cpu-list", "64-66,3") == [64, 65, 66, 3]
    assert parse_seeds("1,2") == [1, 2] and parse_seeds("1-3, 5") == [1, 2, 3, 5]
    for bad in ("", "a", "5-3", "1,,2", "1-", "-2", "0xF1101"):
        with pytest.raises(SpecError, match="--seeds .*: expected numbers such as 1,2 or 1-5"):
            parse_seeds(bad)
    for bad in ("0-2", "1,1", "1-1000"):
        with pytest.raises(SpecError, match="distinct labels"):
            parse_seeds(bad)


def test_seeds() -> None:
    assert [seed_value(label) for label in (1, 5)] == [987393, 987397]
    for bad in ([], [0], [1, 1], ["1"], [True], [987393]):
        with pytest.raises(SpecError):
            check_seeds(bad)


def test_spec_defaults_and_paths(experiment) -> None:
    spec = load_spec(experiment.write_spec(runs=None, warmup=None))
    assert (spec.runs, spec.warmup, spec.aggregate, spec.isolate) == (1, 1, "mean", False)
    assert spec.cost_env == {"sort": 2.889, "compact": 4.85}
    assert spec.expected == {"Q6": [[3]], "q2": [[4]], "q3": [[5]]}
    assert spec.arms[1].index_config(2) == experiment.root / "fixed_s2.json"


@pytest.mark.parametrize(
    "change",
    [
        {"seeds": None},
        {"surprise": 1},
        {"select": ["Q6"]},
        {"runs": 0},
        {"warmup": -1},
        {"aggregate": "best"},
        {"isolate": "yes"},
        {"settle_seconds": -1},
        {"queries": "missing.sql"},
        {"expected": "missing.json"},
        {"cost_env": {"sort": 1.0}},
        {"cost_env": {"sort": 4.3, "compact": 4.85}},
        {"arms": []},
        {"arms": [{"name": "a", "index": None}, {"name": "a", "index": None}]},
        {"arms": [{"name": "a/b", "index": None}]},
        {"arms": [{"name": "a"}]},
        {"arms": [{"name": "a", "index": {"advisor": "missing.json"}}]},
    ],
)
def test_bad_specs(experiment, change: dict) -> None:
    with pytest.raises(SpecError):
        load_spec(experiment.write_spec(**change))


def test_advisor_costs_must_equal_the_service_costs(experiment) -> None:
    """Also when the advisor file leaves c_compact to the default of the advisor."""
    costs = {"c_row": 1.0, "c_q": 2.889}
    (experiment.root / "params.json").write_text(json.dumps({"cost_model": costs}))
    with pytest.raises(SpecError, match="params.json: cost_model has .*'c_compact': None"):
        load_spec(experiment.write_spec())


def test_expected_answers_by_name(experiment) -> None:
    answers = {"Q6": 3, "q2": [[4, "x"]], "q3": 5}
    (experiment.root / "answers.json").write_text(json.dumps(answers))
    spec = load_spec(experiment.write_spec())
    assert spec.expected == {"Q6": [[3]], "q2": [[4, "x"]], "q3": [[5]]}
    del answers["q2"]
    (experiment.root / "answers.json").write_text(json.dumps(answers))
    with pytest.raises(SpecError, match="q2"):
        load_spec(experiment.write_spec())


def test_shipped_specs() -> None:
    """All specs load, their selections hold, and their configurations exist and name indexes."""
    paths = sorted(Path(__file__).resolve().parents[1].glob("e*/spec*.json"))
    assert len(paths) == 15
    for path in paths:
        spec = load_spec(path)
        assert select_queries(spec.queries, spec.select, None)
        for config in filter(None, (arm.index_config(s) for arm in spec.arms for s in spec.seeds)):
            assert json.loads(config.read_text())["indexes"], config


def test_documented_example_shows_the_defaults(experiment) -> None:
    readme = (Path(__file__).resolve().parents[1] / "README.md").read_text()
    example = json.loads(readme.split("```json\n")[1].split("```")[0])
    assert set(example) | {"select"} == REQUIRED_KEYS | set(OPTIONS) | {"expected"}
    default = load_spec(experiment.write_spec())
    assert example["service_flags"] == list(default.service_flags)
    assert example["cost_env"] == default.cost_env
