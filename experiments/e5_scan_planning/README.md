# E5 — scan planning (Figure 6, RQ2)

A query on several attributes becomes several key intervals in an index, and each interval becomes a range of rows
between two noisy bounds. Three planners decide which ranges are scanned:

- **DP-Planning** (PrivDex; `snap` in the code) joins neighbouring intervals unless the noisy bounds show that a cut
  saves rows. It also tries cuts at block boundaries inside a gap.
- **Separate** (`split_all`) scans one range per interval. Rows in the overlap of two ranges are read twice.
- **Merge All** (`merge_all`) scans one range from the first interval to the last.

The experiment counts the rows of these ranges for Q6 and the synthetic queries S1 to S8 on TPC-H at scale factor 1.
It is a count and needs no MPC run. Separate exists only for this count. To run queries with Merge All, start a
service by hand ([root README](../../README.md#use-the-system-by-hand)) with
`PRIVDEX_SCAN_PLANNER=merge_all` in its environment.

[`indexes.json`](indexes.json) lists the 18 indexes, 4 of family IDX2 and 14 of IDX3, and the queries counted on each:

- Q6, S1, S2 and S3 on five indexes over `l_shipdate`, `l_discount` and `l_quantity`; Q6 also on an IDX3 over seven
  attributes
- S4, S5 and S6 on seven indexes over `l_shipdate` and `l_receiptdate`
- S7 and S8 on five indexes of `orders`

In each of the two groups on `lineitem`, one IDX3 has `l_orderkey` in front of these attributes.

The bin widths are the advisor's for these attributes. In addition, S4 to S6 have both families on the grids of 6 and of
7 bits per attribute. Every index has epsilon 2 and delta 1e-8.

## Redraw the figure

```bash
python3 experiments/e5_scan_planning/plot.py      # out/figures/e5_scan_planning.pdf and .png
```

For one query, index and seed, the rows of a planner are divided by those of DP-Planning. A bar is the median over the
five seeds and then over the indexes of the query. Lookups with one key interval are left out, because every planner
scans the same range for them. The script prints the height of each bar. The paper quotes S1: Merge All reads 81 times
as many rows (80.97), and its bar is cut.

## Run it

[../README.md](../README.md) explains the shell and the output of `plot.py`; `run.py` is not needed here. With the
tables of `data/tpch/generate.py` in place, first make a snapshot of TPC-H without an index, then count:

```bash
build/privdex_mksnapshot --schema=data/tpch/sf1/schema.json --input=data/tpch/sf1 --output=out/tpch_sf1
python3 experiments/e5_scan_planning/count.py --snapshot out/tpch_sf1 --out out/e5/counts.csv
cmp out/e5/counts.csv results/paper/e5_scan_planning.csv && echo equal
```

With 12 CPUs the snapshot took 16 to 27 seconds and the count 3 minutes. The snapshot needs 2.7 GB of disk. The count
builds 4 indexes at a time (`--jobs`), each with up to 2.4 GiB of memory, and needs 7.5 GiB of disk next to the output
file while it runs.

A small count takes seconds, and `plot.py` draws what it finds:

```bash
python3 experiments/e5_scan_planning/count.py --snapshot out/tpch_sf1 --out out/e5_small/counts.csv \
    --queries S7,S8 --seeds 1
python3 experiments/e5_scan_planning/plot.py --results out/e5_small/counts.csv
```

## How it was measured

Nothing was timed. The counts depend on the data, the index and the seed, not on the machine.
`results/paper/e5_scan_planning.csv` is the output of `count.py`.

## Reading the records

| column | meaning |
|---|---|
| `query` | Q6 or S1 to S8, see `workloads/micro.sql` |
| `index` | family and indexed attributes in key order, each with its bin width |
| `seed` | label k stands for the random seed 0xF1100 + k of the noise |
| `planner` | DP-Planning, Separate or Merge All |
| `key_intervals` | disjoint key intervals of the query in this index, the same for all planners |
| `scans` | ranges that the planner scans |
| `rows_read` | total length of these ranges; a row in two ranges counts twice |

- No planner reads fewer rows than DP-Planning in any lookup. On S5 it chooses a
  single range, like Merge All, on four of the seven indexes; on the other three Merge All reads 3.05 to 3.39 times as
  many rows.
- The counts of DP-Planning for Q6 on the first two indexes are the tuples read of IDX2 and IDX3 in
  [E4 (b)](../e4_index_families/README.md).

## Files

- `count.py` — builds the indexes and counts the rows
- `indexes.json` — the indexes: `kind` as in [docs/indexes.md](../../docs/indexes.md), then the attributes in key order
  with their bin widths
- `plot.py` — prints the numbers and draws the figure
- `test_count.py` — tests of the query parser and of the shipped file: `python3 -m pytest experiments/e5_scan_planning`
