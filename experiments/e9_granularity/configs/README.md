# configs/ — indexes of E9

Inputs of `privdex_mkindex`, one file per arm. `IDX1_bin256`, `IDX2_bits4` and `IDX3_bits3` are the defaults. Every
index has delta 1e-8 and epsilon 2, written as 2.0000000001: it is what is left of the total budget 3 after the fraction
0.3333333333 for the selection. The files of one index differ only in the widths of the bins of its `lineitem` index,
which are whole numbers:

- `IDX1_bin<n>.json` — `l_shipdate` with `rows_per_bin` n; the width is (size of the declared domain) * n / (rows of the
  table), rounded up. A bin with data usually holds more than n rows, because
  most integers YYYYMMDD in the domain are not dates
- `IDX2_bits<p>.json` — `l_quantity`, `l_discount`, `l_shipdate`; each width is (size of the declared domain) / 2^p,
  rounded up
- `IDX3_bits<p>.json` — `l_orderkey`, `l_receiptdate`, `l_shipmode`, `l_q12ok`, widths as for IDX2, where `l_shipmode`
  has 9 codes: 0 and one for each of its 8 values. Also IDX1 on `o_orderkey` with bins of 1024 keys in every file
