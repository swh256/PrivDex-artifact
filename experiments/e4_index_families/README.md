# E4 — index families (Figure 5, RQ2)

One query for each of three patterns, on TPC-H at scale factor 1, under ORQ (no index), IDX1, IDX2 and IDX3:

| panel | query | shows |
|---|---|---|
| (a) | `M1`: one month of `l_shipdate` | tuples read |
| (b) | `Q6`: ranges on three attributes | tuples read |
| (c) | `Q12_MAIL`: filter, then join; Q12 with the single ship mode MAIL | online time |

The indexes are fixed and listed in [configs/README.md](configs/README.md); the advisor does not run. (a) and (b) use
the same three indexes: IDX1 on `l_shipdate`, IDX2 and IDX3 on the three attributes of Q6. In (c), IDX1 holds only the
join key, IDX2 only the filter attributes, and IDX3 the join key and then the filter attributes. Every index has
epsilon 2 and delta 1e-8.

Tuples read are the rows that the index scans of the plan read. A plan without an index scan reads the whole table,
so the bar of ORQ in (a) and (b) is the size of `lineitem`, 6,001,215 rows. The counts follow from the plan alone and
need no MPC.

## Redraw the figure

```bash
python3 experiments/e4_index_families/plot.py      # out/figures/e4_index_families.pdf and .png
```

It prints every bar, its label and the range over the seeds. The paper quotes the labels of ORQ: 72.2x (M1), 30.9x (Q6)
and 17.8x (Q12) the lowest bar.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Plans only** (no MPC): all of (a) and (b), and the plans of (c). Plans and rows read do not depend on the machine,
so they must equal the paper's records:

```bash
E4=experiments/e4_index_families
OPTIONS="--plan-only --jobs 3 --cache-dir out/cache"
python3 experiments/run.py $E4/spec_tuples.json $OPTIONS --out out/e4_ab
python3 experiments/run.py $E4/spec_q12_long.json $OPTIONS --out out/e4_plans_long
python3 experiments/run.py $E4/spec_q12_short.json $OPTIONS --out out/e4_plans_short
diff <(cat out/e4_ab/results.csv out/e4_plans_*/results.csv | cut -d, -f1-4,7,8 | sort -u) \
     <(zcat results/paper/e4_index_families.csv.gz | cut -d, -f1-4,7,8 | sort -u) && echo equal
```

With 12 CPUs they took 80, 50 and 81 seconds, and the largest process used 2.3 GiB of memory. The very first run on
TPC-H also builds the base snapshot, which takes 16 to 27 seconds.

**A small real run**: panel (c) for one seed, one service at a time. Panels (a) and (b) come from the commands above:

```bash
E4=experiments/e4_index_families
OPTIONS="--seeds 1 --cache-dir out/cache"
python3 experiments/run.py $E4/spec_q12_long.json $OPTIONS --out out/e4_long_s1
python3 experiments/run.py $E4/spec_q12_short.json $OPTIONS --out out/e4_short_s1
python3 $E4/plot.py --results out/e4_ab/results.csv out/e4_long_s1/results.csv out/e4_short_s1/results.csv
```

On our server (AMD EPYC 9655P, 12 CPUs for the service) this took 56 minutes, 50 of them for the first command. The
median times were 743 s for ORQ (peak memory 62 GiB), 666 s for IDX1 (53 GiB), 49.1 s for IDX2 (17 GiB) and 29.1 s
for IDX3 (8 GiB). All answers were right. ORQ took 25.5x the time of IDX3.

**The full run** of (c) is the same without `--seeds 1`. On a machine with 128 cores and 256 GB, add
`--jobs 2 --cpus-per-service 40` to run the two arms of a call side by side. Allow 30 minutes for a seed on such a
node. There are two specs because ORQ and IDX1 are timed once and the two faster arms three times, as for the paper.

`spec_tuples.json` without `--plan-only` also times M1 and Q6. The figure does not use these times.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). Special here:

- After the warm-up, ORQ and IDX1 ran once and IDX2 and IDX3 three times.
- The plans of the measured runs are those of this repository (checked: 60 of 60 plan hashes, and the rows read of all
  45 plans with an index scan).

## Reading the records

`results/paper/e4_index_families.csv.gz` has the lines of a `--plan-only` run of this repository for M1 and Q6, and
one line per timed run for `Q12_MAIL`. The answer of the first timed run of every service was compared with the true
one. All were right, and `answer_ok` repeats this for the other runs.

- The benchmark client kept the minimum, mean and maximum of three runs, and the middle run follows from them. So runs
  1, 2 and 3 of IDX2 and IDX3 are the fastest, the median and the slowest. All times are whole milliseconds.
- `rows_read` of `Q12_MAIL` adds up both tables for IDX1 and IDX3, because a bucket join also reads `orders` through an
  index. IDX2 reads `orders` in full, which `rows_read` leaves out.
- Each seed ran on its own node.

## Files

- `spec_tuples.json` — panels (a) and (b)
- `spec_q12_long.json`, `spec_q12_short.json` — panel (c): ORQ and IDX1; IDX2 and IDX3
- [configs/README.md](configs/README.md) — the indexes
- `plot.py` — prints the numbers and draws the figure
