# E1 — end-to-end online time (Figure 2, RQ1)

Total online time of three workloads: five TPC-H queries at scale factor 1, 10,000 Forest queries and 4,151 Census
queries. The four systems run in the same engine and differ only in their indexes. The epsilon of an index holds for its
table; the epsilon of the selection covers all tables together. Every index has delta 1e-8.

| arm | index | epsilon |
|---|---|---|
| ORQ | none | none |
| Random | SPECIAL's index on one filter column per table, drawn anew for each seed | 3 for the index |
| SPECIAL | SPECIAL's index on the column that most queries of the workload filter | 3 for the index |
| PrivDex | chosen by the private advisor | 1 for the selection, 2 for the index |

The advisor chose the same design for all five seeds:

- TPC-H: IDX3 on `lineitem (l_orderkey, l_returnflag, l_receiptdate, l_shipmode, l_q12ok)`, IDX3 on
  `orders (o_orderkey, o_orderdate)`, IDX1 on `customer (c_mktsegment)`
- Forest: IDX2 on `(aspect, roads, shade_15)`
- Census: IDX2 on `(race, age)`

## Redraw the figure

```bash
python3 experiments/e1_end_to_end/plot.py      # writes out/figures/e1_end_to_end.pdf and .png
```

The script also prints the time of each arm, its ratio to PrivDex, how many queries use an index, and the time of each
TPC-H query. A ratio is the mean time of an arm over the mean time of PrivDex.

## Run it

[../README.md](../README.md) explains the options, the output and the protocol of the paper.

**Plans only**, without MPC. Plans and rows read do not depend on the machine, so they must equal the paper's records:

```bash
python3 experiments/run.py experiments/e1_end_to_end/spec_census.json --out out/e1_plans --plan-only \
    --cache-dir out/cache
diff <(cut -d, -f1-4,7,8 out/e1_plans/results.csv | sort -u) \
     <(zcat results/paper/e1_census.csv.gz | cut -d, -f1-4,7,8 | sort -u) && echo equal
```

`forest` and `tpch` work in the same way. With 32 CPUs this took 74 seconds for Census, 9 minutes for Forest, and 9
minutes and 2.3 GiB of memory for TPC-H.

**A small real run**, one service at a time:

```bash
OPTIONS="--seeds 1 --cache-dir out/cache"
python3 experiments/run.py experiments/e1_end_to_end/spec_census.json $OPTIONS --out out/e1_census --queries sample:10
python3 experiments/run.py experiments/e1_end_to_end/spec_forest.json $OPTIONS --out out/e1_forest --queries sample:20
python3 experiments/run.py experiments/e1_end_to_end/spec_tpch.json $OPTIONS --out out/e1_tpch \
    --arms ORQ,PrivDex --queries Q6,Q12
python3 experiments/e1_end_to_end/plot.py --results out/e1_{census,forest,tpch}/results.csv
```

On our server (AMD EPYC 9655P, 4 to 6 CPUs, advisor designs already in the cache) this took 6, 7 and 38 minutes and at
most 62 GiB of memory; the advisor adds the times listed in [../README.md](../README.md). All answers were right, and
plans and rows read equal the records. `plot.py` reports on stderr how much of the paper's records a run covers. A small
run has fewer queries, so its ratios are not those of the figure.

**The full run**, as measured, needs machines with 128 cores and 256 GB. The calls do not depend on each other and can
run on different machines:

```bash
OPTIONS="--jobs 4 --cpus-per-service 32 --cache-dir out/cache"
for seed in 1 2 3 4 5; do
  for workload in forest census; do for i in {1..16}; do
    python3 experiments/run.py experiments/e1_end_to_end/spec_$workload.json $OPTIONS \
        --seeds $seed --shard $i/16 --out out/e1_full/${workload}_s${seed}_$i
  done; done
  for query in Q3 Q4 Q6 Q10 Q12; do
    python3 experiments/run.py experiments/e1_end_to_end/spec_tpch.json $OPTIONS \
        --seeds $seed --queries $query --out out/e1_full/tpch_s${seed}_$query
  done
done
python3 experiments/e1_end_to_end/plot.py --results out/e1_full/*/results.csv
```

| workload | calls | time per call | all calls | peak memory, four services |
|---|---|---|---|---|
| TPC-H | 25 | 3 minutes (Q6) to 52 minutes (Q10) | 10.1 hours | 171 GiB (Q3) |
| Forest | 80 | 28 to 40 minutes | 40.5 hours | 16 GiB |
| Census | 80 | 21 to 37 minutes | 35.3 hours | 93 GiB |

The numbers are from the paper's run, for which the advisor had run before. Here the first call of a seed runs it too.
By default it takes all 128 CPUs; `--threads` limits them. On TPC-H it needs 1.6 GiB of memory.

## How it was measured

See ["How the paper's runs were made"](../README.md#how-the-papers-runs-were-made). The four arms ran side by side:

- The arms rotated over the four groups of 32 cores with the seed and the shard or query; the harness rotates them with
  the seed.
- The four arms started their first query together, 60 seconds after the last service was ready; in the harness every
  service waits 60 seconds on its own.

## Reading the records

`results/paper/e1_{tpch,forest,census}.csv.gz` hold one line per timed run, in whole milliseconds, so the shortest
Census queries show 0. Every answer was compared with the true one; for TPC-H these are the answers of the first run
(`answer_ok` is empty for run 2) and the first 16 of the 20 rows of Q10. The figure uses the mean of the two runs of
TPC-H. Where their times differ by less than a second, their order was not recorded.

- **TPC-H**: PrivDex gains most on Q10 (234 s against 1,112 s with SPECIAL), where its index on `lineitem` filters
  `l_returnflag`, and on Q12 (52 s against 705 s), where its indexes on `lineitem` and `orders` start with the order key
  and allow a bucket join.
- **Forest**: PrivDex uses its index for 8,131 of the 10,000 queries. The others do not filter the indexed columns or
  keep a large part of the table.
- **Census**: PrivDex uses its index for 4,127 of the 4,151 queries. The other 24 filter neither `race` nor `age`.
- **Random** depends on the drawn columns ([configs/README.md](configs/README.md)). On Census its time ranges from
  2,216 s with `age`, which is SPECIAL's column, to 19,541 s with `hispanic`.

The tables have 8,661,245 rows (TPC-H, 8 tables), 581,012 (Forest) and 3,373,378 (Census).

## Files

- `spec_tpch.json`, `spec_forest.json`, `spec_census.json` — the measured protocol, one spec per workload
- [configs/README.md](configs/README.md) — the indexes of SPECIAL and Random
- `plot.py` — prints the numbers and draws the figure
