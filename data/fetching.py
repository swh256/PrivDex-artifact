"""Helpers shared by the Forest and Census fetchers: checked downloads and checked table files."""

from __future__ import annotations

import hashlib
import shutil
import urllib.request
from collections.abc import Iterable
from pathlib import Path

DATA_DIR = Path(__file__).resolve().parent
CHUNK_BYTES = 1 << 20


def sha256_of(path: Path) -> str:
    """Return the hex SHA-256 of a file."""
    digest = hashlib.sha256()
    with path.open("rb") as source:
        while chunk := source.read(CHUNK_BYTES):
            digest.update(chunk)
    return digest.hexdigest()


def download(url: str, target: Path, sha256: str) -> Path:
    """Return `target`, downloading it from `url` unless it is already there.

    A file that does not match `sha256` is an error either way, so a truncated or changed
    download never reaches the table.
    """
    if not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        part = target.with_name(target.name + ".part")
        print(f"downloading {url}", flush=True)
        with urllib.request.urlopen(url, timeout=60) as response, part.open("wb") as out:
            shutil.copyfileobj(response, out, CHUNK_BYTES)
        part.replace(target)
    found = sha256_of(target)
    if found != sha256:
        raise SystemExit(
            f"{target} ({target.stat().st_size:,} bytes) has sha256 {found}, expected {sha256}: "
            f"delete it to download it again, or check whether {url} has changed"
        )
    return target


def write_table(path: Path, header: str, lines: Iterable[str], sha256: str) -> None:
    """Write a '|'-separated table and keep it only if it has the expected SHA-256."""
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_name(path.name + ".part")
    with part.open("w", encoding="ascii", newline="\n") as out:
        out.write(header + "\n")
        out.writelines(lines)
    found = sha256_of(part)
    if found != sha256:
        raise SystemExit(f"{part} has sha256 {found}, expected {sha256} (the table in the paper)")
    part.replace(path)
    print(f"wrote {path} ({path.stat().st_size:,} bytes, sha256 {found})", flush=True)


def place_schema(source: Path, target: Path) -> None:
    """Copy the shipped schema next to a table that is built outside the source tree."""
    if source.resolve() != target.resolve():
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
