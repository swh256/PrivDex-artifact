# external/ — code of other projects

- [parsec/](parsec/README.md) — MPC primitives (Apache-2.0), source, compiled by our CMake.
- `nlohmann/json.hpp` — JSON for Modern C++ 3.12.0 (MIT), unmodified.
- `duckdb/` — not in the repository. `../scripts/setup.sh` installs the headers, static libraries and
  licence texts of DuckDB (MIT) here. PrivDex uses only its SQL parser.

Licences: [../THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
