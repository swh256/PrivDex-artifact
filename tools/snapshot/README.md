# tools/snapshot/ — offline data preparation

- `mksnapshot_main.cpp` — `privdex_mksnapshot`: raw tables and a schema with declared domains to a secret-shared
  snapshot
- `mkindex_main.cpp` — `privdex_mkindex`: builds the private indexes of an index config inside a snapshot
- `mkfixture_main.cpp` — `privdex_mkfixture`: the tiny snapshot for the system tests

```bash
build/privdex_mksnapshot --schema=data/tpch/sf0.01/schema.json --input=data/tpch/sf0.01 --output=out/snap
build/privdex_mkindex --snapshot=out/snap --config=out/design.json
```

`privdex_mkindex` adds indexes to those that the snapshot already has, and the budgets of all indexes of a table add
up. For another design, first make a new snapshot in a new directory.

`privdex_advisor` writes the index config; [../advisor/README.md](../advisor/README.md) shows the command that makes
the `out/design.json` used here. [docs/indexes.md](../../docs/indexes.md) lists the index kinds with their names in
the paper and their parameters.

Without a seed, shares and noise come from OpenSSL's CSPRNG. `--insecure_seeded_rng=N` (short: `--seed=N`) makes the
output repeatable, for experiments. The experiments seed `privdex_advisor` and `privdex_mkindex`, so designs,
noise and plans are repeatable. The shares of the base tables stay random and affect neither plans nor answers.

## The schema file

`schema.json` has the keys `tables`, `delimiter` (default `|`), `has_header` (default `true`) and `benchmark`, a name
that is only printed. Every table has:

| key | meaning |
|---|---|
| `name`, `path` | Name of the table, and its data file below `--input`. |
| `role` | `fact` or `dimension` (default). The first column of a `dimension` table counts as its primary key if its values are unique. |
| `columns` | Columns in the order of the file. Each has a `name` and a `type`: `int32`, `int64` or `string`. |
| `domain_min`, `domain_max` of a column | The declared domain of a number. Every number column needs one. |
| `vocabulary` of a column | The declared values of a string column. Only such a string column can be indexed. |
| `is_primary_key` of a column | `true` if its values are unique. The planner relies on it. |
