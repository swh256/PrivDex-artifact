# configs/ — designs and advisor parameters of the ablation

- `rule_special_index.json` — SPECIAL's rule with the SPECIAL index, `rows_per_bin` 256 (explained for
  [E1](../../e1_end_to_end/configs/README.md))
- `rule_idx1.json` — the same columns with IDX1; the bin widths give the same bins
- `advisor_special_index.json` — the parameters of [tools/advisor/advisor_params.json](../../../tools/advisor/README.md)
  with one addition: `candidate.families` allows only the SPECIAL index (code name `flat`)
