# E3 — SPECIAL index and IDX1 on the same columns and bins (Figure 4, RQ1)

Both indexes sort a table by one column and publish noisy counts of the same bins, with epsilon 2 and delta 1e-8. They
differ in how a range finds its rows. The SPECIAL index has one noisy count per bin and adds up all counts before the
range, so its error grows with the range's position in the domain. IDX1 has a tree of noisy counts and adds up a
logarithmic number of them.

- **(a)** Tuples read for one month of `l_shipdate`, September of 1992, 1994, 1995, 1996 and 1997 (TPC-H at scale
  factor 1). This needs no MPC: the count follows from the index and the query.
- **(b)** Online time of the SPECIAL index over that of IDX1 for the query of September 1995, called M1, and for the
  TPC-H workload of five queries.

The arms are `SPECIAL+rule` and `IDX1+rule` of the [ablation](../e2_ablation/README.md), with the same index
configurations. Its spec also measures the TPC-H bar of (b).

## Redraw the figure

```bash
python3 experiments/e3_special_vs_idx1/plot.py      # out/figures/e3_special_vs_idx1.pdf and .png
```

It prints the tuple counts, the number of matching tuples (from `workloads/matching_rows.json`), the times and the
ratios.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Panel (a)**, plans only. The counts do not depend on the machine, so they must equal the paper's records:

```bash
python3 experiments/run.py experiments/e3_special_vs_idx1/spec.json --out out/e3_tuples --plan-only --jobs 3 \
    --cache-dir out/cache
diff <(sort out/e3_tuples/results.csv) <(zcat results/paper/e3_tuples_read.csv.gz | sort) && echo equal
```

With 12 CPUs this took less than two minutes.

**A small real run**: M1 in panel (b) with one seed, then the figure from your own counts and times:

```bash
python3 experiments/run.py experiments/e3_special_vs_idx1/spec.json --out out/e3_m1 --queries M1 --seeds 1 \
    --cache-dir out/cache
python3 experiments/e3_special_vs_idx1/plot.py \
    --results out/e3_tuples/results.csv out/e3_m1/results.csv results/paper/e2_ablation_rule.csv.gz
```

On 12 CPUs of an AMD EPYC 9655P this took about a minute and 9 GiB of memory for a service. It gave the right answers
and the recorded plans. The medians were 2,020 ms with the SPECIAL index and 321 ms with IDX1. The last file gives the
TPC-H bar from the paper's records.

**The full run** of M1 is the same with all seeds (leave out `--seeds 1`) and, as for the paper, with
`--jobs 2 --cpus-per-service 40`. To measure the TPC-H bar too, make the first of the two calls in the full run of the
[ablation](../e2_ablation/README.md) and pass `out/e2_full/rule_*/results.csv` instead of the last file.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). Special here:

- The plans of the measured runs are those of this repository (checked: 50 of 50 plan hashes and counts for (a), 10 of
  10 for M1).
- The advisor does not run, so a seed drives only the noise in the indexes.

## Reading the records

- `results/paper/e3_tuples_read.csv.gz` holds the counts of (a), without times.
- `results/paper/e3_m1_time.csv.gz` holds M1's times. The benchmark client kept the minimum, mean and maximum of the
  three runs. Every run counts whole milliseconds, so the median follows from these. Runs 1, 2 and 3 are therefore the
  fastest, the median and the slowest. The client compared the answer of the first timed run with the true one; all were
  right, and `answer_ok` repeats this for the other two runs.
- `results/paper/e2_ablation_rule.csv.gz` holds the times of the TPC-H workload, which are those of the ablation. Its
  PrivDex lines are not used here.
- **TPC-H in (b)**: the two indexes differ in the scan. In Q6, where the scan dominates, IDX1 takes 3.4 s and the
  SPECIAL index 5.1 s. The other four queries spend most of their time in joins and aggregation, so the ratio for the
  workload is close to 1.

## Files

- `spec.json` — the measured protocol of M1
- `plot.py` — prints the numbers and draws the figure
