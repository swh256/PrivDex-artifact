# tests/mpc/

Tests of the MPC layer. Both need MPI with three ranks.

- `smoketest_main.cpp` — `smoketest`: share, compute and reconstruct with the parsec library alone.
  Look at the MPI installation first if this one fails.
- `mux_test_main.cpp` — `mux_test`: secure selection, share refresh and the operation counters of
  the backend adapter.
