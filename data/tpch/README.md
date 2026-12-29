# data/tpch/ — TPC-H

- `generate.py` — generates the eight tables with DuckDB's `tpch` extension into `sf<SF>/`
- `schema.json` — declared schema for scale factor 1 (types, domains, vocabularies)

```bash
python3 data/tpch/generate.py [--sf 1] [--data-dir data] [--threads 8]
```

## Stored form

The engine stores integers and dictionary-coded strings:

- money is in cents, discount and tax in percent points, `l_quantity` a count;
- dates are `YYYYMMDD` integers (the SQL still writes `date '1995-03-15'`);
- expressions over several columns of one row are precomputed by the data owner as extra columns:

| table | column | definition (integers, rounded down) |
|---|---|---|
| lineitem | `l_disc_price` | `l_extendedprice * (100 - l_discount) / 100` |
| lineitem | `l_charge` | `l_disc_price * (100 + l_tax) / 100` (not used by the workload) |
| lineitem | `l_eprice_disc` | `l_extendedprice * l_discount / 100` |
| lineitem | `l_late` | 1 if `l_commitdate < l_receiptdate`, else 0 |
| lineitem | `l_q12ok` | 1 if `l_shipdate < l_commitdate` and `l_commitdate < l_receiptdate`, else 0 |
| orders | `o_prio_high` | 1 if `o_orderpriority` is `1-URGENT` or `2-HIGH`, else 0 |
| orders | `o_prio_low` | `1 - o_prio_high` |

Rounding to whole cents in each row makes the sums of Q3, Q6 and Q10 slightly smaller than with the
specification's decimals.

## Declared domains

Bounds and vocabularies follow from the TPC-H specification and are supersets of what the generator
emits; for example `l_shipmode` declares `AIR REG`, which appears in a TPC-H query but never in the data.
Other scale factors change only the domains of the customer, order, part and supplier keys, whose upper
ends are multiplied by the scale factor. `generate.py` checks every value against its domain and every row
count against the specification (`lineitem` only at scale factors 0.01, 0.1 and 1, where the count is known).

## Data of the paper

The paper's tables came from the official dbgen 3.0.1. DuckDB's generator returns the same rows in the same order. At
scale factor 1 every column is identical except the random text of addresses and comments (`*_address`, `*_comment`),
which no query of the workloads reads. As the notices in
[THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md#data) say, the results are not TPC-H results.
