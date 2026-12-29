# tests/execution/

Tests of the secure operators. All need MPI with three ranks.

- `operator_test_main.cpp` — `operator_test`: filters, counts, arithmetic, division, masks, and a
  scan of the fixture snapshot.
- `sec_index_gather_test_main.cpp` — `sec_index_gather_test`: reading index windows.
- `sec_concat_bool_test_main.cpp` — `sec_concat_bool_test`: concatenating per-bucket masks.
- `sec_opac_test_main.cpp` — `sec_opac_test`: compaction by a sorting network, and that the number
  of secure operations does not depend on which rows are valid.
- `sec_orq_ops_test_main.cpp` — `sec_orq_ops_test`: sort, distinct, grouped aggregation, count
  distinct, and the inner, semi, anti and left outer join.
- `sec_orq_quicksort_test_main.cpp` — `sec_orq_quicksort_test` and
  `sec_orq_quicksort_dummy_corr_test`: the shuffle-then-quicksort protocol and the linear
  compaction; runs only with `--orq_sort=quicksort`.
