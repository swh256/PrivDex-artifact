#!/usr/bin/env python3
"""Compute the true answers of the workloads with DuckDB on the plaintext tables.

Usage: python3 workloads/make_expected.py [--data-dir data] [--write] [NAME ...]
Without --write the answers are compared with the shipped <workload>.expected.json files and any
difference is an error; with --write the files are replaced. The TPC-H answers are for scale
factor 1. File format: {query name: value} for a one-value result, {query name: [row, ...]}
otherwise, with the columns in the order in which the engine returns them (engine_order below).
The name matching_rows stands for matching_rows.json, whose entries have the form
{"table": t, "where": condition, "rows": n}: n rows of the TPC-H table t satisfy the condition.
New entries are written by hand; --write fills in their counts.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

import duckdb

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "experiments"))
from privdex_exp.spec import read_queries  # noqa: E402

DATASETS = {"tpch5": "tpch/sf1", "micro": "tpch/sf1", "forest": "forest", "census": "census"}
MATCHING_ROWS = "matching_rows"
DUCKDB_TYPES = {"int32": "INTEGER", "int64": "BIGINT", "string": "VARCHAR"}


def load_tables(con: duckdb.DuckDBPyConnection, dataset: Path) -> None:
    """Load every table of a dataset's schema.json from its .tbl file."""
    for table in json.loads((dataset / "schema.json").read_text())["tables"]:
        types = {c["name"]: DUCKDB_TYPES[c["type"]] for c in table["columns"]}
        types["after_last_separator"] = "VARCHAR"
        con.execute(
            f"CREATE TABLE {table['name']} AS SELECT * EXCLUDE (after_last_separator) "
            f"FROM read_csv('{dataset / table['path']}', delim = '|', header = true, "
            f"quote = '', escape = '', auto_detect = false, columns = {types})"
        )


def engine_order(statement: str, columns: list[str]) -> list[int]:
    """Return the positions of `columns` as the engine returns them: GROUP BY columns first."""
    group_by = re.search(r" group by (.+?)(?: order by | limit |$)", statement)
    keys = [key.strip() for key in group_by.group(1).split(",")] if group_by else []
    first = [columns.index(key) for key in keys]
    return first + [i for i in range(len(columns)) if i not in first]


def answer(con: duckdb.DuckDBPyConnection, statement: str) -> Any:
    """Run one statement and return its value (one row, one column) or its rows."""
    # The tables store dates as YYYYMMDD integers.
    cursor = con.execute(re.sub(r"date '(\d{4})-(\d\d)-(\d\d)'", r"\1\2\3", statement))
    order = engine_order(statement, [column[0] for column in cursor.description])
    rows = [[row[i] for i in order] for row in cursor.fetchall()]
    return rows[0][0] if len(rows) == 1 and len(order) == 1 else rows


def true_entries(con: duckdb.DuckDBPyConnection, name: str) -> dict[str, Any]:
    """Compute the entries of <name>.expected.json, or of matching_rows.json."""
    if name != MATCHING_ROWS:
        return {query.name: answer(con, query.sql) for query in read_queries(HERE / f"{name}.sql")}
    entries = json.loads((HERE / f"{name}.json").read_text())
    count = "select count(*) from {table} where {where}"
    return {key: e | {"rows": answer(con, count.format(**e))} for key, e in entries.items()}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    names = [*DATASETS, MATCHING_ROWS]
    parser.add_argument("names", nargs="*", metavar="NAME", help=", ".join(names))
    parser.add_argument("--data-dir", type=Path, default=HERE.parent / "data")
    parser.add_argument("--write", action="store_true", help="replace the shipped answers")
    args = parser.parse_args()
    unknown = set(args.names) - set(names)
    if unknown:
        parser.error(f"unknown name: {', '.join(sorted(unknown))}")

    connections: dict[str, duckdb.DuckDBPyConnection] = {}
    for name in args.names or names:
        dataset = DATASETS.get(name, DATASETS["micro"])
        if dataset not in connections:
            connections[dataset] = duckdb.connect()
            load_tables(connections[dataset], args.data_dir / dataset)
        computed = true_entries(connections[dataset], name)

        path = HERE / (f"{name}.json" if name == MATCHING_ROWS else f"{name}.expected.json")
        if args.write:
            lines = (f"{json.dumps(key)}: {json.dumps(entry)}" for key, entry in computed.items())
            path.write_text("{\n" + ",\n".join(lines) + "\n}\n")
            print(f"{name}: wrote {len(computed):,} entries to {path}")
            continue
        shipped = json.loads(path.read_text())
        different = [k for k in {**shipped, **computed} if shipped.get(k) != computed.get(k)]
        if different:
            raise SystemExit(f"{name}: {len(different)} entries differ: {different[:10]}")
        print(f"{name}: all {len(computed):,} entries equal {path.name}")


if __name__ == "__main__":
    main()
