# Supported SQL

Every form in the first table was run with the code in this repository, on TPC-H at scale factor 0.01 or on small
tables made for the purpose. Apart from the points under [Results](#results), the answers equal DuckDB's.

## Supported

One `SELECT` over base tables of the snapshot. Table names are case-sensitive.

| part | supported |
|---|---|
| aggregates | `COUNT(*)`, `COUNT(col)`, `SUM(col)`, `AVG(col)`; with `GROUP BY` or over a join also `MIN`, `MAX` and, for `int32` and string columns, `COUNT(DISTINCT col)` |
| several aggregates | with `GROUP BY`; `COUNT(DISTINCT col)` stands alone |
| expressions in `SUM` | `+`, `-`, `*`, division by a constant and `CASE WHEN ... THEN ... ELSE ... END`, over a join or with `GROUP BY`. Without `GROUP BY`, `SUM(col)` and `COUNT(col)` may be divided by a constant. A condition in `CASE` compares strings with `=` and `<>`. |
| `WHERE` | column compared with a literal (integer, string, `date '1995-03-15'`), `BETWEEN`, `AND`, `OR`, `NOT`. On a single table without `GROUP BY`, `OR`, `NOT BETWEEN` and `NOT (...)` around several conditions work for `COUNT` and `SUM`. |
| joins | equality joins, written with commas or `JOIN ... ON`. Every table except one is joined on its own primary key, and no two tables on the same key of a third. One `COUNT`, `SUM(col)`, `MIN`, `MAX` or `COUNT(DISTINCT col)` over two tables may join them on any columns, without a division, a subquery or a condition that names both tables. String columns can be joined if they have the same declared vocabulary. |
| outer joins | `LEFT JOIN` and `RIGHT JOIN` if the optional table is joined on its primary key, with `COUNT(*)`, `SUM(col)` or `MAX(col)`, and without a `WHERE` condition, a subquery or a further join on the optional table |
| subqueries over one table | `EXISTS` and `NOT EXISTS` with one equality to the outer query. `IN` and `NOT IN`, also with `GROUP BY ... HAVING` on a `SUM`, `MIN` or `MAX`. The other conditions in `NOT EXISTS` and `NOT IN` name only columns of the subquery's table. Comparison with one `SUM`, with one `COUNT` that has a `WHERE` and no reference to the outer query, or with a multiple of an `AVG` as in TPC-H Q17; on a single table, a query with such a comparison computes one `COUNT` or `SUM(col)`. `AND` combines a subquery with other conditions. |
| result | columns of one table or of a join; `GROUP BY` on `int32` and string columns; `ORDER BY` on output columns; `LIMIT` |

## How to write a query

Other forms are not supported. The error message of a statement names the reason and often what to write instead.

The data has to meet these conditions:

- Numbers are not negative: in the tables, as literals, and as a difference that is averaged or divided. Columns with
  negative values are stored shifted to start at 0, as in [data/forest/](../data/forest/README.md). In TPC-H,
  `c_acctbal` and `s_acctbal` hold negative values; Q10 returns `c_acctbal` without comparing it.
- A literal for an `int32` column is at most 4,294,967,294.
- A string column that a query compares with `<`, `<=`, `>` or `>=` has a declared vocabulary, and the literal is in it.
- A column with `is_primary_key` in `schema.json` has unique values.

## Results

- Every number is an integer. `AVG` and division by a constant round down; `SUM(a / 2)` rounds in every row.
- `SUM` and `AVG` of no rows are 0. `MIN` and `MAX` of no rows give no row. Tables have no `NULL`.
- A grouped result starts with all `GROUP BY` columns, also with those that the `SELECT` list leaves out.
- A plain column keeps its own name in the result.
- In rows without a match, an outer join returns 0 or an empty string for the columns of the optional table.
- Dates are `YYYYMMDD` integers in the tables and in the answers.
- `ORDER BY` and `LIMIT` are applied after the result is opened to the client.

## When a query uses an index

- The planner looks for comparisons of an indexed column with a literal that are joined by `AND`. It uses an index as a
  filter if the `WHERE` clause, with its `IN` and `EXISTS` subqueries, has no `OR`, `NOT BETWEEN` or `NOT (...)` around
  several conditions; a query on one table must also not compare a column with a subquery. A bucket join can use an
  index with an `OR` as well; this is how TPC-H Q12 uses its index.
- The planner uses an index as a filter if the scan reads fewer rows than the table has. For a join it takes the
  plan with the lowest predicted cost. `privdex_plan_dump` shows the plan without running it
  ([tools/planner/](../tools/planner/README.md)).
- The predicted cost depends on two constants, which depend on the machine. Set both: the experiments use
  `PRIVDEX_SORT_COST_RATIO=2.889` and `PRIVDEX_COMPACT_COST_RATIO=4.85`, and `run.py` does this.
  [tools/calibration/](../tools/calibration/README.md) measures them. Without them the planner takes 4.3 and 41.

## Notes

- As in the paper, a snapshot is static.
- `privdex_advisor` reads `--seed` as a decimal number.
- `--threads` sets the number of the advisor's threads; without it, the advisor takes at most 32. On TPC-H at scale
  factor 1 it needs 1.6 GiB of memory, with 12 threads as with 120.
