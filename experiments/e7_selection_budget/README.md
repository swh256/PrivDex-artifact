# E7 — budget of the private selection (Figure 8, RQ3)

How does the selection budget eps_sel affect the design that the advisor selects? The advisor runs on the three
workloads of [E1](../e1_end_to_end/README.md) with eps_sel from 0.001 to 100 and 20 seeds. The budget of the indexes
stays at eps_idx = 2.

| method | name in the figure | noise |
|---|---|---|
| `PrivDex` | PrivDex | the advisor as it is: the noise is scaled to its sensitivity bound |
| `Naive` | Naive | gains are clipped to U, the workload's cost without an index, and the noise is scaled to U |

The relative cost of a selection is the predicted workload cost of the selected design over that of the design selected
without noise. **The experiment runs only the advisor**, on the plaintext tables. It needs no MPC.

## Redraw the figure

```bash
python3 experiments/e7_selection_budget/plot.py      # out/figures/e7_selection_budget.pdf and .png
```

It also prints the mean relative cost of every point. At the default eps_sel = 1, PrivDex selects the same design
as the selection without noise, for every workload and seed.

## Run it

`selections.py` writes one line per selection. The selections do not depend on the machine or on the number of threads,
so they must equal the paper's records:

```bash
python3 experiments/e7_selection_budget/selections.py --workloads census --jobs 4 --out out/e7/census.csv
diff out/e7/census.csv <(zcat results/paper/e7_selection_budget.csv.gz | grep -E '^(workload|census),') && echo equal
```

A part of the runs, and the figure from it:

```bash
python3 experiments/e7_selection_budget/selections.py --workloads forest --budgets 0.01,1 --seeds 1-2 --threads 12 \
    --out out/e7/forest_small.csv
comm -23 <(sort out/e7/forest_small.csv) <(zcat results/paper/e7_selection_budget.csv.gz | sort)    # prints nothing
python3 experiments/e7_selection_budget/plot.py --results out/e7/census.csv out/e7/forest_small.csv
```

Without `--workloads`, `--methods`, `--budgets` and `--seeds` the script makes all 1,080 selections. `--jobs` sets how
many run at once and `--threads` the threads of each. Times and memory of one selection on our server (AMD EPYC 9655P):

| workload | threads | `PrivDex` | `Naive` | memory |
|---|---|---|---|---|
| Census | 4 | 20 seconds | 20 seconds | 0.3 GiB |
| Forest | 12 | 3 minutes | 3 minutes | 0.3 GiB |
| TPC-H | 12 | 1 minute | 1 minute | 1.6 GiB |

The first command above took 29 minutes with 16 CPUs. With the code in this repository we repeated all 360 selections
on Census, seeds 1 and 2 on Forest, and 24 selections on TPC-H; all equal the records.

## Reading the records

`results/paper/e7_selection_budget.csv.gz` is in the format of `selections.py`:

| column | meaning |
|---|---|
| `workload` | `tpch`, `forest` or `census` |
| `method` | `PrivDex`, `Naive`, or `without noise` for the one reference line of a workload |
| `eps_sel` | budget of the selection |
| `seed` | label k = 1 to 20 stands for the random seed 0xF1100 + k; a seed gives the same random numbers for every budget |
| `predicted_cost` | the advisor's what-if cost of the workload under the selected design, with six digits |
| `indexes` | the selected design: table, index family and columns |

## Files

- `selections.py` — runs the advisor and writes the selections
- `plot.py` — prints the numbers and draws the figure
- `test_selections.py` — tests of the parameter files and of the shipped records:
  `python3 -m pytest experiments/e7_selection_budget`
