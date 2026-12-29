# E6 — the advisor's design against other designs (Figure 7, RQ3)

Does the private advisor select a good design, and does its cost model rank designs well? The experiment runs the five
TPC-H queries at scale factor 1 under 39 index designs and compares measured times with predicted costs. A design has
at most one index per table.

| arm | design |
|---|---|
| Advisor | the advisor's: IDX3 on `lineitem` and `orders`, both starting with the order key, and IDX1 on `c_mktsegment` |
| Empty | no index |
| R01 ... R20 | random: one candidate index for each of the three tables |
| T01 ... T17 | the designs with the next lowest predicted cost: all that lie within 15 % of the advisor's |

The advisor generates 5 candidate indexes for `customer`, 60 for `lineitem` and 5 for `orders`. With "no index" as one
more choice per table, 6 x 61 x 6 = 2,196 designs are possible. The predicted cost of a design is the sum of the
advisor's what-if costs of the five queries. Indexes have epsilon 2 and delta 1e-8; the selection has epsilon 1.

## Redraw the figure

```bash
python3 experiments/e6_advisor/plot.py      # out/figures/e6_advisor.pdf and .png
```

It also prints cost and time of every design and the numbers in the paper's text. Every time is divided by that of the
advisor's design in the same results file. For the random designs and the empty one, figure and text give the ratio of
the means over the seeds. For the T designs, the text gives the mean of the five ratios, one per seed, because the
confidence interval belongs to it. The two differ by less than 0.01.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Selection, random draw and predicted costs.** `designs.py` calls `build/privdex_advisor` on the plaintext tables; no
MPC runs.

```bash
# The design that the advisor selects, without noise and with 20 random seeds.
python3 experiments/e6_advisor/designs.py select --out out/e6_select --jobs 12

# The random designs. Seed k draws with Python's random.Random(0xF1100 + k), uniformly for each table.
python3 experiments/e6_advisor/designs.py draw --out out/e6_random --jobs 12
diff out/e6_random experiments/e6_advisor/configs | grep -v '^Only in experiments'    # prints nothing

# The predicted costs of the 39 designs, and of all 2,196.
python3 experiments/e6_advisor/designs.py price --out out/e6_costs.csv --jobs 12
python3 experiments/e6_advisor/designs.py price --all --out out/e6_costs_all.csv --jobs 12
cmp out/e6_costs_all.csv <(zcat results/paper/e6_predicted_costs.csv.gz) && echo equal
```

| command | time with 12 CPUs of an AMD EPYC 9655P | peak memory |
|---|---|---|
| `select` | 1.5 minutes without noise, then as long per seed | 1.6 GiB |
| `draw` | 1.5 minutes | 13 GiB (12 processes) |
| `price` | 1 minute | 11 GiB (12 processes) |
| `price --all` | 38 minutes | 13 GiB (12 processes) |

In the paper's runs, each of the 20 seeds selected the design in `configs/Advisor.json`, and so does the selection
without noise. The random draw and all 2,196 costs come out as in the paper's records.

**Plans only** (no MPC). Plans and rows read do not depend on the machine, so they must equal the paper's records:

```bash
for set in random top; do
  python3 experiments/run.py experiments/e6_advisor/spec_$set.json --out out/e6_plans_$set --plan-only --jobs 4 \
      --cache-dir out/cache
  diff <(cut -d, -f1-4,7,8 out/e6_plans_$set/results.csv | sort) \
       <(zcat results/paper/e6_${set}_designs.csv.gz | cut -d, -f1-4,7,8 | sort) && echo equal
done
```

With 12 CPUs this took 8 and 9 minutes. All index snapshots of a seed exist at the same time. They take 105 GB for
`random` and 90 GB for `top`, less where the file system lets copies share unchanged blocks, and the base snapshot takes
2.7 GB more.

**A small real run**, one service at a time:

```bash
python3 experiments/run.py experiments/e6_advisor/spec_random.json --out out/e6_small --seeds 1 \
    --arms Advisor,Empty,R04,R14 --queries Q6,Q12 --cache-dir out/cache
python3 experiments/e6_advisor/plot.py --results out/e6_small/results.csv
```

This took 22 minutes with 12 CPUs of an AMD EPYC 9655P and up to 62 GiB of memory. All answers were right, and all plans
equal the paper's records. For a partial run, the script also adds up the predicted costs of the measured queries only.

**The full run** as it was measured, on nodes with 128 cores and 256 GB: one call per seed and query. The calls are
independent of each other and can run on different nodes.

```bash
OPTIONS="--jobs 4 --cpus-per-service 32 --cache-dir out/cache"
for set in random top; do for seed in 1 2 3 4 5; do for query in Q3 Q4 Q6 Q10 Q12; do
  python3 experiments/run.py experiments/e6_advisor/spec_$set.json $OPTIONS \
      --seeds $seed --queries $query --out out/e6_full/${set}_s${seed}_$query
done; done; done
python3 experiments/e6_advisor/plot.py --results out/e6_full/*/results.csv
```

| spec | minutes per call: Q3 | Q4 | Q6 | Q10 | Q12 | node-hours | peak memory of the four services |
|---|---|---|---|---|---|---|---|
| random | 86-119 | 30-31 | 6 | 101-109 | 13-14 | 21.0 | 169 GiB (Q3) |
| top | 70-78 | 23-30 | 6 | 23-26 | 14-19 | 12.2 | 138 GiB (Q4) |

These are the times of the paper's runs. One service alone used up to 66 GiB. The harness does not check whether four
such services fit into memory; use `--jobs 3` if they do not. A call also needs disk space: 5.0 GB for each design,
105 GB for `spec_random.json`, and less where the file system lets copies share unchanged blocks.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). Special here:

- All designs of a seed and query ran on the same node. The seed changes only the noise in the indexes, because the
  advisor selected the same design for all seeds.
- The R designs and the T designs were measured in two sets, each with its own runs of the advisor's design.
- The paper's runs timed the designs in shuffled groups of four; the harness starts the next design as soon as a service
  ends.

## Reading the records

`results/paper/e6_random_designs.csv.gz` and `e6_top_designs.csv.gz` hold one line per design, query and seed. Times
are whole milliseconds. All answers were compared with the true ones, those of Q10 in the first 16 of 20 rows.

- **Shared times.** Many designs give a query the same plan. Such a plan was timed once per seed, and all its designs
  got that time (`"share_identical_plans": true`). So the 550 lines of the first file come from 350 executions and the
  450 of the second from 325. The indexes of a design are built one after another from one random stream, so the same
  index can have different noise in two designs. Number of different plans, the same for every seed:

  | spec | designs | Q3 | Q4 | Q6 | Q10 | Q12 |
  |---|---|---|---|---|---|---|
  | random | 22 | 19 | 17 | 10 | 20 | 4 |
  | top | 18 | 18 | 15 | 11 | 15 | 6 |

- The advisor's design is the fastest of the 22 for the sum of the five queries, which is what the advisor optimizes.

`e6_predicted_costs.csv.gz` lists all 2,196 designs, the cheapest first: name (if measured), index on each table, and
what-if cost of each query.

## Files

- `spec_random.json` — the measured protocol for Advisor, Empty and R01 to R20
- `spec_top.json` — the same for Advisor and T01 to T17
- [configs/README.md](configs/README.md) — the designs
- `designs.py` — selection, random draw and predicted costs
- `plot.py` — prints the numbers and draws the figure
