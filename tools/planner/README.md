# tools/planner/ — plans and scan windows without MPC

Both programs read a snapshot's metadata only (manifest and released noisy trees, no shares) and print
JSON Lines. They run the service's own code, so their plans are the ones the service executes.

- `plan_dump_main.cpp` — `privdex_plan_dump`: the lowered plan of every statement of a query file (see below).
  Needs `PRIVDEX_SORT_COST_RATIO` and `PRIVDEX_COMPACT_COST_RATIO`, like the service in the experiments.
- `probe_dump_main.cpp` — `privdex_probe_dump`: the windows and rows read by every scan planner (`snap` =
  DP-Planning, `merge_all` = Merge All, `split_all` = Separate, and `endpoint`) for one box on one
  `hilbert` or `lex_composite` index. After a header line, every planner has one line. `logical_intervals` are the
  key intervals of the box, `windows` the ranges of rows, and `rows_read_sum` their sum; `rows_read_union` counts
  a row in two ranges once.
- `test_plan_dump.py`, `test_probe_dump.py` — tests on small generated snapshots; also run by ctest.

## Output of `privdex_plan_dump`

The first line describes the input: snapshot, tables with their row counts, indexes, cost constants, `PRIVDEX_*`
variables, query file. Then every statement has one line:

| key | content |
|---|---|
| `query`, `status`, `error_code`, `error` | Name of the statement, `ok` or `error`, and the message of a statement without a plan. |
| `steps_fnv64`, `steps` | A 64-bit hash of the plan's steps, and their number. For an index scan the hash covers the number of ranges and of rows, not the offsets. |
| `gather_steps` | One entry per index scan: index (`aux`), table (`base`), ranges of rows as offset and length (`windows`), their sum (`rows`), and the bucket of a bucket join (`bucket`, -1 outside one). |
| `price`, `step_prices`, `step_price_check` | The predicted cost, the part of every step that costs something, and whether the parts add up. |
| `bucket_joins`, `aux_rewrites` | What the planner decided about bucket joins and index scans, and why. |
| `sites`, `price_check` | Number of joins that could be bucket joins, and whether the price that the planner compared for this plan equals `price`. |
| `route` | Always `orq`, the operators that the experiments use. |
