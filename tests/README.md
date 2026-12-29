# tests/ — system tests

Each C++ file is one test program; `../CMakeLists.txt` registers it with ctest. `../scripts/run_tests.sh`
runs them all and then the Python tests, which are next to the code they test:
[../experiments/tests/](../experiments/tests/README.md), `../experiments/e5_scan_planning/test_count.py`,
`../experiments/e7_selection_budget/test_selections.py`, `../experiments/offline_cost/test_offline_cost.py` and
`../workloads/test_workloads.py`. A subset:
`ctest --test-dir build -L local` (no MPI) or `-R <name>`. MPI tests start three ranks: two servers and
one client.

- [advisor/](advisor/README.md) — index advisor: candidates, what-if prices, sensitivity bounds,
  private selection: `advisor_test`, `bucket_gate_test`
- [end_to_end/](end_to_end/README.md) — SQL through the service against SQLite, without an index and
  with IDX1, IDX2, IDX3 and SPECIAL's index (Python, MPI): `end_to_end`
- [dp/](dp/README.md) — Laplace sampler and its random sources: `dp_laplace_test`,
  `dp_rng_mode_test`
- [execution/](execution/README.md) — secure operators (MPI): `operator_test`,
  `sec_index_gather_test`, `sec_concat_bool_test`, `sec_opac_test`, `sec_orq_ops_test`,
  `sec_orq_quicksort_test`, `sec_orq_quicksort_dummy_corr_test`
- [frontend/](frontend/README.md) — SQL binding: `bind_test`
- [mpc/](mpc/README.md) — parsec backend (MPI): `smoketest`, `mux_test`
- [planner/](planner/README.md) — secure IR, lowering, index probes: `ir_test`, `lowering_test`,
  `index_probe_test`, `index_probe_hilbert_test`
- [service/](service/README.md) — SQL through the gateway (MPI): `sql_path_test`
- [snapshot/](snapshot/README.md) — schema, manifest and index builders: `manifest_test`,
  `manifest_index_test`, `index_advisor_config_test`, `dp_range_tree_builder_test`,
  `hilbert_builder_test`, `special_index_builder_test`

The names after each colon are the ctest names. `plan_dump_tool_test` and `probe_dump_tool_test`
are the tests of [../tools/planner/](../tools/planner/README.md).
