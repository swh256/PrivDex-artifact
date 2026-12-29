# results/ — measured records

- [paper/README.md](paper/README.md) — the records behind the paper's figures and Table 3: file, figure, rows, how each
  was measured

Most files have the columns that `experiments/run.py` writes to `results.csv`;
[../experiments/README.md](../experiments/README.md) explains them. Every `plot.py` reads `paper/` by default and
takes other files with `--results`, so your own run, or a part of one, is drawn by the same code:

```bash
python3 experiments/e1_end_to_end/plot.py                                 # the paper's records
python3 experiments/e1_end_to_end/plot.py --results out/full/results.csv  # your run
```

Times depend on the machine. The columns `plan_hash`, `rows_read` and `answer_ok` do not: for the same system
revision, data, seeds and cost constants they are the same everywhere, so they show whether a new run did the same
work as a shipped one.
