# E8 — budget of the indexes (Figure 9, RQ4)

How does the index budget eps_idx affect the online time of a whole workload? The three workloads of
[E1](../e1_end_to_end/README.md) run with eps_idx = 0.5, 1, 2, 4 and 8. The advisor selects again at every budget. The
selection budget stays at eps_sel = 1, because it hardly changes the design unless it is very small
([E7](../e7_selection_budget/README.md)). The arm `PrivDex_eps2` is the PrivDex of E1.

## Redraw the figure

```bash
python3 experiments/e8_index_budget/plot.py      # out/figures/e8_index_budget.pdf and .png
```

It also prints the numbers behind the figure: mean time, its ratio to eps_idx = 2 with a 95% interval over the seeds,
the rows that the index scans read relative to eps_idx = 2, and how many queries use an index. The paper
quotes: from 0.5 to 2 the time falls by 13% (TPC-H), 7% (Forest) and 28% (Census), and from 2 to 8 by another 4% to 8%.

On TPC-H and Census the advisor picks the same columns and index families in 49 of 50 runs. The exception is TPC-H,
eps_idx = 8, seed 1. `designs/` of a plan run holds all designs.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Plans only** (no MPC). Designs, plans and rows read do not depend on the machine, so they must equal the paper's
records:

```bash
python3 experiments/run.py experiments/e8_index_budget/spec_census.json --out out/e8_plans --plan-only \
    --cache-dir out/cache
diff <(cut -d, -f1-4,7,8 out/e8_plans/results.csv | sort -u) \
     <(zcat results/paper/e8_census.csv.gz | cut -d, -f1-4,7,8 | sort -u) && echo equal
```

`forest` and `tpch` work in the same way. This took 5 minutes for Census with 16 CPUs and `--jobs 2`, 18 minutes and 2.3
GiB of memory for TPC-H with 32 CPUs and `--jobs 2`, and 34 minutes for Forest with 32 CPUs. The advisor takes most of
it.

**A small real run**, one service at a time:

```bash
OPTIONS="--seeds 1 --cache-dir out/cache --arms PrivDex_eps0.5,PrivDex_eps2,PrivDex_eps8"
python3 experiments/run.py experiments/e8_index_budget/spec_census.json $OPTIONS --out out/e8_census --queries sample:300
python3 experiments/run.py experiments/e8_index_budget/spec_forest.json $OPTIONS --out out/e8_forest --queries sample:20
python3 experiments/run.py experiments/e8_index_budget/spec_tpch.json $OPTIONS --out out/e8_tpch --queries Q6,Q12
python3 experiments/e8_index_budget/plot.py --results out/e8_{census,forest,tpch}/results.csv
```

On 6 CPUs of a server with an AMD EPYC 9655P processor, with the advisor's designs already in the cache, this took 6, 4
and 15 minutes and at most 48 GiB of memory (Q6, which uses no index). All answers were right, and plans and rows read
equal the records. A small run has fewer queries and one seed, so its ratios are not those of the figure.

**The full run** needs machines with 128 cores and 256 GB. The calls do not depend on each other and can run on
different machines:

```bash
OPTIONS="--cpus-per-service 32 --cache-dir out/cache"
for seed in 1 2 3 4 5; do
  for i in {1..16}; do
    python3 experiments/run.py experiments/e8_index_budget/spec_forest.json $OPTIONS --jobs 4 \
        --seeds $seed --shard $i/16 --out out/e8_full/forest_s${seed}_$i
  done
  for i in {1..4}; do
    python3 experiments/run.py experiments/e8_index_budget/spec_census.json $OPTIONS --jobs 4 \
        --seeds $seed --shard $i/4 --out out/e8_full/census_s${seed}_$i
  done
  for query in Q3 Q4 Q6 Q10 Q12; do
    python3 experiments/run.py experiments/e8_index_budget/spec_tpch.json $OPTIONS --jobs 3 \
        --seeds $seed --queries $query --out out/e8_full/tpch_s${seed}_$query
  done
done
python3 experiments/e8_index_budget/plot.py --results out/e8_full/*/results.csv
```

The paper's run used one node of 128 cores for 32 hours: 19.0 for Forest, 2.2 for Census and 10.9 for TPC-H. Its peak
memory was 165 GiB, for three services of Q3.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). Special here:

- **Forest and Census**: four services ran side by side on different parts of the workload, each on its own 32 cores.
  In five passes the budgets rotated over the parts, so every query ran on the same cores of the same node under all
  budgets. The harness runs the five budgets on the same part instead, four at a time.
- **TPC-H**: one node per query and seed. Three services ran side by side, first with three of the budgets, then with
  the other two and one more service as equal load. The places of the budgets rotated with the seed.
- For one seed and one design, the noise of all budgets comes from the same random numbers and grows with 1/eps_idx.

## Reading the records

`results/paper/e8_{tpch,forest,census}.csv.gz` have the form of E1's records: one line per timed run, in whole
milliseconds, and two runs for TPC-H. Of these, the answer of the first was compared with the true one.
Where their times differ by less than a second, their order was not recorded.

- **The figure** uses all records of the five seeds.
- **TPC-H**: Q3 takes about 60% of the time.
- **Forest, rows read**: they depend on the design too. At 4 and 8 some designs index two of the three columns, and more
  queries run without an index.
- **eps_idx = 2** was measured again together with the other budgets, so its times are not exactly those of E1.

## Files

- `spec_tpch.json`, `spec_forest.json`, `spec_census.json` — the measured protocol, one spec per workload
- [configs/README.md](configs/README.md) — the advisor's parameters
- `plot.py` — prints the numbers and draws the figure
- `test_index_budget.py` — tests of the parameters, the records and the numbers
