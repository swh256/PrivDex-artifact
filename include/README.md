# include/

- `privdex/` — headers of the system, one folder per folder of [../src/](../src/README.md).
  `privdex/index/hilbert_curve.h` has no source file: it is the Hilbert curve used by both the index
  builder and the planner.

Where to start reading:

- `privdex/catalog/catalog.h` — the index kinds with their paper names, and their public metadata.
- `privdex/planner/index_probe_hilbert.h` — the DP-aware scan planning policies.
- `privdex/advisor/private_select.h` and `privdex/advisor/whatif.h` — private selection and the
  sensitivity bounds.
- `privdex/mpc/backend.h` — the interface to the MPC library.
