# tools/ — the data owner's programs and inspection tools

All programs are built by the top-level CMake into `build/` as `privdex_<name>`. Each source file starts with a
description of its program. `--help` prints the options of the advisor and of the planner and calibration programs; the
programs in snapshot/ print a usage line when an argument is missing or unknown. The usual order is
`privdex_advisor`, `privdex_mksnapshot`, `privdex_mkindex`, then the service `privdex` on the snapshot.

- [snapshot/](snapshot/README.md) — raw tables to secret-shared snapshot, and private index builds
- [advisor/](advisor/README.md) — private index selection
- [planner/](planner/README.md) — plans and scan windows without MPC
- [calibration/](calibration/README.md) — measures the cost model's constants on your machine
