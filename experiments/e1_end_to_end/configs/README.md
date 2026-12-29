# configs/ — indexes of SPECIAL and Random in E1

Each file is the input of `privdex_mkindex`: one SPECIAL index per table that the workload filters, with `rows_per_bin`
256, epsilon 3 and delta 1e-8.

`rows_per_bin` sets the number of bins and not the rows in each ([docs/indexes.md](../../../docs/indexes.md)). The
declared domain of the column is cut into about (rows of the table) / 256 bins of equal width.

- `<workload>_special.json` — on the column that the most queries compare with a constant
- `<workload>_random_s<k>.json` — for seed k, on a column drawn uniformly from all columns of the table that some query
  compares with a constant. The draw is Python's `random.Random(0xF1100 + k)`, which calls `choice` on the sorted
  column names, table by table in alphabetical order. It reads the queries and never the data.

| table | columns to draw from | SPECIAL | Random, seeds 1 to 5 |
|---|---|---|---|
| `lineitem` | 8 | `l_shipdate` | `l_receiptdate`, `l_returnflag`, `l_receiptdate`, `l_receiptdate`, `l_quantity` |
| `orders` | 1 | `o_orderdate` | the same column |
| `customer` | 1 | `c_mktsegment` | the same column |
| `forest` | 10 | `shade_15` | `hydro_v`, `elevation`, `hydro_h`, `shade_9`, `shade_9` |
| `person` (Census) | 4 | `age` | `race`, `age`, `hispanic`, `race`, `hispanic` |

PrivDex has no file here: the advisor selects its indexes in every run, and `run.py` writes them to `designs/`.
