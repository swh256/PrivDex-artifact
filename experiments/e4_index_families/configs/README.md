# configs/ — the indexes of E4

Inputs of `privdex_mkindex`. All indexes have epsilon 2 and delta 1e-8 and the bin widths that the advisor gives to
these columns. Epsilon reads 2.0000000001 because it is what the advisor leaves of the total budget 3 after the
fraction 0.3333333333 for the selection.

| file | index on `lineitem` | used for |
|---|---|---|
| `range_idx1.json` | IDX1 on `l_shipdate` | M1, Q6 |
| `range_idx2.json` | IDX2 on `l_quantity`, `l_discount`, `l_shipdate` | M1, Q6 |
| `range_idx3.json` | IDX3 on `l_discount`, `l_quantity`, `l_shipdate`, in this order | M1, Q6 |
| `join_idx1.json` | IDX1 on `l_orderkey`, the join key | Q12 |
| `join_idx2.json` | IDX2 on `l_receiptdate`, `l_shipmode`, `l_q12ok`, the filter attributes | Q12 |
| `join_idx3.json` | IDX3 on `l_orderkey`, `l_receiptdate`, `l_shipmode`, `l_q12ok`, in this order | Q12 |

The three `join_*` files also hold IDX1 on `orders (o_orderkey)`, the other side of a bucket join. The plan of
`join_idx2.json` has no bucket join and does not use it.
