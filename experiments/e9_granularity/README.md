# E9 — granularity of the index (Figure 10, RQ4)

Three fixed indexes on TPC-H at scale factor 1, each with five grids and the index budget eps_idx = 2. The advisor does
not run.

- IDX1 on `lineitem (l_shipdate)`
- IDX2 on `lineitem (l_quantity, l_discount, l_shipdate)`
- IDX3 on `lineitem (l_orderkey, l_receiptdate, l_shipmode, l_q12ok)`, and IDX1 on `orders (o_orderkey)` for the bucket
  join

| step in the figure | -2 | -1 | default | +1 | +2 |
|---|---|---|---|---|---|
| `IDX1_bin*` on `Q6`: `rows_per_bin` ([meaning](configs/README.md)) | 1024 | 512 | 256 | 128 | 64 |
| ... bin width on `l_shipdate`, stored as the integer YYYYMMDD | 11 | 6 | 3 | 2 | 1 |
| `IDX2_bits*` on `Q6`: bits per attribute | 2 | 3 | 4 | 5 | 6 |
| `IDX3_bits*` on `Q12_MAIL`: bits per attribute | 1 | 2 | 3 | 4 | 5 |

`Q12_MAIL` is Q12 with the single ship mode MAIL. The default grid is the one that the advisor uses for these columns.
The figure shows (a) the online time over the default's and (b) the over-read: the rows of `lineitem` that the index
scans read, minus the rows that satisfy the query's predicates on the index's columns.

## Redraw the figure

```bash
python3 experiments/e9_granularity/plot.py      # out/figures/e9_granularity.pdf and .png
```

It also prints the numbers behind the figure. The paper quotes: with 1 bit per attribute (-2) the planner rejects IDX3's
bucket join and runs a plain join (hollow marker), and with 5 bits (+2) IDX3's over-read passes one million rows
(1,054,772 on average). IDX2 and IDX3 are fastest at the default.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper. The two queries have
different arms, so there is one spec for each.

**Plans only** (no MPC). Plans and rows read do not depend on the machine, so they must equal the paper's records:

```bash
OPTIONS="--plan-only --jobs 3 --cache-dir out/cache"
python3 experiments/run.py experiments/e9_granularity/spec_q6.json $OPTIONS --out out/e9_plans_q6
python3 experiments/run.py experiments/e9_granularity/spec_q12.json $OPTIONS --out out/e9_plans_q12
diff <(cat out/e9_plans_q*/results.csv | cut -d, -f1-4,7,8 | sort -u) \
     <(zcat results/paper/e9_granularity.csv.gz | cut -d, -f1-4,7,8 | sort -u) && echo equal
```

With 9 CPUs the two runs took 9 minutes; building an index needs 2.3 GiB of memory. All snapshots of a seed exist at the
same time. Each takes 4.7 to 5.0 GB of disk, so `Q6` needs 47 GB, less on a file system that shares unchanged blocks.

**A small real run**, one service at a time:

```bash
OPTIONS="--seeds 1 --cache-dir out/cache"
python3 experiments/run.py experiments/e9_granularity/spec_q6.json $OPTIONS --out out/e9_small_q6 \
    --arms IDX1_bin1024,IDX1_bin256,IDX2_bits2,IDX2_bits4
python3 experiments/run.py experiments/e9_granularity/spec_q12.json $OPTIONS --out out/e9_small_q12 \
    --arms IDX3_bits1,IDX3_bits3
python3 experiments/e9_granularity/plot.py --results out/e9_small_q*/results.csv
```

On 7 CPUs of a server with an AMD EPYC 9655P processor these runs took 8 minutes. A service needed at most 12 GiB of
memory, and 18 GiB for the plain join of `IDX3_bits1`. The answers were right, and plans and rows read equal the paper's
records. Medians: IDX1 4.32 s (1024) and 3.99 s (256), IDX2 1.84 s (2) and 0.84 s (4), IDX3 52.9 s (1) and 26.6 s (3).
The base snapshot existed already; building it takes 18 seconds more. Times and their ratios depend on the machine,
plans and rows read do not.

**The full run** with the layout of the paper's run, three services at a time with 40 CPUs each:

```bash
OPTIONS="--jobs 3 --cpus-per-service 40 --cache-dir out/cache"
python3 experiments/run.py experiments/e9_granularity/spec_q6.json --out out/e9_q6 $OPTIONS
python3 experiments/run.py experiments/e9_granularity/spec_q12.json --out out/e9_q12 $OPTIONS
python3 experiments/e9_granularity/plot.py --results out/e9_q*/results.csv
```

It needs 120 CPUs; the paper's run used up to 58 GiB of memory with this layout. There the services took 13 minutes for
`Q6` and 100 minutes for `Q12_MAIL`, summed over the five seeds and with their start-up; three at a time need a third of
that. Building the indexes comes on top. The plans are checked for all arms and seeds.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). Special here:

- One node per seed measured first the services of `Q12_MAIL`, then those of `Q6`, each group in random order. The
  harness rotates the arms with the seed instead.
- Ratios are taken per seed and then averaged over the seeds.
- The seed drives only the noise in the indexes.

## Reading the records

`results/paper/e9_granularity.csv.gz` holds one line per arm and seed: the median of the three timed executions,
computed from the recorded minimum, mean and maximum. The answer of the first one was compared with the true answer; all
were right.

- **`rows_read` of `Q12_MAIL`** adds up both tables, because a bucket join reads `orders` through an index too. The
  figure shows `lineitem` only. `plot.py` takes the split from the plans in the service logs, so leave `results.csv`
  next to the `logs/` of its run. For the paper's records the split is in `results/paper/e9_lineitem_rows.csv`. A
  plain join reads `orders` in full without an index; `plot.py` recognizes it by `rows_read` = rows of `lineitem`.
- **IDX1** reads about the same rows on every grid, so the grid hardly changes its work. In `IDX1_bin1024`, the last
  bin of 1994 reaches to January 8, 1995, which adds 19,888 rows; the other four grids cover the year of Q6 exactly.
- **IDX2**: the grid cells that Q6 touches hold 387,077, 278,290, 178,660, 178,660 and 171,131 rows from the coarsest
  to the finest grid, and 114,160 rows match. The scans read more rows than these cells hold because their bounds are
  noisy.
- **IDX3**: the bucket join has 4, 8, 16 and 32 buckets from step -1 to +2.

## Files

- `spec_q6.json`, `spec_q12.json` — the measured protocol
- [configs/README.md](configs/README.md) — the indexes
- `plot.py` — prints the numbers and draws the figure with [`sweep.py`](../privdex_exp/README.md)
