# E2 — ablation on TPC-H: index families and private advisor (Figure 3, RQ1)

Two differences between PrivDex and SPECIAL are which indexes they can build and how they choose them. This experiment
changes one at a time, on the five TPC-H queries at scale factor 1:

| arm | index structure | selection | indexes it builds |
|---|---|---|---|
| SPECIAL+rule | SPECIAL index | SPECIAL's rule | `l_shipdate`, `o_orderdate`, `c_mktsegment` |
| SPECIAL+advisor | SPECIAL index | private advisor | `l_returnflag`, `o_orderdate`, `c_mktsegment` |
| IDX1+rule | IDX1-IDX3 | SPECIAL's rule | IDX1 on the columns and bins of SPECIAL+rule |
| PrivDex | IDX1-IDX3 | private advisor | IDX3 on `lineitem` and `orders`, IDX1 on `c_mktsegment` |

SPECIAL chooses the hottest attribute of a table by hand. To make this reproducible, "SPECIAL's rule" takes the column
of a table that most queries of the workload filter. It names one column, so among IDX1-IDX3 it can only build IDX1.
The advisor chose the designs in the table for all five seeds.

Every index has epsilon 2 and delta 1e-8; the advisor spends another epsilon of 1. The SPECIAL arm of
[E1](../e1_end_to_end/README.md) has epsilon 3 for its indexes, so its ratio to PrivDex is not the one shown here.

## Redraw the figure

```bash
python3 experiments/e2_ablation/plot.py      # out/figures/e2_ablation.pdf and .png
```

It prints two tables, one for each results file: the time of every query and arm, their sum, and the ratio of the sum
to that of the PrivDex runs in the same file.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Plans only** (no MPC). Plans and rows read do not depend on the machine, so they must equal the paper's records:

```bash
python3 experiments/run.py experiments/e2_ablation/spec.json --out out/e2_plans --plan-only \
    --cache-dir out/cache
diff <(cut -d, -f1-4,7,8 out/e2_plans/results.csv | sort -u) \
     <(zcat results/paper/e2_ablation_*.csv.gz | cut -d, -f1-4,7,8 | sort -u) && echo equal
```

With 12 CPUs this took 3 minutes per seed, half of them in the two advisor runs, and up to 2.3 GiB of memory.
To check one seed only, add `--seeds 1`, replace `diff` by `comm -23` and leave out `&& echo equal`. `comm` prints the
lines of your run that the records do not have, so it must print nothing.

**A small real run**, one service at a time:

```bash
python3 experiments/run.py experiments/e2_ablation/spec.json --out out/e2_small --seeds 1 --queries Q4,Q6,Q12 \
    --cache-dir out/cache
python3 experiments/e2_ablation/plot.py --results out/e2_small/results.csv
```

On 12 CPUs of an AMD EPYC 9655P, with the designs already in the cache, this took one hour and up to 64 GiB of memory.
All answers were right and all plans were those of the records. The three arms took 1,039 s, 1,072 s and 1,020 s (in the
order of the table), PrivDex 412 s, that is 2.5x to 2.6x. This ratio is not the paper's, because Q3 and Q10 are missing;
`Q6` alone takes a few minutes.

**The full run**, on a machine with at least 120 cores and 256 GB. As in the paper, one call per seed and query, and
the arms of a call run side by side:

```bash
OPTIONS="--jobs 3 --cpus-per-service 40 --threads 32 --cache-dir out/cache"
for seed in 1 2 3 4 5; do for query in Q3 Q4 Q6 Q10 Q12; do
  python3 experiments/run.py experiments/e2_ablation/spec.json $OPTIONS --seeds $seed --queries $query \
      --arms SPECIAL+rule,IDX1+rule,PrivDex --out out/e2_full/rule_s${seed}_$query
  python3 experiments/run.py experiments/e2_ablation/spec.json $OPTIONS --seeds $seed --queries $query \
      --arms SPECIAL+advisor,PrivDex --out out/e2_full/advisor_s${seed}_$query
done; done
python3 experiments/e2_ablation/plot.py --results out/e2_full/*/results.csv
```

If one of the 50 calls is missing, `plot.py` names it and draws nothing, because sums over different queries do not
compare.

In the paper's runs, Q3, Q4, Q6 and Q10 ran as in these calls. The slowest arms of the first calls add up to 3.2 hours
and those of the second calls to 2.2 hours. For Q12 all four arms ran side by side, with 32 CPUs each; the slowest add
up to 1.1 hours. The advisor and the index snapshots come on top. Three services together used up to 117 GiB, the four
of Q12 up to 141 GiB. The memory was sampled every 30 seconds. The advisor runs before the
services and needs 1.6 GiB.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). For Q3, Q4, Q6 and Q10 three
services ran side by side, for Q12 the four arms. The plans of the measured runs are those of this repository (checked:
125 of 125 plan hashes).

## Reading the records

`results/paper/e2_ablation_rule.csv.gz` holds the two arms with SPECIAL's rule, `e2_ablation_advisor.csv.gz` the arm
SPECIAL+advisor. Each file has the PrivDex runs that were timed next to its other arms, and every arm is compared with
the PrivDex runs of its own file. For Q12 these are the same runs in both files.

- **Q6** has the same plan under SPECIAL+advisor and PrivDex. It was timed once, and both arms have that time in the
  second file. The harness times it twice.
- All answers were compared with the true ones, those of Q10 in the first 16 of 20 rows.

## Files

- `spec.json` — the measured protocol
- [configs/README.md](configs/README.md) — the indexes of SPECIAL's rule, the advisor parameters for the SPECIAL index
- `plot.py` — prints the numbers and draws the figure
