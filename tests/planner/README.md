# tests/planner/

Tests of the query planner. No MPI.

- `ir_test_main.cpp` — `ir_test`: bound query to logical plan, with every WHERE predicate.
- `lowering_test_main.cpp` — `lowering_test`: logical to physical plan, index use, bucket joins, and
  the price comparisons between plans.
- `index_probe_test.cpp` — `index_probe_test`: predicate to index windows for `dp_range_tree` and
  `special_index`.
- `index_probe_hilbert_test_main.cpp` — `index_probe_hilbert_test`: the same for `hilbert` and
  `lex_composite`, under every scan planning policy (`snap`, `endpoint`, `merge_all`, `split_all`).
