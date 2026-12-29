# One-time offline cost (Table 3, RQ3)

What does PrivDex cost before the first query? For the three workloads of [E1](../e1_end_to_end/README.md), this
experiment measures the steps that the data owner runs once, on the plaintext tables. **No MPC runs.**

| step | program | what it does |
|---|---|---|
| `sharing` | `privdex_mksnapshot` | splits the tables into secret shares; every compared system needs this step |
| `advisor` | `privdex_advisor` | selects the indexes for the workload |
| `build` | `privdex_mkindex` | builds the selected indexes and adds them to the shares |

## Print the table

```bash
python3 experiments/offline_cost/table.py      # also writes out/figures/offline_cost.tex
```

| column | meaning |
|---|---|
| Advisor runtime | wall time of `privdex_advisor`, mean of the seeds |
| Peak memory | largest resident memory of `privdex_advisor` and `privdex_mkindex` over all seeds; 1 GB is 10^9 bytes |
| Index build | wall time of `privdex_mkindex`, mean of the seeds |
| Index storage | what the indexes add on each server besides the table itself: a tree with a lower and an upper bound per node, 4 bytes each |
| Saved time | online time of ORQ minus that of PrivDex for one run of the workload, from the records of E1 |

Below the table, the script prints for each workload the number of candidate indexes and the time of the secret
sharing. Candidates are the single indexes that the advisor compares; a design combines at most one of them for each
table. TPC-H has 60 candidates on `lineitem`, 5 on `orders` and 5 on `customer`. With at most one index per table they
form the 61 x 6 x 6 = 2,196 designs of [E6](../e6_advisor/README.md).

## Run it

```bash
python3 experiments/offline_cost/measure.py --out out/offline                       # all: 17 minutes
python3 experiments/offline_cost/measure.py --out out/offline_census --workloads census --seeds 1    # 15 seconds
python3 experiments/offline_cost/table.py --results out/offline/offline_cost.csv
```

Every step runs alone, on the first 32 CPUs that the process may use; `taskset -c LIST` before the command chooses
others. The advisor gets 32 threads. With fewer than 32 CPUs, add `--threads N`; the selected designs do not depend on
it. The input files are read once before each measurement, so no time includes the first read of the disk. The snapshot
of TPC-H takes up to 5.0 GB below `--out`; it is deleted after each index build.

The selected designs do not depend on the machine, so they must equal those of the paper's records:

```bash
diff <(cut -d, -f1-3,13,14 out/offline/offline_cost.csv | sort) \
     <(cut -d, -f1-3,13,14 results/paper/offline_cost.csv | sort) && echo equal
```

## Reading the records

`results/paper/offline_cost.csv` is the `offline_cost.csv` of the paper's run: 3 workloads x 5 seeds.

| column | meaning |
|---|---|
| `workload`, `seed` | `tpch`, `forest` or `census`; label k stands for the random seed 0xF1100 + k |
| `candidates` | number of candidate indexes |
| `sharing_s`, `advisor_s`, `build_s` | wall time of the step in seconds |
| `*_cpu_s` | CPU time of the step, over all its threads |
| `*_peak_mib` | largest resident memory of the step in MiB |
| `index_storage_bytes` | as in the table |
| `design_sha256` | SHA-256 of the design file; for every seed it is the design that E1 measured |

The times were measured on one node of NCSA Delta (two AMD EPYC 7763, 128 cores, 256 GB), with nothing else on the
node. On our server (AMD EPYC 9655P) the advisor took 43 to 66 seconds for TPC-H, 100 to
113 for Forest and 12 to 15 for Census.

**Index storage and the sorted table.** An index sorts its table and adds no rows, so a table needs to be stored only
once, in the order of its index. The index storage leaves the table out. The snapshots of this repository hold an
indexed table in both orders, the original one and that of the index.

## Files

- `measure.py` — runs the three steps and writes the measurements
- `table.py` — prints the table and writes it as LaTeX
- `test_offline_cost.py` — tests of both and of the shipped records: `python3 -m pytest experiments/offline_cost`
