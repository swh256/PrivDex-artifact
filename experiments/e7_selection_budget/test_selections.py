"""The selection sweep: its parameter files, and that the shipped records are complete."""

from __future__ import annotations

import csv
import gzip
import itertools
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import selections  # noqa: E402


@pytest.mark.parametrize("eps_sel", selections.BUDGETS)
def test_only_the_selection_budget_changes(eps_sel: float) -> None:
    privacy = selections.parameters("PrivDex", eps_sel, 5.0)["privacy"]
    spent = privacy["epsilon_total"] * privacy["select_fraction"]
    assert spent == pytest.approx(eps_sel)
    assert privacy["epsilon_total"] - spent == pytest.approx(selections.INDEX_BUDGET)


def test_noise_scale_of_the_methods() -> None:
    key = "gain_sensitivity_override"
    assert key not in selections.parameters("PrivDex", 1.0, 5.0)["selection"]
    naive = selections.parameters("Naive", 1.0, 5.0)["selection"]
    assert naive[key] == naive["clip_bound"] == 5.0
    assert selections.parameters(selections.WITHOUT_NOISE, 1.0, 5.0)["selection"][key] < 1e-6


def test_shipped_records_are_complete() -> None:
    path = selections.ROOT / "results" / "paper" / "e7_selection_budget.csv.gz"
    with gzip.open(path, "rt", newline="") as file:
        rows = list(csv.DictReader(file))
    assert tuple(rows[0]) == selections.COLUMNS
    runs = [r for r in rows if r["method"] != selections.WITHOUT_NOISE]
    found = [(r["workload"], r["method"], float(r["eps_sel"]), int(r["seed"])) for r in runs]
    expected = itertools.product(
        selections.WORKLOADS, selections.METHODS, selections.BUDGETS, range(1, 21)
    )
    assert sorted(found) == sorted(expected)
    reference = {r["workload"]: r for r in rows if r["method"] == selections.WITHOUT_NOISE}
    assert set(reference) == set(selections.WORKLOADS) and len(rows) == len(runs) + 3
    assert all(
        int(r["predicted_cost"]) >= int(reference[r["workload"]]["predicted_cost"]) for r in rows
    )
