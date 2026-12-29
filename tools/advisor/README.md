# tools/advisor/ — private index selection

- `advisor_main.cpp` — `privdex_advisor`: selects one index per table from the schema, the plaintext data
  and the workload, and writes the index config that `privdex_mkindex` reads
- `advisor_params.json` — default parameters: total epsilon 3, one third of it for the selection, delta
  1e-8, the safety factor 10 on the sensitivity, no index for tables with fewer than 1,024 rows, the cost
  constants of the experiments, and the grid sizes; [Parameter file](#parameter-file) explains the keys

```bash
python3 data/tpch/generate.py --sf 0.01      # small data for the examples below, unless you have it
mkdir -p out                                 # ignored by git
DATA="--schema=data/tpch/sf0.01/schema.json --input=data/tpch/sf0.01 --workload=workloads/tpch5.sql"
build/privdex_advisor $DATA --output=out/design.json
```

`--seed=N` (decimal) makes the selection repeatable, for experiments. `--price-design=out/design.json` prices
a given design instead of selecting one. The code and the JSON files write `idx6` for the paper's IDX3
(`lex_composite`): `physical.idx6` holds its grid, and `candidate.families` takes `idx1`, `idx2`, `idx6` and
`flat` (the SPECIAL index).

## Parameter file

| key | meaning |
|---|---|
| `privacy.epsilon_total`, `privacy.delta_total` | The budget. The indexes get all of delta. |
| `privacy.select_fraction` | The part of epsilon that the selection spends. The indexes get the rest. |
| `selection.sensitivity_margin` | The safety factor on the sensitivity. |
| `selection.clip_bound` | Optional cap on the gains. The default is twice the predicted cost without indexes, which no gain reaches. |
| `selection.gain_sensitivity_override` | Optional, for experiments. A positive value replaces the computed sensitivity. |
| `candidate.n_min` | Tables with fewer rows get no index. |
| `candidate.families` | Optional. The index kinds to choose from. Default: `idx1`, `idx2` and `idx6`. |
| `cost_model.c_row`, `c_pair`, `c_q`, `c_compact` | The unit costs of [tools/calibration/](../calibration/README.md). |
| `physical.idx1.rows_per_bin`, `physical.idx2.hilbert_bits`, `physical.idx6.hilbert_bits` | The grid sizes of [docs/indexes.md](../../docs/indexes.md). |

## Diagnostics

Three modes check conditions of the selection's sensitivity bounds. They read the private data, so
their output is for the owner only. They run no selection and exit with 0 when the check holds and 3 when it does
not; `--output` is required in every mode, but only the third one writes it. Each example takes seconds.

`--route-check` lowers every query under every design that the selection can score with one or two indexes, and
reports plans that contain a pairwise join, which the default execution route (`orq`) must never use:

```bash
build/privdex_advisor $DATA --route-check --output=out/unused
```

`--lowering-fuzz=N` replaces one random value of an indexed column, N times, and checks that no query changes
between having a plan and having none:

```bash
build/privdex_advisor $DATA --lowering-fuzz=5 --seed=1 --output=out/unused
```

`--round-delta-audit=out/design.json` checks the noise of the selection that wrote `out/design.json`. The noise of a
round is scaled to the larger of two bounds on how much one replaced row can change a gain. The first, Delta_dep, is
ten times the bound over all designs with one or two indexes. The second, Delta_r(S), covers the designs that round r
scores, where S is the set of indexes chosen before it. This mode recomputes Delta_r(S) for every round and checks
that it is not larger than Delta_dep. The first command below prints Delta_dep, the second writes one row per round to
`out/rounds.tsv`. With `PRIVDEX_DELTA_EVAL=upper` it computes Delta_r(S) exactly as the selection does:

```bash
FLOOR=$(PRIVDEX_DELTA_ONLY=1 build/privdex_advisor $DATA --output=out/unused 2>&1 \
    | sed -n 's/.*gain_sensitivity_exact=//p')
PRIVDEX_DELTA_EVAL=upper build/privdex_advisor $DATA --round-delta-audit=out/design.json \
    --round-delta-dep=$FLOOR --output=out/rounds.tsv
```

With `--lowering-fuzz=N` instead of `--round-delta-dep`, the neighbour test also checks that Delta_r(S) is the
same on every neighbour.

Four environment variables serve these checks and the tests:

| variable | effect |
|---|---|
| `PRIVDEX_DELTA_ONLY` | Any value: print Delta_dep and stop before the selection. |
| `PRIVDEX_DELTA_EVAL` | Number of rows at which Delta_dep and the audit's Delta_r(S) are evaluated: `endpoint` (default, all rows of the table), `upper` (the largest number that noisy windows can hold) or `frac:F` (the fraction F of the table). The selection always uses `upper` for Delta_r(S). |
| `PRIVDEX_DELTA_SHAPES` | `scored`: Delta_dep also covers pairs of indexes together with an assumed index on a joined table. |
| `PRIVDEX_WHATIF_TRACE` | Any value: print the predicted cost of every query and plan step. |
