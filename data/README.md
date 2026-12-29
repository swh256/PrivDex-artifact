# data/ — the three datasets

No table is shipped. Each script below downloads or generates one dataset from its official source and
writes it in the form the snapshot tool loads: `raw/<table>.tbl` ('|'-separated, header line) and a
`schema.json` with column types and declared public domains.

```bash
python3 data/tpch/generate.py     # TPC-H, scale factor 1: 1.2 GB, about 10 s with 8 threads
python3 data/forest/fetch.py      # Forest: 11 MB download, 25 MB table, seconds
python3 data/census/fetch.py      # Census: 591 MB download, 34 MB table, about 30 s after the download
```

| dataset | directory after the script | tables | rows |
|---|---|---|---|
| TPC-H, scale factor 1 | `data/tpch/sf1/` | 8 | 8,661,245 |
| Forest | `data/forest/` | 1 | 581,012 |
| Census | `data/census/` | 1 | 3,373,378 |

`--data-dir DIR` writes the same layout under another directory; pass the same directory to
`experiments/run.py --data-dir` and `workloads/make_expected.py --data-dir`. The Forest and Census
fetchers need only the Python standard library and keep a table only if its SHA-256 equals that of the
table measured in the paper. The TPC-H generator needs the `duckdb` Python package (tested: 1.5.4), which
downloads its `tpch` extension on first use.

Every domain in a `schema.json` is declared, not read from the data: index grids and noise scales are
functions of these domains, so they must be public. A value outside its declared domain is an error.
[tools/snapshot/](../tools/snapshot/README.md) describes the format of the file.

- [tpch/README.md](tpch/README.md) — TPC-H generator, stored form, declared schema
- [forest/README.md](forest/README.md) — Forest fetcher and domains
- [census/README.md](census/README.md) — Census fetcher, encoding and race codes
- `fetching.py` — checked download and table export shared by the two fetchers
- `.gitignore` — keeps downloads and generated tables out of the repository
