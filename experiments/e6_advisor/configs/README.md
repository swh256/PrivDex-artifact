# configs/ — the 38 index designs of E6

Each file is the input of `privdex_mkindex`, with epsilon 2 and delta 1e-8 for every index. The advisor computed all
bin widths. `kind` is `dp_range_tree` for IDX1, `hilbert` for IDX2 and `lex_composite` for IDX3.

- `Advisor.json` — the design that the private advisor selects; `../designs.py select` compares it with new selections
- `R01.json` ... `R20.json` — random designs: for each table one of the advisor's candidate indexes, drawn uniformly.
  `../designs.py draw` writes the same files
- `T01.json` ... `T17.json` — the designs on places 2 to 18 by predicted cost, among all 2,196 designs. Equal costs
  (T03 to T05, T12 to T14, T15 to T17) are numbered in no particular order

The 39th design has no index and therefore no file. `../../../results/paper/e6_predicted_costs.csv.gz` lists the
indexes of all designs in short form.
