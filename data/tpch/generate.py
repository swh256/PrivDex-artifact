#!/usr/bin/env python3
"""Generate the TPC-H tables with DuckDB's tpch extension, in the form the engine loads.

The engine stores integers and dictionary-coded strings, so money, discount and tax become
integers scaled by 100, dates become YYYYMMDD integers, and the row expressions of the queries are
precomputed as extra columns (DERIVED below). Column names, order, types and public domains come
from schema.json, which is declared for scale factor 1; key domains grow with the scale factor.

Usage: python3 data/tpch/generate.py [--sf 1] [--data-dir data] [--threads 8]
Writes <data-dir>/tpch/sf<SF>/raw/*.tbl and schema.json. The first run downloads the extension.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import tempfile
from pathlib import Path
from typing import Any

import duckdb

HERE = Path(__file__).resolve().parent

# Extra columns over the normalised (integer) columns. All operands are non-negative, so //
# rounds down.
DERIVED = {
    "l_disc_price": "l_extendedprice * (100 - l_discount) // 100",
    "l_charge": "l_disc_price * (100 + l_tax) // 100",
    "l_eprice_disc": "l_extendedprice * l_discount // 100",
    "l_late": "CAST(l_commitdate < l_receiptdate AS INTEGER)",
    "l_q12ok": "CAST(l_shipdate < l_commitdate AND l_commitdate < l_receiptdate AS INTEGER)",
    "o_prio_high": "CAST(o_orderpriority IN ('1-URGENT', '2-HIGH') AS INTEGER)",
    "o_prio_low": "1 - o_prio_high",
}

SF1_ROWS = {
    "customer": 150_000,
    "orders": 1_500_000,
    "part": 200_000,
    "partsupp": 800_000,
    "supplier": 10_000,
}
FIXED_ROWS = {"nation": 25, "region": 5}
# An order has 1 to 7 lines, so only counted scale factors can be checked exactly.
LINEITEM_ROWS = {0.01: 60_175, 0.1: 600_572, 1.0: 6_001_215}

KEY_COLUMN = re.compile(r"_(cust|order|part|supp)key$")


def scaled_schema(sf: float) -> dict[str, Any]:
    """Return the declared schema for `sf`: only the key domains depend on it."""
    schema = json.loads((HERE / "schema.json").read_text())
    for table in schema["tables"]:
        for column in table["columns"]:
            if KEY_COLUMN.search(column["name"]):
                column["domain_max"] = round(column["domain_max"] * sf)
    return schema


def normalised(name: str, duckdb_type: str) -> str:
    """Return the select item that turns one dbgen column into the stored form."""
    if name == "l_quantity":
        return f"CAST({name} AS BIGINT) AS {name}"
    if duckdb_type.startswith("DECIMAL"):
        return f"CAST({name} * 100 AS BIGINT) AS {name}"
    if duckdb_type == "DATE":
        return f"CAST(strftime({name}, '%Y%m%d') AS INTEGER) AS {name}"
    return name


def create_stored_view(con: duckdb.DuckDBPyConnection, table: str, columns: list[str]) -> None:
    """Create view `stored_<table>` with exactly the schema's columns."""
    dbgen_columns = con.execute(f"DESCRIBE {table}").fetchall()
    items = ", ".join(normalised(name, kind) for name, kind, *_ in dbgen_columns)
    source = f"SELECT {items} FROM {table}"
    # One nesting level per column, because a derived column may use an earlier one.
    for name in columns:
        if name in DERIVED:
            source = f"SELECT *, {DERIVED[name]} AS {name} FROM ({source})"
    con.execute(f"CREATE VIEW stored_{table} AS SELECT {', '.join(columns)} FROM ({source})")


def check_table(con: duckdb.DuckDBPyConnection, table: dict[str, Any], sf: float) -> int:
    """Check the row count and that every value lies in its declared domain; return the count."""
    name = table["name"]
    checked, tests = [], ["count(*)"]
    for column in table["columns"]:
        if "domain_min" in column:
            inside = f"{column['name']} BETWEEN {column['domain_min']} AND {column['domain_max']}"
        elif "vocabulary" in column:
            values = ", ".join(f"'{value}'" for value in column["vocabulary"])
            inside = f"{column['name']} IN ({values})"
        else:
            continue
        checked.append(column["name"])
        tests.append(f"count(*) FILTER (NOT ({inside}))")
    rows, *outside = con.execute(f"SELECT {', '.join(tests)} FROM stored_{name}").fetchone()
    violations = {column: n for column, n in zip(checked, outside, strict=True) if n}
    if violations:
        raise SystemExit(f"{name}: rows outside the declared domain, by column: {violations}")

    if name == "lineitem":
        expected = LINEITEM_ROWS.get(sf)
    else:
        expected = FIXED_ROWS.get(name) or round(SF1_ROWS[name] * sf)
    if expected is not None and rows != expected:
        raise SystemExit(f"{name}: {rows:,} rows, expected {expected:,}")
    return rows


def export_table(
    con: duckdb.DuckDBPyConnection, table: str, columns: list[str], path: Path, scratch: Path
) -> None:
    """Write a '|'-separated file with a header line and a separator after the last field."""
    body = scratch / "body.tbl"
    con.execute(
        f"COPY (SELECT *, '' FROM stored_{table}) TO '{body}' "
        "(FORMAT csv, DELIMITER '|', HEADER false, QUOTE '')"
    )
    with path.open("wb") as out, body.open("rb") as source:
        out.write(("|".join(columns) + "|\n").encode())
        shutil.copyfileobj(source, out, 1 << 20)
    body.unlink()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--sf", type=float, default=1.0, help="scale factor (default 1)")
    parser.add_argument("--data-dir", type=Path, default=HERE.parent)
    parser.add_argument("--threads", type=int, default=8)
    args = parser.parse_args()

    out = args.data_dir / "tpch" / f"sf{args.sf:g}"
    if out.exists():
        raise SystemExit(f"{out} exists; remove it to generate the data again")
    (out / "raw").mkdir(parents=True)
    schema = scaled_schema(args.sf)

    with tempfile.TemporaryDirectory(dir=out, prefix="tmp.") as tmp:
        con = duckdb.connect(str(Path(tmp) / "tpch.duckdb"))
        con.execute(f"SET threads = {args.threads}")
        con.execute("INSTALL tpch")
        con.execute("LOAD tpch")
        con.execute(f"CALL dbgen(sf = {args.sf})")
        for table in schema["tables"]:
            columns = [column["name"] for column in table["columns"]]
            create_stored_view(con, table["name"], columns)
            rows = check_table(con, table, args.sf)
            path = out / table["path"]
            export_table(con, table["name"], columns, path, Path(tmp))
            print(f"wrote {path} ({rows:,} rows)", flush=True)
        con.close()
    # Written last: without it the snapshot tool cannot load a dataset that was cut short.
    (out / "schema.json").write_text(json.dumps(schema, indent=2) + "\n")


if __name__ == "__main__":
    main()
