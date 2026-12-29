# tests/snapshot/

Tests of the owner-side files and index builders. No MPI.

- `manifest_test_main.cpp` — `manifest_test`: snapshot manifest and share files; the servers never
  load a plaintext dictionary.
- `manifest_index_test_main.cpp` — `manifest_index_test`: index descriptors in the manifest, and
  malformed ones that must be rejected.
- `index_advisor_config_test_main.cpp` — `index_advisor_config_test`: the index design file.
- `dp_range_tree_builder_test_main.cpp` — `dp_range_tree_builder_test`: IDX1.
- `hilbert_builder_test_main.cpp` — `hilbert_builder_test`: IDX2 and IDX3.
- `special_index_builder_test_main.cpp` — `special_index_builder_test`: the SPECIAL index.
