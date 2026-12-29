# Index kinds: names, parameters, builders

A design is a JSON file with a list of indexes. `privdex_advisor` writes one, `privdex_mkindex` builds it, and you
can also write it by hand:

```json
{
  "indexes": [
    {"kind": "lex_composite", "table": "lineitem", "ordered_columns": ["l_orderkey", "l_receiptdate"],
     "ordered_bin_widths": [750000, 7642], "epsilon": 2.0, "delta": 1e-8},
    {"kind": "dp_range_tree", "table": "customer", "column": "c_mktsegment", "bin_width": 1,
     "epsilon": 2.0, "delta": 1e-8}
  ]
}
```

| paper | `kind` | parameters besides `table`, `epsilon`, `delta` | builder in `src/snapshot/` | lookup in `src/planner/` |
|---|---|---|---|---|
| IDX1 | `dp_range_tree` | `column`, `bin_width` | `dp_range_tree_builder.cpp` | `index_probe_dp_range_tree.cpp` |
| IDX2 | `hilbert` | `ordered_columns`, `ordered_bin_widths` | `hilbert_builder.cpp` | `index_probe_hilbert.cpp` |
| IDX3 | `lex_composite` | the same; the first column leads the order | `hilbert_builder.cpp` | `index_probe_hilbert.cpp` |
| SPECIAL's index | `special_index` | `column`, and `bin_width` or `rows_per_bin` | `special_index_builder.cpp` | `index_probe_special_index.cpp` |

IDX1 and SPECIAL's index sort a table by one column. IDX2 sorts it by the position of a row on a Hilbert curve through a
grid over several columns. IDX3 sorts it by the bin of the first column, then by that of the second, and so on.

Two more names occur in the code: `idx6` is the paper's IDX3, and `flat` is SPECIAL's index in the advisor's
parameters.

## Budget and grid

- `epsilon` and `delta` are the budget of the whole index. The builder divides them among the counts that one
  replaced row can change: 4 h for IDX1 to IDX3, where h is the height of the tree, and 4 for SPECIAL's index.
- Bins cover the *declared* domain of a column, so the grid does not depend on the data. A value outside its
  declared domain is an error.
- A string column can be indexed only if the schema declares its vocabulary.
- The bins of a column have equal width. How many rows fall into a bin depends on the data.
- The advisor derives the number of bins from the row count. IDX1 gets one bin for every 256 rows of the table
  (`rows_per_bin`), but not more bins than the domain has values. IDX2 and IDX3 divide the domain of every attribute
  into 2^p bins, with the same p for all. Here p is the largest number for which the grid has at most one cell for every
  256 rows. It never exceeds `hilbert_bits`, which is 10 for IDX2 and 6 for IDX3 in
  [advisor_params.json](../tools/advisor/README.md).

## Candidates of the advisor

The advisor selects at most one index per table from these candidates:

- IDX1 on a filter attribute or on a join key;
- IDX2 on two or more filter attributes;
- IDX3 on a join key followed by filter attributes, or on filter attributes led by one with at most 64 values;
- SPECIAL's index on a filter attribute or a join key, only if `candidate.families` lists `flat`, as in
  [E2](../experiments/e2_ablation/README.md).

Tables with fewer than 1,024 rows (`n_min`) get no index.
