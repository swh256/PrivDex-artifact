# Architecture

## Programs and roles

| role in the paper | program | reads |
|---|---|---|
| data owner, offline | `privdex_advisor`, `privdex_mksnapshot`, `privdex_mkindex` | the plaintext tables |
| servers S0 and S1 | ranks 0 and 1 of `mpirun -np 3 privdex` | their own share files and the public metadata |
| client of the MPC protocol | rank 2 of the same call, the *gateway* | the public metadata and the string dictionaries |
| analyst | `privdex_cli` or the harness, over a local socket | the answers |

A *snapshot* is the directory that the owner hands over: `manifest.json` (schema, row counts, declared domains,
released noisy counts), `trees/` (the counts of large indexes), `dict/` (string dictionaries for the gateway), and
`server0/` and `server1/` with one share file per column. Everything outside the two `server` folders and `dict/` is
the *public metadata*.

In `schema.json`, declare a vocabulary for every string column that queries filter, and the primary key of every table.
The codes of the strings, the size of their domain and the keys then come from the schema and not from the data.

The owner's tools work on plaintext and run at the owner.

## An index: from the advisor to the snapshot

A *design* is a set of indexes, at most one per table. It is stored as a small JSON file ([indexes.md](indexes.md)).

1. **Candidates.** `src/advisor/candidate_gen.cpp` derives candidate indexes from the attributes in the workload's
   filters and joins. It reads the queries, the schema and the row counts, never the values.
2. **What-if cost.** `src/advisor/whatif.cpp` predicts the cost of each query under a design. It builds the indexes on
   the plaintext, with the expected value in place of every noise draw (`hypothetical.cpp`). It then runs the planner
   of the online system and adds up the costs of the plan's steps (`src/planner/plan_price.cpp`). The *gain* of a
   candidate is the cost that it saves. The same file bounds how much one replaced row can change a gain.
3. **Private selection.** `src/advisor/private_select.cpp` fills the design in R rounds, one for each table with a
   candidate. A round spends eps_sel / R and adds Laplace noise of scale 2 max(10 Delta_0, Delta_r) / (eps_sel / R) to
   the gains. Delta_0, the paper's public baseline bound, bounds the change of a gain over designs with one or two
   indexes, and Delta_r over the designs that the round scores ([tools/advisor/](../tools/advisor/README.md)).
4. **Shares.** `tools/snapshot/mksnapshot_main.cpp` splits every column into two random shares.
5. **Index build.** `tools/snapshot/mkindex_main.cpp` calls a builder in `src/snapshot/`. It sorts a copy of the
   table by the index key, counts the rows of each bin, adds one-sided noise (`src/dp/laplace.cpp`), and writes new
   shares of the sorted copy and the noisy counts. The base table stays in the snapshot.

## A query: from SQL to MPC operators

Steps 1 to 4 run at the gateway. They read the public metadata and the dictionaries. Step 5 runs on all three ranks.

1. **Parse and bind.** `src/frontend/sql_frontend.cpp` uses DuckDB's parser and resolves tables and columns.
   [sql.md](sql.md) lists what it accepts.
2. **Logical plan.** `src/planner/secure_ir.cpp`.
3. **Physical plan.** `src/planner/lowering.cpp` emits a list of steps. For an indexed table, `index_probe_*.cpp`
   turns the predicates into ranges of rows, the *windows*. A *bucket join* divides the join key's domain into ranges,
   the buckets. It reads each bucket of both tables through their indexes and joins the buckets one by one. For a join,
   the planner prices the plain join and bucket joins with 1, 2, 4, ... 32 buckets, and takes the cheapest plan.
4. **Send.** `src/service/query_protocol.cpp` sends the plan to both servers.
5. **Execute.** `src/execution/query_executor.cpp` runs the steps with the oblivious operators in `operators.cpp`.
   An index scan reads the windows from the sorted copy. A secure filter then checks the original predicate again,
   so extra rows never reach the answer. All MPC goes through `src/mpc/backend.cpp` to the library in
   `external/parsec/`.
6. **Answer.** The result is opened at the gateway only. `src/query/sql_pipeline.cpp` decodes strings, sorts, and
   applies `LIMIT` on the opened rows.

## Who sees what in the protocol

The experiments use `--orq_sort=quicksort`. A sort first shuffles the rows with a secret permutation and then opens
comparison bits. A compaction, which moves the valid rows to the front, shuffles them and opens their target positions.

- **The servers** see the plan with the constants of the query, the row counts, the noisy bounds, and these opened
  values. The shuffle hides from them which row a value belongs to. How many rows pass a filter is not opened to them.
- **The gateway** is the client of the MPC protocol and trusted, like the analyst in the paper. It opens the result,
  supplies the random material of the shuffles and receives the values that they open.

## Options of the service

The first five are arguments of `mpirun -np 3 --oversubscribe --bind-to none build/privdex`, written as `--name=value`;
`build/privdex --help` lists the rest. The others are environment variables. The planner reads them, so they can change
the plans.

| option | meaning | default | experiments |
|---|---|---|---|
| `--snapshot` | the snapshot; a relative path starts at the parent of the folder with the binary | none | set |
| `--port` | port on 127.0.0.1; the service talks to one client at a time | 9100 | from 9200 |
| `--orq_sort` | `quicksort` (shuffle, then quicksort) or `bitonic` (sorting network) | `bitonic` | `quicksort` |
| `--bmt_method` | multiplication triples, `bmt_fixed` or `bmt_jit` ([external/parsec/](../external/parsec/README.md)) | `bmt_jit` | `bmt_fixed` |
| `--disable_multi_thread` | `true`: every server runs single-threaded | `false` | `true` |
| `PRIVDEX_SORT_COST_RATIO`, `PRIVDEX_COMPACT_COST_RATIO` | cost of a sort per n log2 n and of a compaction per row, relative to one row-wise operation | 4.3 and 41 | 2.889 and 4.85 |
| `PRIVDEX_SCAN_PLANNER` | how IDX2 and IDX3 divide a query into scans. `snap` is Algorithm 2 that also tries cuts at block boundaries inside a gap, `endpoint` cuts only at the ends of a gap, `merge_all` makes one scan. | `snap` | `snap` |

## Where to find the paper's parts

| paper | code |
|---|---|
| one-sided discrete Laplace noise | `src/dp/laplace.cpp` |
| bound trees (Algorithm 1), IDX1 to IDX3 | `src/snapshot/dp_range_tree_builder.cpp`, `src/snapshot/hilbert_builder.cpp` |
| DP-aware scan planning (Algorithm 2) | `src/planner/index_probe_hilbert.cpp`, policies under `PRIVDEX_SCAN_PLANNER` above |
| bucket join and the choice between plans | `src/planner/lowering.cpp` |
| cost classes | `src/planner/plan_price.cpp`; constants from [tools/calibration/](../tools/calibration/README.md) |
| candidate generation, what-if cost, sensitivity | `src/advisor/candidate_gen.cpp`, `src/advisor/whatif.cpp` |
| private index selection (Algorithm 3) | `src/advisor/private_select.cpp` |
| ORQ-style sort, compaction, join, aggregation | `src/execution/operators.cpp` |

[../src/README.md](../src/README.md) and [../include/README.md](../include/README.md) describe every folder.
