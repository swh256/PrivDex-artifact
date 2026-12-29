"""The index-budget sweep: its parameter files, its records, and the numbers of the figure."""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path

import pytest

pytest.importorskip("matplotlib")
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from privdex_exp import load_results, plotting  # noqa: E402
from privdex_exp.plotting import RECORDS  # noqa: E402
from privdex_exp.results import Row  # noqa: E402

# Other experiments have a plot.py too, so this one is loaded under a name of its own.
SPEC = importlib.util.spec_from_file_location("e8_plot", HERE / "plot.py")
plot = importlib.util.module_from_spec(SPEC)
sys.modules["e8_plot"] = plot
SPEC.loader.exec_module(plot)

DEFAULTS = HERE.parents[1] / "tools" / "advisor" / "advisor_params.json"


@pytest.mark.parametrize("budget", [b for b in plot.BUDGETS if b != plot.DEFAULT])
def test_only_the_index_budget_changes(budget: float) -> None:
    parameters = json.loads((HERE / "configs" / f"advisor_eps{budget:g}.json").read_text())
    defaults = json.loads(DEFAULTS.read_text())
    privacy = parameters.pop("privacy")
    spent = privacy["epsilon_total"] * privacy["select_fraction"]
    assert spent == pytest.approx(1)
    assert privacy["epsilon_total"] - spent == pytest.approx(budget)
    assert privacy["delta_total"] == defaults.pop("privacy")["delta_total"]
    assert parameters == defaults


@pytest.mark.parametrize(
    ("workload", "queries"), [("tpch", 5), ("forest", 10000), ("census", 4151)]
)
def test_records_are_complete(workload: str, queries: int) -> None:
    rows = load_results([RECORDS / f"e8_{workload}.csv.gz"])
    cells = {(r.query, r.arm, r.seed) for r in rows}
    assert len(cells) == queries * len(plot.BUDGETS) * 5
    assert len(rows) == len(cells) * (2 if workload == "tpch" else 1)


def made_up(times: dict[tuple[float, int], float]) -> list[Row]:
    """One Census query per (budget, seed), with its time in seconds."""
    return [
        Row("census", "q1", f"PrivDex_eps{b:g}", s, 1, 1000 * t, 100, "x", True, "ok")
        for (b, s), t in times.items()
    ]


def test_points_and_figure() -> None:
    points = plot.read_points(made_up({(1, 1): 3, (1, 2): 6, (2, 1): 2, (2, 2): 4}))
    assert list(points) == ["census"] and list(points["census"]) == [1, 2]
    point = points["census"][1]
    assert (point.mean, point.ratio, point.rows_read) == (4.5, 1.5, 1)
    assert (point.ratio_low, point.ratio_high) == (1.5, 1.5)  # both seeds have the same ratio
    assert plot.half_width([3, 6]) == pytest.approx(12.706 * 1.5)
    figure = plot.draw(points)
    assert len(figure.axes) == 1
    plotting.plt.close(figure)


def test_needs_the_default_budget() -> None:
    with pytest.raises(ValueError, match="default budget"):
        plot.read_points(made_up({(1, 1): 3}))
