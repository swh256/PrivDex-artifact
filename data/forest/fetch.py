#!/usr/bin/env python3
"""Build the Forest table from the UCI Covertype archive.

The table holds the ten quantitative columns of Covertype, in the archive's row order. The engine
stores non-negative integers, so each value is stored minus the lower end of its declared domain.

Usage: python3 data/forest/fetch.py [--data-dir data] [--download-dir data/downloads]
Writes <data-dir>/forest/raw/forest.tbl; needs only the Python standard library.
"""

from __future__ import annotations

import argparse
import gzip
import sys
import zipfile
from collections.abc import Iterator
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fetching import DATA_DIR, download, place_schema, write_table  # noqa: E402

URL = "https://archive.ics.uci.edu/static/public/31/covertype.zip"
ARCHIVE_SHA256 = "89a975c2457cd48e824238ae43c5a3cb762e42c4b4078d9b44a4514055105f6d"
TABLE_SHA256 = "fef98734af5902c1ace3da4a5851c1a4f8245b7583b2fedc52262e54541a8fcb"

# Column -> lower end of its declared domain (README.md), in the archive's column order.
DOMAIN_LOW = {
    "elevation": 1010,
    "aspect": 0,
    "slope": 0,
    "hydro_h": 0,
    "hydro_v": -3391,
    "roads": 0,
    "shade_9": 0,
    "shade_12": 0,
    "shade_15": 0,
    "fire": 0,
}


def encoded_lines(archive: Path) -> Iterator[str]:
    """Yield one table line per Covertype record."""
    lows = tuple(DOMAIN_LOW.values())
    with zipfile.ZipFile(archive) as zf, zf.open("covtype.data.gz") as packed:
        with gzip.open(packed, "rt", encoding="ascii") as records:
            for record in records:
                values = record.split(",", len(lows))[:-1]
                yield "|".join(
                    str(int(v) - low) for v, low in zip(values, lows, strict=True)
                ) + "|\n"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--data-dir", type=Path, default=DATA_DIR)
    parser.add_argument("--download-dir", type=Path, default=DATA_DIR / "downloads")
    args = parser.parse_args()

    archive = download(URL, args.download_dir / "covertype.zip", ARCHIVE_SHA256)
    out = args.data_dir / "forest"
    write_table(
        out / "raw" / "forest.tbl",
        "|".join(DOMAIN_LOW) + "|",
        encoded_lines(archive),
        TABLE_SHA256,
    )
    place_schema(Path(__file__).with_name("schema.json"), out / "schema.json")


if __name__ == "__main__":
    main()
