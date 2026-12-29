# results/paper/ — the records behind the paper's figures and Table 3

| file | figure | experiment | rows | content and run definition |
|---|---|---|---|---|
| `e1_tpch.csv.gz` | 2 | [E1](../../experiments/e1_end_to_end/README.md) | 200 | 5 queries x 4 arms x 5 seeds x 2 runs; fresh service per query, no warm-up; the figure uses the mean of the runs |
| `e1_forest.csv.gz` | 2 | E1 | 200,000 | 10,000 queries x 4 arms x 5 seeds; one run, no warm-up, 16 shards |
| `e1_census.csv.gz` | 2 | E1 | 83,020 | 4,151 queries x 4 arms x 5 seeds; as Forest |
| `e2_ablation_rule.csv.gz` | 3, 4 (b) | [E2](../../experiments/e2_ablation/README.md) | 75 | 5 queries x 3 arms x 5 seeds; fresh service per query, one run, no warm-up |
| `e2_ablation_advisor.csv.gz` | 3 | E2 | 50 | the same for 2 arms, with its own PrivDex runs; for Q12 those of the file above |
| `e3_tuples_read.csv.gz` | 4 (a) | [E3](../../experiments/e3_special_vs_idx1/README.md) | 50 | 5 queries x 2 arms x 5 seeds; rows read, no MPC |
| `e3_m1_time.csv.gz` | 4 (b) | E3 | 30 | 1 query x 2 arms x 5 seeds x 3 runs after one warm-up; the figure uses the median |
| `e4_index_families.csv.gz` | 5 | [E4](../../experiments/e4_index_families/README.md) | 80 | (a), (b): 2 queries x 4 arms x 5 seeds, rows read, no MPC. (c): 1 query x 4 arms x 5 seeds, 1 or 3 runs after one warm-up; the figure uses the median |
| `e5_scan_planning.csv` | 6 | [E5](../../experiments/e5_scan_planning/README.md) | 780 | 52 pairs of query and index x 5 seeds x 3 planners; rows read, no MPC |
| `e6_random_designs.csv.gz` | 7 | [E6](../../experiments/e6_advisor/README.md) | 550 | 5 queries x 22 designs x 5 seeds; fresh service per query, one run, no warm-up; designs with the same plan share one time |
| `e6_top_designs.csv.gz` | 7 | E6 | 450 | the same for 18 designs |
| `e6_predicted_costs.csv.gz` | 7 | E6 | 2,196 | predicted cost of every possible design for each query |
| `e7_selection_budget.csv.gz` | 8 | [E7](../../experiments/e7_selection_budget/README.md) | 1,083 | 3 workloads x 2 methods x 9 budgets x 20 seeds, and one selection without noise per workload; predicted costs, no MPC |
| `e8_tpch.csv.gz` | 9 | [E8](../../experiments/e8_index_budget/README.md) | 250 | 5 queries x 5 budgets x 5 seeds x 2 runs; as E1 |
| `e8_forest.csv.gz` | 9 | E8 | 250,000 | 10,000 queries x 5 budgets x 5 seeds; one run, no warm-up, 16 shards |
| `e8_census.csv.gz` | 9 | E8 | 103,775 | 4,151 queries x 5 budgets x 5 seeds; as Forest, 4 shards |
| `e9_granularity.csv.gz` | 10 | [E9](../../experiments/e9_granularity/README.md) | 75 | 15 arms x 5 seeds, each on one query; median of three runs after one warm-up |
| `e9_lineitem_rows.csv` | 10 (b) | E9 | 25 | the part of `rows_read` that belongs to `lineitem`, for each plan of `Q12_MAIL` |
| `offline_cost.csv` | Table 3 | [offline cost](../../experiments/offline_cost/README.md) | 15 | 3 workloads x 5 seeds; time and memory of secret sharing, advisor and index build, each alone on a node; no MPC |

**Columns.** `e5_*`, `e6_predicted_costs`, `e7_*`, `e9_lineitem_rows` and `offline_cost` have their own columns,
explained in the README of the experiment. All other files have the ten columns of `results.csv`
([experiments/README.md](../../experiments/README.md)).

**Seeds.** Label k stands for the random seed 0xF1100 + k; k is 1 to 5, and 1 to 20 in E7. It drives the noise in the
indexes and, for the arms with an advisor or a random choice, the selection.

**Plans.** For every line with a plan hash, the hash and `rows_read` equal those of a `--plan-only` run of this
repository, and the hash equals that of the measured plan. The counts without a time, in the files of Figures 4 (a), 5
(a, b) and 6, are those of this repository. The times were measured before the code was prepared for this repository;
the plans are the same.

**Hardware and protocol.** See
["How the paper's runs were made"](../../experiments/README.md#how-the-papers-runs-were-made).

**Answers.** `answer_ok` is true when the answer equals the true one. All compared answers were right. Compared were:

- `Q10` in all files: the first 16 of its 20 rows. `run.py` compares all 20.
- `e1_tpch` and `e8_tpch`: the first run. The field is empty for the second.
- `e3_m1_time` and `e4_index_families`: the first timed run of a service. The lines are sorted by time, so the field
  repeats this result for the other runs.
- `e9_granularity`: the first of the three runs behind a line.
