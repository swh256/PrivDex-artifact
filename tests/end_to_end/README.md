# tests/end_to_end/ — MPC answers against plaintext answers

- `run_end_to_end.py` — generates a small star schema (4,000 sales, 64 customers, 32 items), shares
  it with `privdex_mksnapshot`, and makes four more snapshots with `privdex_mkindex`, one each for
  IDX1, IDX2, IDX3 and SPECIAL's index. It starts the three-rank service on each snapshot and
  requires the rows SQLite returns for every query. It also requires that each index is used by at
  least one plan.
- `queries.sql` — the queries; add one by adding a `-- name:` block (no expected answer needed).

```bash
python3 tests/end_to_end/run_end_to_end.py [--build-dir build] [--keep DIR]
```

It is also the ctest test `end_to_end`. The service runs with fixed multiplication triples, as in the
experiments, and the test takes about 20 seconds. `--bmt-method=bmt_jit` generates the triples by
oblivious transfer instead, which takes longer.
