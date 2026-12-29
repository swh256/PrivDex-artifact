# workloads/ — queries and their true answers

- `tpch5.sql` — TPC-H workload: Q3, Q4, Q6, Q10, Q12
- `forest.sql` — Forest workload: 10,000 queries, one per line
- `census.sql` — Census workload: 4,151 queries, one per line
- `micro.sql` — queries of the micro-benchmarks on TPC-H (scale factor 1)
- `<workload>.expected.json` — true answers (TPC-H: scale factor 1)
- `matching_rows.json` — how many rows of a table satisfy a condition (TPC-H, scale factor 1); the experiments
  compare these counts with the rows that an index scan reads. `S1` to `S8` are the counts in the paper's table of
  synthetic queries
- `make_expected.py` — computes the answers and the row counts with DuckDB on the plaintext tables and compares them
  with the shipped files, or rewrites these with `--write`
- `test_workloads.py` — checks of the shipped files that need no data
- `LICENSE.forest` — MIT licence of the benchmark the Forest queries come from

## File format

Statements end with `;`. A line `-- name: Q6` names the next statement; a statement without a name is called
`q<position>` (`forest.sql` and `census.sql`: line k is `qk`). An answer file maps each name to a number, or to the
list of rows when the result has several columns or groups. Rows list the GROUP BY columns first and then the other
output columns, which is the order in which the engine returns them. Dates are `YYYYMMDD` integers.

## Which experiment uses which query

| name | file | in the paper | experiments |
|---|---|---|---|
| `Q3`, `Q4`, `Q6`, `Q10`, `Q12` | `tpch5.sql` | TPC-H workload | E1, E2, E3 (b), E6, E7, E8, offline cost |
| `q1` ... `q10000` | `forest.sql` | Forest workload | E1, E7, E8, offline cost |
| `q1` ... `q4151` | `census.sql` | Census workload | E1, E7, E8, offline cost |
| `M1` | `micro.sql` | M1: one month of `l_shipdate`, September 1995 | E3 (a, b), E4 (a) |
| `M1_1992`, `M1_1994`, `M1_1996`, `M1_1997` | `micro.sql` | the same month of other years | E3 (a) |
| `Q6` | `micro.sql` | Q6, same text as in `tpch5.sql` | E4 (b), E5, E9 |
| `Q12_MAIL` | `micro.sql` | Q12 with `l_shipmode = 'MAIL'` instead of the OR | E4 (c), E9 |
| `S1` ... `S8` | `micro.sql` | synthetic multi-attribute ranges S1-S8 | E5 |

## Origin

**TPC-H.** The validation queries of the specification with the rewrites listed in `tpch5.sql`.

**Forest.** All 10,000 test queries of the static workload for the Forest table in the cardinality-estimation
benchmark of Wang et al., "Are We Ready For Learned Cardinality Estimation?", PVLDB 14(9): 1640-1654, 2021
(<https://github.com/sfu-db/AreCELearnedYet>, MIT licence, `LICENSE.forest`). We rewrote them as SQL and moved the
constants to the stored form of the table (`../data/forest/README.md`): shifted by the lower end of the domain, lower
bounds rounded up and upper bounds rounded down, which is exact because every column holds integers. The answers
equal the cardinalities published with the benchmark.

**Census.** The Summary File 1 (SF1) query set on which the HDMM paper evaluates: McKenna, Miklau, Hay and
Machanavajjhala, "Optimizing Error of High-Dimensional Statistical Queries Under Differential Privacy", PVLDB
11(10): 1206-1219, 2018. It holds the counting queries behind the person tables of the 2010 Census Summary File 1:
each query counts the persons in one table cell, given by a sex, an Hispanic origin, a race condition and an age
group, any of which may be absent. `census.sql` states them over the stored codes (`../data/census/README.md`), in the
order of that query set and with its repetitions (4,039 distinct statements, 8 without a condition).
