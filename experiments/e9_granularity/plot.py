#!/usr/bin/env python3
"""Draw the figure of E9: online time and over-read of three fixed indexes on five grids each."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from privdex_exp import sweep  # noqa: E402

TICKS = {-2: "-2", -1: "-1", 0: "default", 1: "+1", 2: "+2"}
# From coarse to fine: rows per bin for IDX1, bits per attribute for IDX2 and IDX3.
GRIDS = {
    "IDX1": [f"IDX1_bin{rows}" for rows in (1024, 512, 256, 128, 64)],
    "IDX2": [f"IDX2_bits{bits}" for bits in (2, 3, 4, 5, 6)],
    "IDX3": [f"IDX3_bits{bits}" for bits in (1, 2, 3, 4, 5)],
}


def main() -> None:
    arms = {index: dict(zip(TICKS, names, strict=True)) for index, names in GRIDS.items()}
    xlabel = "Grid steps from the advisor default (+ = finer)"
    sweep.main(__doc__, "e9_granularity", arms, 0, TICKS, xlabel)


if __name__ == "__main__":
    main()
