# src/

Implementation of the system. The headers are in [../include/privdex/](../include/README.md) under
the same folder names. An SQL query passes through the folders in this order:

- `apps/` — the two online programs: `privdex` (three MPI ranks) and `privdex_cli` (client).
- `service/` — client socket, the gateway rank, the two server ranks, and the plan format sent
  between them.
- `query/` — runs one SQL query through the steps below and orders the result rows.
- `frontend/` — SQL text to a bound query, using DuckDB's parser.
- `planner/` — bound query to logical plan (`secure_ir`) to physical plan (`lowering`), index probes
  and scan planning (`index_probe_*`), and plan prices (`plan_price`).
- `execution/` — runs a physical plan: secure filters, sorts, joins, aggregates, index reads.
- `mpc/` — the only code that calls the parsec MPC library.

The data owner's side, offline and on plaintext:

- `snapshot/` — snapshot files, schema and design files, and the index builders.
- `dp/` — the one-sided discrete Laplace sampler and its random sources.
- `advisor/` — private index selection: candidates (`candidate_gen`), what-if costs and sensitivity
  bounds (`whatif`), Report Noisy Max (`private_select`), output (`emit_config`).

Shared by both sides:

- `catalog/` — tables, columns and indexes known to a process.

## Variables for tests and diagnostics

[docs/architecture.md](../docs/architecture.md) lists the options of the service. No normal run needs the variables
below. The variables of the advisor are in [tools/advisor/README.md](../tools/advisor/README.md).

| variable | effect |
|---|---|
| `PRIVDEX_DUMP_PLAN` | Any value: `privdex` and `privdex_plan_dump` print the plan of every query to stderr. The harness uses it to check that a run executed the predicted plans. |
| `PRIVDEX_EXECUTION_ROUTE` | `orq` (default) or `base`: the operators of a plan, like the option `--execution-route` of `privdex`. The variable takes precedence over the option. A comment `/*+ privdex:route=orq */` in a query takes precedence over both. All experiments use `orq`. |
| `PRIVDEX_BASEDIR` | Directory at which a relative `--snapshot` starts. |
