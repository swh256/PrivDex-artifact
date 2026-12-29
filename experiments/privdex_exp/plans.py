"""Lowered plans: the hash that identifies a plan and the rows its index scans read.

privdex_plan_dump runs the service's own planner on a snapshot without MPC. The service prints
every plan it executes when PRIVDEX_DUMP_PLAN is set, so a run can prove that it timed the plans
that were predicted.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

from .service import Processes, RunError

PLAN_MARK = "[planner] lowered plan:"
# Everything after this line explains planner decisions; it is not part of the plan.
REWRITES_MARK = "  auxiliary rewrites:\n"


@dataclass(frozen=True)
class Plan:
    """`digest` is the 64-bit hash of the plan's steps, `rows_read` the rows that its index scans
    read, None without an index scan."""

    digest: str
    rows_read: int | None


def fnv64(text: str) -> str:
    """64-bit FNV-1a hash, as privdex_plan_dump computes it."""
    value = 14695981039346656037
    for byte in text.encode():
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{value:016x}"


def executed_plans(log: str) -> list[str]:
    """Hash of every plan in a service log, in execution order.

    A plan is printed as one unindented title line and indented lines after it.
    """
    digests: list[str] = []
    block: list[str] | None = None
    for line in [*log.split("\n"), ""]:
        if block is not None and (not block or line.startswith("  ")):
            block.append(line)
            continue
        if block:
            digests.append(fnv64(("\n".join(block) + "\n").split(REWRITES_MARK)[0]))
        block = [] if line.startswith(PLAN_MARK) else None
    return digests


def predict_plans(
    processes: Processes, command: list[str], env: dict[str, str], log: Path, names: list[str]
) -> dict[str, Plan]:
    """Run a privdex_plan_dump command. `names` are the names of its statements, in file order."""
    output = log.with_suffix(".jsonl")
    processes.run(command, env, log, output)
    plans = {}
    with output.open() as lines:
        records = (record for record in map(json.loads, lines) if record["type"] == "query")
        for name, record in zip(names, records, strict=True):
            if record["status"] != "ok":
                raise RunError(f"{name} has no plan: {record.get('error')} (see {output})")
            scans = [step["rows"] for step in record["gather_steps"]]
            plans[name] = Plan(record["steps_fnv64"], sum(scans) if scans else None)
    output.unlink()
    return plans
