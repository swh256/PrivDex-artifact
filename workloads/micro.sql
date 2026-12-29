-- Queries of the micro-benchmarks on TPC-H at scale factor 1. README.md says which experiment
-- uses which query. Discounts are in percent points, prices in cents.

-- One month of l_shipdate. M1 is September 1995, the others are the same month of other years.

-- name: M1
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1995-09-01' and l_shipdate < date '1995-10-01';

-- name: M1_1992
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1992-09-01' and l_shipdate < date '1992-10-01';

-- name: M1_1994
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1994-09-01' and l_shipdate < date '1994-10-01';

-- name: M1_1996
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1996-09-01' and l_shipdate < date '1996-10-01';

-- name: M1_1997
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1997-09-01' and l_shipdate < date '1997-10-01';

-- name: Q6
-- the same query as in tpch5.sql
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1994-01-01' and l_shipdate < date '1995-01-01'
  and l_discount >= 5 and l_discount <= 7 and l_quantity < 24;

-- name: Q12_MAIL
-- Q12 with one ship mode: without the OR the filter is a conjunction, so a filter-only index applies
select l_shipmode, sum(o_prio_high) as high_line_count, sum(o_prio_low) as low_line_count
from orders, lineitem
where o_orderkey = l_orderkey and l_shipmode = 'MAIL' and l_q12ok = 1
  and l_receiptdate >= date '1994-01-01' and l_receiptdate < date '1995-01-01'
group by l_shipmode
order by l_shipmode;

-- Synthetic multi-attribute ranges, from narrow to wide.

-- name: S1
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1994-01-01' and l_shipdate < date '1994-02-01'
  and l_discount = 6 and l_quantity < 5;

-- name: S2
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1993-01-01' and l_shipdate < date '1998-01-01'
  and l_discount = 6 and l_quantity < 50;

-- name: S3
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1993-01-01' and l_shipdate < date '1996-01-01'
  and l_discount >= 2 and l_discount <= 8 and l_quantity < 40;

-- name: S4
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1995-01-01' and l_shipdate < date '1995-02-01'
  and l_receiptdate >= date '1995-01-01' and l_receiptdate < date '1995-03-01';

-- name: S5
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1995-01-01' and l_shipdate < date '1996-01-01'
  and l_receiptdate >= date '1995-01-01' and l_receiptdate < date '1996-01-01';

-- name: S6
select sum(l_eprice_disc) as revenue from lineitem
where l_shipdate >= date '1995-01-01' and l_shipdate < date '1995-02-01'
  and l_receiptdate >= date '1995-02-15' and l_receiptdate < date '1995-04-01';

-- name: S7
select sum(o_totalprice) as total from orders
where o_orderdate >= date '1995-01-01' and o_orderdate < date '1995-02-01'
  and o_totalprice > 30000000;

-- name: S8
select sum(o_totalprice) as total from orders
where o_orderdate >= date '1995-01-01' and o_orderdate < date '1996-01-01'
  and o_totalprice > 20000000;
