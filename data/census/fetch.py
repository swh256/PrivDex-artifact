#!/usr/bin/env python3
"""Build the Census table from the 2022 ACS 1-year person file (PUMS) of the U.S. Census Bureau.

One row per person record, in file order (member psam_pusa.csv, then psam_pusb.csv):
sex (0 male, 1 female), hispanic (0 Hispanic, 1 not Hispanic), race (code of race_codes.csv), age.

Usage: python3 data/census/fetch.py [--data-dir data] [--download-dir data/downloads]
Downloads 591 MB; writes <data-dir>/census/raw/person.tbl; needs only the standard library.
"""

from __future__ import annotations

import argparse
import csv
import functools
import io
import sys
import zipfile
from collections.abc import Iterator
from operator import itemgetter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fetching import DATA_DIR, download, place_schema, write_table  # noqa: E402

URL = "https://www2.census.gov/programs-surveys/acs/data/pums/2022/1-Year/csv_pus.zip"
ARCHIVE_SHA256 = "687a97773d0fdfec6c624ea6bf48466f12059d3ee80283a2ad8604ea7a66231e"
TABLE_SHA256 = "4c3eb1b7daece4469265f426e33d8c4f5196cc664c101858b1a975a2cde16f86"
MEMBERS = ("psam_pusa.csv", "psam_pusb.csv")

# PUMS column -> race group it flags. Native Hawaiian and other Pacific Islander are one group.
RACE_FLAGS = {
    "RACWHT": "White",
    "RACBLK": "Black",
    "RACAIAN": "AIAN",
    "RACASN": "Asian",
    "RACNH": "NHPI",
    "RACPI": "NHPI",
    "RACSOR": "SOR",
}
COLUMNS = ("SEX", "HISP", "AGEP", *RACE_FLAGS)


def read_race_codes(path: Path) -> dict[frozenset[str], int]:
    """Map each combination of race groups to its declared code."""
    with path.open(newline="") as source:
        return {
            frozenset(row["race_groups"].split("+")): int(row["race_code"])
            for row in csv.DictReader(source)
        }


def encoded_lines(archive: Path, race_codes: dict[frozenset[str], int]) -> Iterator[str]:
    """Yield one table line per person record."""

    @functools.cache
    def encode(sex: str, hisp: str, age: str, *flags: str) -> str:
        groups = frozenset(
            g for g, flag in zip(RACE_FLAGS.values(), flags, strict=True) if flag == "1"
        )
        not_hispanic = int(hisp == "01")
        return f"{int(sex) - 1}|{not_hispanic}|{race_codes[groups]}|{int(age)}|\n"

    with zipfile.ZipFile(archive) as zf:
        for member in MEMBERS:
            with zf.open(member) as raw:
                records = csv.reader(io.TextIOWrapper(raw, encoding="ascii", newline=""))
                header = next(records)
                pick = itemgetter(*(header.index(c) for c in COLUMNS))
                for record in records:
                    yield encode(*pick(record))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--data-dir", type=Path, default=DATA_DIR)
    parser.add_argument("--download-dir", type=Path, default=DATA_DIR / "downloads")
    args = parser.parse_args()

    here = Path(__file__).resolve().parent
    archive = download(URL, args.download_dir / "csv_pus.zip", ARCHIVE_SHA256)
    out = args.data_dir / "census"
    write_table(
        out / "raw" / "person.tbl",
        "sex|hispanic|race|age|_end",  # "_end" names the empty field after the last separator
        encoded_lines(archive, read_race_codes(here / "race_codes.csv")),
        TABLE_SHA256,
    )
    place_schema(here / "schema.json", out / "schema.json")


if __name__ == "__main__":
    main()
