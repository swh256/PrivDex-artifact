# tools/calibration/ — constants of the cost model

The advisor and the planner compare plans by a cost in units of one row-wise step. The ratios of the
other operators to that step depend on the machine:

| constant | operator | where it is set |
|---|---|---|
| `c_pair` | pairwise join, per pair | advisor parameter file |
| `c_q` | sort, per n log2 n | advisor parameter file and `PRIVDEX_SORT_COST_RATIO` |
| `c_compact` | compaction, per row | advisor parameter file and `PRIVDEX_COMPACT_COST_RATIO` |

The unit, `c_row`, is the paper's c_tup, and `c_q` is its c_sort.

- `calibrate_cost_model.py` — runs the two programs below at several sizes, fits the constants and prints
  them in both forms. `--quick` uses small sizes to try the script; its constants are not meaningful.
- `cost_model_calibrate_main.cpp` — `privdex_cost_model_calibrate`: times the filter and the pairwise join.
- `sort_bench_main.cpp` — `privdex_sort_bench`: times the secure sort and the compaction.

The experiments use c_pair 0.4329, c_q 2.889 and c_compact 4.85, measured on the CPU nodes the paper's
runs used. Keep these values to reproduce the paper's designs and plans. With other constants the
advisor may select other indexes, and the planner may switch plans at other points.
