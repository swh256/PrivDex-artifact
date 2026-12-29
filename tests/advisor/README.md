# tests/advisor/

Tests of the owner-side index advisor. No MPI.

- `advisor_test_main.cpp` — `advisor_test`: budget split, grid sizes, candidate generation, output
  files, Report Noisy Max with the noise scale max(floor, per-round bound), what-if pricing against
  the real planner, and neighbour tests (replacing one row never moves a gain by more than the
  computed bound). `PRIVDEX_NEIGHBOR_TRIALS` raises the number of random neighbours in
  `test_delta_bound_neighbors` (default 12). It also checks, on a design of
  three indexes, that the bound of its round covers the change of a gain by one replaced row.
- `bucket_gate_test_main.cpp` — `bucket_gate_test`: the plan for a bucket join is the cheapest of
  the plain join and K = 1, 2, 4, ..., 32 buckets, and the sensitivity bound covers each of them.
  The labels of its checks (F1, F3, ...) are explained at the top of the file.
