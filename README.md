# PrivDex

Artifact of the paper "PrivDex: Workload-Aware Private Indexing System for Secure Outsourced Databases": the system,
scripts for the three datasets, one folder per experiment, the records behind the paper's figures and Table 3, and the
paper's appendix.

> **Appendix of the paper: [appendix.pdf](appendix.pdf)** (10 pages)
>
> - A: formal analysis, the proofs of the overhead bounds in Table 1
> - B: sensitivity of private selection, the proof of Theorem 1
> - C: evaluation workloads, with the rewritten queries (their files are in [workloads/](workloads/README.md))
>
> It continues the numbering of the paper: sections, theorems, figures, tables and references have the paper's numbers.

PrivDex answers SQL queries on secret-shared tables with two servers. The data owner builds indexes with
differentially private bounds, so that the servers scan a part of a table instead of all of it, and a private
advisor chooses the indexes for a workload. ORQ (no index) and SPECIAL (its index, on the column of each table that most
queries filter) are implemented in the same engine, so that the comparison isolates the effect of the indexes.

## Requirements

- Linux on x86-64. Tested on Ubuntu 24.04 with GCC 13.3, CMake 3.28, Open MPI 4.1.6, Boost 1.83 and OpenSSL 3.0.
  `scripts/setup.sh` names the packages if one is missing.
- Python 3.10 for the harness; 3.12 or later for the pinned packages of the figures, the TPC-H generator and the
  tests.
- For the first run below: 3 CPUs, 5 GiB of memory, 2 GB of disk. For TPC-H at scale factor 1: 66 GiB of memory and
  up to 25 GB of disk for the small runs, 108 GB for the largest plan check (Figure 7). For the full measurements:
  128 cores and 256 GB of memory.

## Redraw the paper's figures

This draws Figures 2 to 10 from the shipped records and prints Table 3 and the numbers behind the figures. After the
installation of the Python packages it takes 10 to 15 seconds. It needs neither the build nor the data.

```bash
python3 -m venv .venv && . .venv/bin/activate && pip install -r requirements.txt
scripts/redraw_all.sh                   # out/figures/*.pdf and *.png
```

In a new shell, activate the packages with `. .venv/bin/activate`.

## Build

```bash
scripts/setup.sh                        # fetches and builds DuckDB, then builds PrivDex in build/
scripts/run_tests.sh                    # the system tests, then the Python tests with the packages above
```

The build takes 4 minutes with 8 CPUs and about one minute with 64, the tests about three minutes. The
[Dockerfile](Dockerfile) has the same steps, which we ran on a clean Ubuntu 24.04 system.

## First run: ORQ and PrivDex on Forest

```bash
python3 data/forest/fetch.py            # 11 MB from the UCI repository
python3 experiments/run.py experiments/e1_end_to_end/spec_forest.json --out out/first --cache-dir out/cache \
    --seeds 1 --arms ORQ,PrivDex --queries sample:10
python3 experiments/e1_end_to_end/plot.py --results out/first/results.csv
```

This takes 7 minutes with 12 CPUs. For 4 of them the advisor selects an index for the workload of 10,000 queries.
Then each system starts its three MPC processes, waits a minute, and answers 10 queries. `run.py` stops with an error
if an answer is wrong. On our server (AMD EPYC 9655P) the last command printed:

```text
workload  arm       time (s)  / PrivDex  queries with an index scan, seed by seed
forest    ORQ           28.2      2.21x  0 of 10
forest    PrivDex       12.7         1x  10 of 10
```

Times depend on the machine, and ten queries are a small sample. The paper's records cover 10,000 queries, 4 systems
and 5 seeds and give 3.36x.

## Use the system by hand

The five TPC-H queries on a small dataset, in less than a minute (use bash):

```bash
python3 data/tpch/generate.py --sf 0.01 && mkdir -p out
DATA="--schema=data/tpch/sf0.01/schema.json --input=data/tpch/sf0.01"
build/privdex_advisor $DATA --workload=workloads/tpch5.sql --output=out/design.json   # chooses the indexes
build/privdex_mksnapshot $DATA --output=out/snap                                      # secret-shares the tables
build/privdex_mkindex --snapshot=out/snap --config=out/design.json                    # builds the indexes
PRIVDEX_SORT_COST_RATIO=2.889 PRIVDEX_COMPACT_COST_RATIO=4.85 mpirun -np 3 --oversubscribe --bind-to none \
    build/privdex --snapshot=out/snap --orq_sort=quicksort --bmt_method=bmt_fixed \
    --disable_multi_thread=true > out/service.log 2>&1 &
until grep listening out/service.log || ! kill -0 $! 2> /dev/null; do sleep 1; done    # "listening on 127.0.0.1:9100"
build/privdex_cli --script workloads/tpch5.sql    # then type your own SQL, every statement ending with ;
```

If the wait ends without a line, `out/service.log` holds the reason. `exit` ends the client and the service; after
Ctrl-D the service keeps running. If the port is in use, give both programs another one with `--port=N`. A second
design needs a new snapshot in a new directory: `privdex_mkindex` adds to the indexes that a snapshot has.
[docs/sql.md](docs/sql.md) describes the supported SQL and how to write your own queries.

## Reproduce the paper

**1. Redraw the figures** from the shipped records, as [above](#redraw-the-papers-figures).

Steps 2 and 3 need the build and the data:

```bash
python3 data/tpch/generate.py           # 1.2 GB, 10 seconds
python3 data/forest/fetch.py            # 11 MB, if the first run has not fetched it
python3 data/census/fetch.py            # downloads 591 MB from the U.S. Census Bureau
```

**2. Check the plans** without MPC. A plan and the rows it reads depend on the data, the design, the seed and the two
cost constants, but not on the machine. Each experiment's README has the command and a `diff`, which must find the same
plan hashes and row counts as in the records.

**3. Measure.** Each README has a small run for one machine and the full protocol.

| figure in the paper | experiment | plans or counts, no MPC | small real run | core-hours, full run |
|---|---|---|---|---|
| 2, end-to-end time | [e1_end_to_end](experiments/e1_end_to_end/README.md) | 19 min, 2.3 GiB | 51 min, 62 GiB | 11,000 |
| 3, ablation | [e2_ablation](experiments/e2_ablation/README.md) | 3 min per seed, 2.3 GiB | 1 h, 64 GiB | 1,000 |
| 4, SPECIAL's index and IDX1 | [e3_special_vs_idx1](experiments/e3_special_vs_idx1/README.md) | 2 min | 1 min, 9 GiB | 10, after Figure 3 |
| 5, index families | [e4_index_families](experiments/e4_index_families/README.md) | 4 min | 56 min, 62 GiB | 280 |
| 6, scan planning | [e5_scan_planning](experiments/e5_scan_planning/README.md) | 4 min, 10 GiB | a count, no MPC | the same 4 min |
| 7, advisor | [e6_advisor](experiments/e6_advisor/README.md) | 17 min | 22 min, 62 GiB | 4,250 |
| 8, selection budget | [e7_selection_budget](experiments/e7_selection_budget/README.md) | 29 min for Census, 1 GiB | advisor only, no MPC | 300 |
| 9, index budget | [e8_index_budget](experiments/e8_index_budget/README.md) | 57 min, 2.3 GiB | 25 min, 48 GiB | 4,100 |
| 10, granularity | [e9_granularity](experiments/e9_granularity/README.md) | 9 min | 8 min, 18 GiB | 90 |
| Table 3, offline cost | [offline_cost](experiments/offline_cost/README.md) | no plans | 17 min, 5 GB of disk, no MPC | 44 |

The experiments E1 to E9 are Figures 2 to 10, in this order; the offline cost has no number of its own.

Core-hours are node hours times 128 cores, about 21,000 in total; those of Figure 8 are an estimate for our server. The
other times are from our server with 4 to 16 CPUs (32 for the plans of Figure 2 and for Table 3). For the small runs of
Figures 2 and 3, add 2 to 5 minutes for the advisor's first run.

The paper's times were measured on a cluster. This harness runs the protocol on one machine or on several, and its plans
equal the recorded ones for all arms and seeds. The README of each experiment describes the paper's run. Figure 1 of the
paper is a drawing; Tables 1 and 2 hold no measurements.

## Repository

- [appendix.pdf](appendix.pdf) — the paper's appendix: proofs and workloads
- [docs/](docs/README.md) — architecture, index kinds and their names, supported SQL
- [src/](src/README.md), [include/](include/README.md) — the system, C++20
- [tools/](tools/README.md) — the data owner's programs (advisor, snapshot, index build), plan inspection, calibration
- [tests/](tests/README.md) — system tests
- [data/](data/README.md) — scripts and declared schemas for TPC-H, Forest and Census
- [workloads/](workloads/README.md) — the SQL of all queries, with the true answers
- [experiments/](experiments/README.md) — the harness and one folder per experiment
- [results/](results/README.md) — the records behind the figures and Table 3
- [scripts/](scripts/README.md) — build, test, redraw
- [external/](external/README.md) — code of other projects
- `CMakeLists.txt`, `Dockerfile`, `requirements.txt` — the build, a container image, the Python packages
- `pyproject.toml`, `.clang-format`, `.clang-tidy`, `.editorconfig` — code style

## Licence

Apache License 2.0 ([LICENSE](LICENSE)). [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists the third-party
code, the designs we re-implemented, and the sources of the data.
