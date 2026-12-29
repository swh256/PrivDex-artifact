# tests — of the experiment harness

```bash
python3 -m pytest experiments/tests
```

- `test_spec.py` — specs, query files, query selection, shards, seeds and other lists of numbers
- `test_service.py` — CPU and port planning, process clean-up, plan hashes
- `test_results.py` — writing and reading `results.csv`
- `test_plotting.py` — number formats, label placement, reproducible files, output directories, and E2 with a missing
  call; skipped without Matplotlib
- `test_sweep.py` — the numbers of the E9 figure from made-up runs; skipped without Matplotlib
- `test_run.py` — whole runs on stand-ins for the binaries: normal runs, shared plans, interrupts, and each
  way in which a run must fail; with fewer than 6 CPUs they start one service at a time instead of two, and
  with fewer than 3 they are skipped
- `test_end_to_end.py` — one real MPC run on a table of 4,096 random rows with checked answers; skipped when
  `build/` has no binaries (`BUILD_DIR` names another build), Open MPI is missing or there are
  fewer than 3 CPUs
- `conftest.py`, `fakes.py` — the small experiment and the stand-ins that `test_run.py` uses
