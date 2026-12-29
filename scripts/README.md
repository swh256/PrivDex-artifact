# scripts/ — build, test, redraw

- `setup.sh` — checks the system packages, fetches and builds DuckDB, and builds PrivDex in `build/`.
  Options: `--jobs N`, `--duckdb-src DIR`.
- `run_tests.sh` — runs the system tests through ctest, then the Python tests of `experiments/` and
  `workloads/` when pytest and duckdb are installed (`../requirements.txt`). Arguments select system tests,
  for example `-L local` for those without MPI. The Python tests alone:
  `python3 -m pytest experiments workloads`.
- `redraw_all.sh` — draws the paper's nine result figures from `../results/paper/` into `out/figures/`,
  and prints the table of the offline cost
