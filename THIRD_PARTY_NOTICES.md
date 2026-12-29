# Third-party code, designs and data

PrivDex is licensed under the Apache License 2.0 ([LICENSE](LICENSE)). It uses the following work of
others. Every licence named here was checked at its source.

## Code in this repository

| component | where | licence |
|---|---|---|
| parsec, MPC primitives. Copyright 2025 Anonymous Contributors (as its LICENSE states), <https://github.com/uu60/parsecdb> | [external/parsec/](external/parsec/README.md) | Apache-2.0; notice in `external/parsec/LICENSE`, full text in `LICENSE` |
| CTPL, thread pool. Copyright (C) 2014 by Vitaliy Vitsentiy, <https://github.com/vit-vit/CTPL> | `external/parsec/primitives/include/third_party/ctpl_stl.h`, unmodified | Apache-2.0; notice in the file |
| JSON for Modern C++ 3.12.0. Copyright (c) 2013-2025 Niels Lohmann, <https://github.com/nlohmann/json> | `external/nlohmann/json.hpp`, unmodified | MIT, text below |
| parts inside `json.hpp`: UTF-8 decoder (c) 2008-2009 Björn Hoehrmann; Grisu2 (c) 2009 Florian Loitsch; Hedley (c) 2016-2021 Evan Nemerson; Abseil (c) 2018 The Abseil Authors | marked in the file | as given in the file: MIT, Apache-2.0 for the Abseil part |
| Forest queries, derived from AreCELearnedYet. Copyright (c) 2021 SFU Database Group, <https://github.com/sfu-db/AreCELearnedYet> | `workloads/forest.sql`, `workloads/forest.expected.json` | MIT, text in `workloads/LICENSE.forest` |

## Code fetched or linked, not in this repository

`scripts/setup.sh` downloads DuckDB from its official repository and links it statically, so programs
you build contain it and the libraries it bundles. Keep these notices if you pass such programs on.

| component | licence |
|---|---|
| DuckDB, commit fc553552af58. Copyright 2018-2026 Stichting DuckDB Foundation, <https://github.com/duckdb/duckdb> | MIT |
| bundled in DuckDB: brotli, fmt, fsst, httplib, hyperloglog, jaro_winkler, miniz, skiplist, utf8proc, vergesort, yyjson | MIT |
| files of DuckDB with a notice of their own: ALP compression, copyright 2023 CWI, Azim Afroozeh, Leonardo Xavier Kuffo Rivero; `merge_sort_tree.hpp`, copyright 2022 salesforce.com, inc.; parts of `hash.cpp` and `checksum.cpp`, copyright 2018-2021 Martin Ankerl | MIT |
| bundled in DuckDB: fast_float, pcg | text of the MIT licence (in the files `third_party/fast_float/LICENSE`, `third_party/pcg/LICENSE`) |
| bundled in DuckDB: concurrentqueue, jemalloc, libpg_query, lz4, re2, snappy, zstd | BSD (two or three clauses; jemalloc and libpg_query carry several notices) |
| bundled in DuckDB: fastpforlib, mbedtls, parquet, tdigest, thrift | Apache-2.0 (mbedtls: Apache-2.0 or GPL-2.0-or-later) |
| bundled in DuckDB: pdqsort (zlib), ska_sort (Boost Software License 1.0) | as named |

The script copies the licence files of DuckDB's source tree to `external/duckdb/licenses/`.

System packages, linked dynamically: Open MPI (BSD, three clauses), OpenSSL 3 (Apache-2.0), Boost
(Boost Software License 1.0) and GNU Readline (GPL-3.0-or-later). Only the interactive client
`privdex_cli` uses Readline; if you distribute that program, the GPL applies to it as a whole.

The optional Python packages of `requirements.txt` are installed from PyPI under their own licences.

## Published designs re-implemented here

The compared systems of the paper are re-implementations inside this engine.

- **ORQ.** The ORQ arm is this engine without any index. Its sort (shuffle, then quicksort), joins and grouped
  aggregation (`src/execution/operators.cpp`) and its shuffle (`src/mpc/backend.cpp`) follow Eli Baum, Sam
  Buxbaum, Nitin Mathai, Muhammad Faisal, Vasiliki Kalavri, Mayank Varia and John Liagouris, "Orq: Complex
  Analytics on Private Data with Strong Security Guarantees", Proceedings of the ACM SIGOPS 31st Symposium on
  Operating Systems Principles, pages 802-833, 2025, doi:10.1145/3731569.3764833. We also read the authors'
  released code (<https://github.com/CASP-Systems-BU/orq>, AGPL-3.0); some conventions that our comments name
  come from it. This repository contains no code of it.
- **SPECIAL.** The index kind `special_index` (`src/snapshot/special_index_builder.cpp`) follows the index of
  Chenghong Wang, Lina Qiu, Johes Bater and Yukui Luo, "SPECIAL: Synopsis Assisted Secure Collaborative
  Analytics", Proceedings of the VLDB Endowment 18(4): 1035-1048, 2024, doi:10.14778/3717755.3717764. Its
  joins and its runtime are not part of this repository.
- **OBLIVIATOR.** The sorting network behind `--orq_sort=bitonic` (`src/execution/operators.cpp`), which the
  paper's experiments do not use, takes its merge for arbitrary lengths from Apostolos Mavrogiannakis, Xian
  Wang, Ioannis Demertzis, Dimitrios Papadopoulos and Minos Garofalakis, "OBLIVIATOR: OBLIVIous Parallel
  Joins and other OperATORs in Shared Memory Environments", 34th USENIX Security Symposium, pages 8521-8540,
  2025.

## Data

No dataset is part of this repository; the scripts in [data/](data/README.md) fetch or generate them.

- **Forest.** Jock Blackard, "Covertype", UCI Machine Learning Repository, 1998,
  doi:10.24432/C50K5N, licensed under CC BY 4.0. We keep the first ten columns and shift each to start
  at zero.
- **Census.** U.S. Census Bureau, 2022 American Community Survey 1-year Public Use Microdata Sample. A
  work of the United States Government, not subject to copyright in the United States (17 U.S.C. 105).
  The Census Bureau does not endorse this work. The 4,151 queries in `workloads/census.sql` are the Summary
  File 1 query set of Ryan McKenna, Gerome Miklau, Michael Hay and Ashwin Machanavajjhala, "Optimizing Error
  of High-Dimensional Statistical Queries Under Differential Privacy", Proceedings of the VLDB Endowment
  11(10): 1206-1219, 2018, doi:10.14778/3231751.3231769, as defined in their code
  (<https://github.com/dpcomp-org/hdmm>, AGPL-3.0). We restate the queries as SQL; this repository contains
  no code of HDMM.
- **TPC-H.** This repository contains neither the TPC's data generator nor TPC-H data; the generator of
  DuckDB's `tpch` extension writes the tables, and we add derived columns. The five queries are
  rewritten from the TPC-H specification. TPC-H is a trademark of the Transaction Processing Performance
  Council. Our workload is derived from TPC-H, and our results are not comparable to published TPC-H
  results, as they do not comply with the TPC-H specification.

## MIT licence of JSON for Modern C++

```text
MIT License 

Copyright (c) 2013-2025 Niels Lohmann

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
