# privdex_exp — the harness as a package

- `__init__.py` — the functions that the plot scripts import
- `spec.py` — reads and checks specs and query files; query selection, shards, seeds
- `runner.py` — the run: designs, snapshots, predicted plans, services, timed queries
- `service.py` — one MPC service: CPU and port slots, start-up, query protocol, clean-up of processes
- `plans.py` — plan hashes and rows read, from the planner tool and from service logs
- `results.py` — writes `results.csv` and reads it for the plots
- `plotting.py` — the look that the figures share: colors, text sizes, bar labels, files; needs Matplotlib
- `sweep.py` — the two-panel figure of E9 and the numbers in it; needs Matplotlib

A plot script reads its records like this (`parents[1]` is `experiments/`):

```python
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from privdex_exp import load_results, query_times, workload_times

# Also .csv.gz, also several shards at once. `paper` names the records behind the paper's figure.
rows = load_results(["results.csv"], paper=["paper.csv.gz"])
per_query = query_times(rows, "mean")           # (workload, query, arm, seed) -> ms, mean over the runs
per_workload = workload_times(rows, "median")   # (workload, arm) -> {seed: ms of all queries}
```

`load_results` refuses failed runs, wrong answers, duplicates and empty files. A run may cover only a part of the
paper's queries, arms or seeds; with `paper`, a warning on stderr then says how much. `query_times` refuses rows
without a time, as a `--plan-only` run writes them, and `workload_times` refuses arms or seeds that cover different
queries. `load_measurements` is for E2 and E6, where each results file has its own runs of the reference arm: it returns
one list of rows for each set of arms and refuses files that cover different queries or seeds. `Row.rows_read` is `None`
for a plan without an index scan.
