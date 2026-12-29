# experiments/ — the harness and one folder per experiment

One program runs all timed queries: `run.py` reads a spec (JSON), builds the index snapshots, starts the
three-party MPC service for each compared system, times the queries and writes `results.csv`. The experiment
folders hold the specs, the index configurations and a `plot.py` for each figure, which draws it from the paper's
records or from your own results. E5, E7 and the offline cost need no MPC and have scripts of their own.

- `run.py` — command line of the harness
- [privdex_exp/README.md](privdex_exp/README.md) — the harness as a Python package
- [tests/README.md](tests/README.md) — its tests

| experiment | figure | shows |
|---|---|---|
| [e1_end_to_end](e1_end_to_end/README.md) | 2 | online time of three workloads under ORQ, Random, SPECIAL and PrivDex |
| [e2_ablation](e2_ablation/README.md) | 3 | index families and private advisor, one changed at a time |
| [e3_special_vs_idx1](e3_special_vs_idx1/README.md) | 4 | SPECIAL's index and IDX1 on the same columns and bins |
| [e4_index_families](e4_index_families/README.md) | 5 | IDX1, IDX2 and IDX3 on three query patterns |
| [e5_scan_planning](e5_scan_planning/README.md) | 6 | rows read by three scan planners |
| [e6_advisor](e6_advisor/README.md) | 7 | the advisor's design against 38 others, measured and predicted |
| [e7_selection_budget](e7_selection_budget/README.md) | 8 | the advisor's design for nine selection budgets |
| [e8_index_budget](e8_index_budget/README.md) | 9 | online time of the three workloads for five index budgets |
| [e9_granularity](e9_granularity/README.md) | 10 | time and over-read for five grids |
| [offline_cost](offline_cost/README.md) | Table 3 | one-time cost of the advisor and the index build: time, memory, size |

The READMEs use these terms:

- *Design*: a set of indexes, at most one for each table.
- *Arm*: one of the compared systems or designs.
- *Snapshot*: the secret-shared dataset with the indexes of a design. The *base snapshot* has no index.
- *IDX1*, *IDX2*, *IDX3*: the paper's index families ([docs/indexes.md](../docs/indexes.md)).

The harness needs Python 3.10 or later without extra packages, Open MPI (`mpirun`), `taskset`, and the
binaries of the system in `build/`. The scripts in [data/](../data/README.md) make the datasets; run them first.

## Usage

All commands in the experiment folders are for bash and start in the root of the repository. They share the cache
`out/cache`, so the base snapshot of a dataset (2.7 GB for TPC-H) and a design of the advisor are made only once. Every
`--out` directory must be new.

```bash
# Which plans would run? No MPC, a few minutes (the advisor takes most of it).
python3 experiments/run.py SPEC.json --out out/plans --plan-only

# One seed of two systems on a sample of the queries.
python3 experiments/run.py SPEC.json --out out/small --seeds 1 --arms ORQ,PrivDex --queries sample:50

# The full spec, four services at a time with 8 CPUs each.
python3 experiments/run.py SPEC.json --out out/full --jobs 4 --cpus-per-service 8

# Only build the index snapshots, for the inspection tools: out/inspect/snapshots/<arm>_s<seed>.
python3 experiments/run.py SPEC.json --out out/inspect --plan-only --keep-snapshots
```

`plot.py` draws the paper's records into `out/figures/`. With `--results FILE ...` it draws your runs into
`out/my_figures/`. `--out DIR` names another directory. A run may cover only a part of the paper's queries, arms or
seeds; the script then says on stderr how much it covers. Arms whose sums of times are compared need the same queries
and seeds.

| option | meaning |
|---|---|
| `--out DIR` | output directory; must be new or empty |
| `--build-dir DIR`, `--data-dir DIR` | binaries (default `build/`) and datasets (default `data/`) |
| `--cache-dir DIR` | where base snapshots and advisor designs are kept (default `OUT/cache`); give the same directory to several runs to build them once |
| `--seeds LIST`, `--arms A,B` | subset of the spec's seeds, for example `1,2` or `1-5`, and of its arms |
| `--queries LIST` | names, positions, ranges and `sample:N`, for example `Q6,Q12`, `1-500`, `sample:100`; `sample:N` always draws the same N queries |
| `--shard i/n` | every n-th of the selected queries, starting with the i-th (`1/16` ... `16/16`), to spread a workload over machines |
| `--jobs N`, `--cpus-per-service C`, `--cpu-list 64-79` | N services at the same time, C CPUs for each, all from the given CPUs; with `--plan-only`, N index snapshots at the same time |
| `--port-base P` | service i listens on 127.0.0.1:P+i (default 9200); choose ports below the system's ephemeral range |
| `--plan-only` | predict plans and rows read, time nothing |
| `--threads T` | threads of the advisor (default: all CPUs of the run); its result does not depend on them |
| `--query-timeout S` | give up when a query takes longer (default 7200) |
| `--keep-snapshots` | keep the index snapshots in `OUT/snapshots` |

## Spec

Paths are relative to the spec file. A complete example, the protocol of the TPC-H workload in E1:

```json
{
  "workload": "tpch",
  "dataset": "tpch/sf1",
  "queries": "../../workloads/tpch5.sql",
  "expected": "../../workloads/tpch5.expected.json",
  "seeds": [1, 2, 3, 4, 5],
  "arms": [
    {"name": "ORQ", "index": null},
    {"name": "Random", "index": "configs/tpch_random_s{seed}.json"},
    {"name": "SPECIAL", "index": "configs/tpch_special.json"},
    {"name": "PrivDex", "index": {"advisor": "../../tools/advisor/advisor_params.json"}}
  ],
  "runs": 2,
  "warmup": 0,
  "settle_seconds": 60,
  "aggregate": "mean",
  "isolate": true,
  "share_identical_plans": false,
  "service_flags": ["--bmt_method=bmt_fixed", "--orq_sort=quicksort", "--disable_multi_thread=true"],
  "cost_env": {"sort": 2.889, "compact": 4.85}
}
```

| key | meaning | default |
|---|---|---|
| `workload` | name in the results | required |
| `dataset` | directory below `--data-dir` with `schema.json` and the tables it names | required |
| `queries` | SQL file; statements end with `;`, and a line `-- name: Q6` names the next one (otherwise `q<position>`) | required |
| `select` | the queries of the file to run, as for `--queries`; `--queries` replaces it | all |
| `seeds` | labels k = 1, 2, ...; label k is the random seed 0xF1100 + k | required |
| `arms` | compared systems: `name`, and `index` = `null` (no index), a configuration for `privdex_mkindex` (`{seed}` in the path becomes the label), or `{"advisor": parameters}` for the advisor's choice on this workload | required |
| `expected` | true answers: a list in query order, or an object by query name; a number stands for a single value, otherwise a list of rows | no check |
| `runs`, `warmup` | timed and discarded executions of each query, back to back | 1, 1 |
| `settle_seconds` | wait between "service ready" and the first query | 0 |
| `aggregate` | `mean` or `median` over the runs, for the summary at the end; the CSV keeps every run | `mean` |
| `isolate` | `true`: a new service for each query; `false`: one service per arm and seed runs all queries in file order | `false` |
| `share_identical_plans` | `true`: arms whose plan for a query is the same are timed once and all get that result | `false` |
| `service_flags` | flags of the `privdex` binary | as above |
| `cost_env` | cost of a sort per n log2 n and of a compaction per row, relative to one row-wise operation. The advisor parameters must hold the same numbers in `cost_model` (`c_row` 1, `c_q` = `sort`, `c_compact` = `compact`); the harness refuses anything else | as above |
| `description` | free text | |

Within a seed, all arms use the same random seed for the advisor's private selection and for the noise in the
indexes. The harness passes it to the advisor and to `privdex_mkindex`, so designs, noise and plans are repeatable.
The secret shares of an indexed copy of a table come from the seed too. Those of the base tables are random in every
new base snapshot. Shares affect neither plans nor answers.

Variables of the calling shell that would change the experiment (`PRIVDEX_*`, `MALLOC_*`, `GLIBC_TUNABLES`,
`LD_PRELOAD`) do not reach the services; `run.py` names them when it starts. Settings of Open MPI (`OMPI_*`) do, and
`run.json` lists them.

## What is measured

`online_ms` is the time that the gateway reports for one query: planning, the three-party execution and decoding the
result. The gateway is the third MPC process; it talks to the client. Building snapshots and starting services are not
part of the time. All three parties run on one machine and exchange their messages through MPI. As in the paper, the
times are those of the online phase: the generation of multiplication triples is left out
([`--bmt_method=bmt_fixed`](../external/parsec/README.md)), and the random material of the shuffles is included.

For each seed the harness creates the designs and one snapshot per distinct design, asks the planner tool for
the plan of every query, and then runs the services. The order of the arms rotates with the seed. After each
service it compares the plans in the service's log with the predicted ones.

## Output

- `results.csv` — one line per timed run:
  `workload,query,arm,seed,run,online_ms,rows_read,plan_hash,answer_ok,status`.
  `seed` is the label. `rows_read` counts the rows that the index scans of the plan read. It is empty when the plan
  has no index scan. It never counts a table that the plan reads in full; take such a table's size from the data.
  `plan_hash` is a 64-bit hash of the plan; equal hashes mean equal work. `answer_ok` is empty when the spec has no
  expected answers. With `--plan-only`, `run` is 0, `status` is `planned`, and `online_ms` and `answer_ok` are empty.
- `run.json` — spec, seeds, arms, queries, flags, environment settings, machine, SHA-256 of the binaries, the data and
  the query file, and per service its peak memory and the arms that shared its times
- `designs/<arm>_s<seed>.json` — the index configurations used
- `logs/` — output of every tool and service
- `queries.sql` — the selected statements
- `cache/` — base snapshot and advisor designs (unless `--cache-dir` is given)

`results.csv` exists only after a complete run in which every answer was right. The first error (a wrong answer,
an unexpected plan, a service that ends) stops all services, leaves the finished rows in `results.partial.csv` and
gives a non-zero exit code. So do Ctrl-C, SIGTERM and closing the terminal (SIGHUP); start `run.py` with `nohup` to
log out during a run. Only after `kill -9` on `run.py` itself do its services stay alive and must be ended by hand.

## CPUs, memory and time

A service is three processes that keep a CPU busy even while they wait for each other, so it needs at least 3 CPUs of
its own; the harness refuses less, and it refuses to put two services on the same CPUs. `--plan-only` starts no
service, and one CPU per job is enough. With simultaneous multithreading two CPU numbers can be one physical core
(`lscpu -e` shows which); use `--cpu-list` to give the services one CPU of each core, because the harness does not
check this. Memory limits `--jobs` more often than CPUs do:

| dataset | peak memory of one service | advisor with 12 threads |
|---|---|---|
| TPC-H, scale factor 1 | 65 GiB | 1.6 GiB, 1 to 1.5 minutes |
| Census | 24 GiB | 0.3 GiB, 13 seconds |
| Forest | 5 GiB | 0.3 GiB, 3 to 4 minutes |

These are our own runs of seed 1 on a server with an AMD EPYC 9655P processor: the five TPC-H queries, 12 Census
queries and 20 Forest queries, with at most three services at a time and 4 to 6 CPUs for each. The numbers for
services are the largest `peak_memory_gb` in `run.json`. It adds up the peak resident size of the three processes and
is in GiB.
The TPC-H run took one hour for one execution of the five queries under ORQ, SPECIAL and PrivDex. More threads do not
need more memory: on TPC-H the advisor used 1.6 GiB with 12, 32 and 120 threads. By default it takes all CPUs of the
run; limit them with `--threads`. A base snapshot of TPC-H takes 2.7 GB on disk; every index design of a seed takes at
least as much again until its last service has ended.

Inside a batch job, the CPUs come from the job's affinity mask. If `mpirun` tries to use the batch system's own
launcher, disable that, for Slurm with `OMPI_MCA_plm=^slurm OMPI_MCA_ras=^slurm`. Open MPI refuses to run as root
unless `OMPI_ALLOW_RUN_AS_ROOT=1` and `OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1` are set.

## How the paper's runs were made

This section holds for all experiments; their READMEs add what is special. All times come from CPU nodes of NCSA
Delta. A node has two AMD EPYC 7763 processors (128 cores, 8 NUMA nodes) and 256 GB of memory. The three parties of a
service ran on one node. Several services ran side by side on a node, each on its own
cores. The counts of rows and the plans need no MPC and do not depend on the machine.

| figure | experiment | services at a time | a new service for | executions of a query | time of a query | wait before the first query |
|---|---|---|---|---|---|---|
| 2 | E1, TPC-H | 4 with 32 cores | every query | 2, no warm-up | mean | 60 s |
| 2 | E1, Forest and Census | 4 with 32 cores | every sixteenth of the workload | 1, no warm-up | that one | 60 s |
| 3 | E2 | 3 with 40 cores; Q12: 4 with 32 cores | every query | 1, no warm-up | that one | none |
| 4 | E3 (b), M1 | 2 with 40 cores | the query | 1 warm-up, then 3 | median | none |
| 4 | E3 (b), TPC-H | those of E2 | every query | 1, no warm-up | that one | none |
| 5 | E4 (c) | 3 with 40 cores | the query | 1 warm-up, then 1 or 3 | median | none |
| 7 | E6 | 4 with 32 cores | every query | 1, no warm-up | that one | 60 s |
| 9 | E8, TPC-H | 3 with 32 cores | every query | 2, no warm-up | mean | 60 s |
| 9 | E8, Forest and Census | 4 with 32 cores | every sixteenth (Forest) or quarter (Census) of the workload | 1, no warm-up | that one | 60 s |
| 10 | E9 | 3 with 40 cores | the query | 1 warm-up, then 3 | median | none |

Every arm and seed has services of its own. The wait starts when the service is ready. The specs hold this protocol. The
figures show means over the seeds 1 to 5. Figure 6 shows medians. Figure 8 shows means over the seeds 1 to 20 and needs
no service. Table 3 shows means over the seeds 1 to 5 and the largest peak memory; its programs ran one at a time on a
node with nothing else on it, the advisor with 32 threads ([offline_cost](offline_cost/README.md)).

[results/paper/](../results/paper/README.md) lists the records and says how plans, counts and answers were checked.
