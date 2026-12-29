#!/usr/bin/env bash
# Draws the paper's nine result figures from the records in results/paper/ into out/figures/ and
# prints the numbers behind them, then the table of the offline cost. Needs Python with matplotlib
# and numpy (requirements.txt), but neither the build nor the data.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

for plot in experiments/e[1-9]_*/plot.py; do
    echo "== $plot"
    python3 "$plot"
done
echo "== experiments/offline_cost/table.py"
python3 experiments/offline_cost/table.py
