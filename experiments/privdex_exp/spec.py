"""Experiment specs: which arms run which queries, with which seeds and protocol.

A spec is one JSON file. Paths in it are relative to the spec file. README.md in the parent
directory documents every field.
"""

from __future__ import annotations

import json
import random
import re
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

# A seed label k stands for the random seed SEED_BASE + k; the paper uses the labels 1 to 5.
SEED_BASE = 0xF1100
# Cost of sorting and of compacting one row, in units of one row-wise secure operation. The
# service reads them from these environment variables.
COST_VARIABLES = {
    "sort": "PRIVDEX_SORT_COST_RATIO",
    "compact": "PRIVDEX_COMPACT_COST_RATIO",
}
NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.+-]*")
SQL_TOKEN = re.compile(r"""'(?:[^']|'')*'|"(?:[^"]|"")*"|--[^\n]*|;|[^'";-]+|.""", re.DOTALL)
QUERY_NAME = re.compile(r"--\s*name:\s*(\S+)\s*$")


class SpecError(ValueError):
    """The spec, or a command-line selection from it, cannot be run as written."""


@dataclass(frozen=True)
class Query:
    """One statement of the workload; `position` counts from 1 in the query file."""

    name: str
    position: int
    sql: str


@dataclass(frozen=True)
class Arm:
    """One compared system: no index, a fixed index configuration, or the advisor's choice."""

    name: str
    index: str | None = None  # absolute path of an index configuration, may contain {seed}
    advisor: Path | None = None  # advisor parameters

    def index_config(self, seed: int) -> Path | None:
        """The fixed index configuration for one seed label."""
        return Path(self.index.replace("{seed}", str(seed))) if self.index else None


@dataclass(frozen=True)
class Spec:
    """A checked experiment spec with absolute paths."""

    path: Path
    workload: str
    dataset: str
    queries_file: Path
    queries: list[Query]
    seeds: list[int]
    arms: list[Arm]
    select: str | None = None  # the queries to run unless --queries names others
    expected: dict[str, list[list]] | None = None  # query name -> rows
    runs: int = 1
    warmup: int = 1
    settle_seconds: float = 0.0
    aggregate: str = "mean"
    isolate: bool = False
    share_identical_plans: bool = False
    service_flags: tuple[str, ...] = (
        "--bmt_method=bmt_fixed",
        "--orq_sort=quicksort",
        "--disable_multi_thread=true",
    )
    cost_env: dict[str, float] = field(default_factory=lambda: {"sort": 2.889, "compact": 4.85})


def _require(condition: object, message: str) -> None:
    if not condition:
        raise SpecError(message)


def _is_int(value: object, minimum: int) -> bool:
    return type(value) is int and value >= minimum


def _is_number(value: object) -> bool:
    return type(value) in (int, float) and value >= 0


REQUIRED_KEYS = {"workload", "dataset", "queries", "seeds", "arms"}
# The other keys whose value goes into the Spec as it is, with the test it must pass.
OPTIONS: dict[str, Callable[[Any], bool]] = {
    "select": lambda v: type(v) is str and v != "",
    "runs": lambda v: _is_int(v, 1),
    "warmup": lambda v: _is_int(v, 0),
    "settle_seconds": _is_number,
    "aggregate": lambda v: v in ("mean", "median"),
    "isolate": lambda v: type(v) is bool,
    "share_identical_plans": lambda v: type(v) is bool,
    "service_flags": lambda v: type(v) is list and all(str(f).startswith("--") for f in v),
    "cost_env": lambda v: set(v) == set(COST_VARIABLES) and all(map(_is_number, v.values())),
}


def _read_json(path: Path) -> Any:
    try:
        return json.loads(path.read_text())
    except (OSError, json.JSONDecodeError) as exc:
        raise SpecError(f"cannot read {path}: {exc}") from exc


def _parse_arm(doc: dict, base: Path) -> Arm:
    _require(set(doc) == {"name", "index"}, f"arm {doc}: expected the keys name and index")
    name, index = doc["name"], doc["index"]
    _require(NAME.fullmatch(name), f"arm name {name!r}: use letters, digits and _.+-")
    if index is None:
        return Arm(name)
    if type(index) is str:
        return Arm(name, index=str((base / index).resolve()))
    _require(set(index) == {"advisor"}, f"arm {name}: bad index {index}")
    advisor = (base / index["advisor"]).resolve()
    _require(advisor.is_file(), f"arm {name}: {advisor} not found")
    return Arm(name, advisor=advisor)


def _check_costs(advisor: Path, cost_env: dict[str, float]) -> None:
    """The advisor predicts the plans of the service, so both must use the same costs."""
    model = _read_json(advisor).get("cost_model", {})
    needed = {"c_row": 1, "c_q": cost_env["sort"], "c_compact": cost_env["compact"]}
    found = {name: model.get(name) for name in needed}
    _require(found == needed, f"{advisor}: cost_model has {found}, but cost_env means {needed}")


def load_spec(path: Path) -> Spec:
    """Read and check a spec file; raise SpecError for anything that is not as documented."""
    doc, path = _read_json(path), path.resolve()
    missing = REQUIRED_KEYS - set(doc)
    unknown = set(doc) - REQUIRED_KEYS - set(OPTIONS) - {"expected", "description"}
    _require(not missing, f"{path}: missing keys {sorted(missing)}")
    _require(not unknown, f"{path}: unknown keys {sorted(unknown)}")
    options = {key: doc[key] for key in OPTIONS if key in doc}
    for key, value in options.items():
        _require(OPTIONS[key](value), f"{path}: bad value for {key}: {value!r}")
    queries_file = (path.parent / doc["queries"]).resolve()
    queries = read_queries(queries_file)
    arms = [_parse_arm(arm, path.parent) for arm in doc["arms"]]
    names = {arm.name for arm in arms}
    _require(arms and len(names) == len(arms), f"{path}: need at least one arm, distinct names")
    spec = Spec(
        path=path,
        workload=doc["workload"],
        dataset=doc["dataset"],
        queries_file=queries_file,
        queries=queries,
        seeds=check_seeds(doc["seeds"]),
        arms=arms,
        expected=(
            read_expected(path.parent / doc["expected"], queries) if "expected" in doc else None
        ),
        **options,
    )
    for arm in arms:
        if arm.advisor:
            _check_costs(arm.advisor, spec.cost_env)
    return spec


def check_seeds(labels: list[int]) -> list[int]:
    """Distinct labels from 1 to 999."""
    ok = labels and all(_is_int(k, 1) and k < 1000 for k in labels)
    _require(
        ok and len(set(labels)) == len(labels), f"seeds {labels}: use distinct labels 1, 2, ..."
    )
    return list(labels)


def parse_numbers(option: str, text: str) -> list[int]:
    """The value of a command-line option that lists numbers: `1,2`, `1-5` or `1,3-5`."""
    numbers: list[int] = []
    for item in text.split(","):
        match = re.fullmatch(r"(\d+)(?:-(\d+))?", item.strip())
        first, last = (int(match[1]), int(match[2] or match[1])) if match else (1, 0)
        _require(first <= last, f"{option} {text}: expected numbers such as 1,2 or 1-5")
        numbers += range(first, last + 1)
    return numbers


def parse_seeds(text: str) -> list[int]:
    """The seed labels of --seeds, for every program that has this option."""
    return check_seeds(parse_numbers("--seeds", text))


def seed_value(label: int) -> int:
    """The seed behind a label. Pass it to the tools in decimal: the advisor reads no hex."""
    return SEED_BASE + label


def read_queries(path: Path) -> list[Query]:
    """Split a query file into statements.

    A statement ends with a semicolon. A comment line `-- name: Q3` names the statement that
    follows it; without one the statement at position k is called q<k>.
    """
    _require(path.is_file(), f"query file {path} not found")
    queries: list[Query] = []
    name, parts = "", []
    for token in SQL_TOKEN.findall(path.read_text()):
        if token.startswith("--"):
            if (match := QUERY_NAME.match(token)) and not "".join(parts).strip():
                name = match.group(1)
        elif token != ";":
            parts.append(token)
        elif sql := re.sub(r"\s*\n\s*", " ", "".join(parts)).strip():
            position = len(queries) + 1
            queries.append(Query(name or f"q{position}", position, sql))
            name, parts = "", []
    _require(not "".join(parts).strip(), f"{path}: the last statement has no semicolon")
    names = [q.name.lower() for q in queries]
    _require(queries, f"{path}: no statement found")
    _require(len(set(names)) == len(names), f"{path}: query names repeat")
    _require(all(NAME.fullmatch(n) and not n.isdigit() for n in names), f"{path}: bad query name")
    return queries


def select_queries(queries: list[Query], selection: str | None, shard: str | None) -> list[Query]:
    """Apply a selection (names, positions, a-b, sample:N) and then --shard i/n, in file order.

    sample:N draws the same N queries every time, so two runs of it are comparable.
    """
    chosen = {q.position for q in queries}
    if selection:
        by_name = {q.name.lower(): q.position for q in queries}
        chosen = set()
        for name in map(str.strip, selection.split(",")):
            item = name.lower()
            if match := re.fullmatch(r"sample:(\d+)", item):
                size = int(match.group(1))
                _require(1 <= size <= len(queries), f"{item}: there are {len(queries)} queries")
                chosen |= set(random.Random(SEED_BASE).sample(range(1, len(queries) + 1), size))
            elif match := re.fullmatch(r"(\d+)(?:-(\d+))?", item):
                first, last = int(match.group(1)), int(match.group(2) or match.group(1))
                _require(1 <= first <= last <= len(queries), f"query {item} is out of range")
                chosen |= set(range(first, last + 1))
            else:
                known = ", ".join(q.name for q in queries[:8]) + ", ..." * (len(queries) > 8)
                _require(item in by_name, f"no query named {name!r}; the file has {known}")
                chosen.add(by_name[item])
    selected = [q for q in queries if q.position in chosen]
    if shard:
        match = re.fullmatch(r"(\d+)/(\d+)", shard)
        index, count = map(int, match.groups()) if match else (0, 0)
        ok = 1 <= index <= count <= len(selected)
        _require(ok, f"--shard {shard}: expected i/n with 1 <= i <= n <= {len(selected)}")
        selected = selected[index - 1 :: count]
    return selected


def read_expected(path: Path, queries: list[Query]) -> dict[str, list[list]]:
    """Expected rows of every statement in the query file, by query name.

    The file holds either a list with one entry per statement of the query file, where a plain
    number stands for a single row with a single column, or an object {query name: rows}.
    """
    doc = _read_json(path)
    if isinstance(doc, list):
        _require(len(doc) == len(queries), f"{path}: {len(doc)} answers, {len(queries)} queries")
        doc = {q.name: answer for q, answer in zip(queries, doc, strict=True)}
    missing = [q.name for q in queries if q.name not in doc]
    _require(not missing, f"{path}: no answer for {missing[:5]}")
    return {q.name: a if isinstance(a := doc[q.name], list) else [[a]] for q in queries}
