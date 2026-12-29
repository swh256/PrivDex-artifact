-- TPC-H Q3, Q4, Q6, Q10 and Q12 with the validation parameters of the specification, rewritten
-- for the stored form of the tables (see README.md and ../data/tpch/README.md):
--   R1  date and decimal constants are folded
--   R2  expressions over several columns of a row are precomputed columns
--   R3  IN and BETWEEN are written as comparisons
--   R4  Q10 does not return c_address, c_phone and c_comment

-- name: Q3
-- R2: l_disc_price = l_extendedprice * (1 - l_discount)
select l_orderkey, sum(l_disc_price) as revenue, o_orderdate, o_shippriority
from customer, orders, lineitem
where c_mktsegment = 'BUILDING'
  and c_custkey = o_custkey
  and l_orderkey = o_orderkey
  and o_orderdate < date '1995-03-15'
  and l_shipdate > date '1995-03-15'
group by l_orderkey, o_orderdate, o_shippriority
order by revenue desc, o_orderdate
limit 10;

-- name: Q4
-- R1, R2: l_late = 1 if l_commitdate < l_receiptdate
select o_orderpriority, count(*) as order_count
from orders
where o_orderdate >= date '1993-07-01'
  and o_orderdate < date '1993-10-01'
  and exists ( select * from lineitem where l_orderkey = o_orderkey and l_late = 1 )
group by o_orderpriority
order by o_orderpriority;

-- name: Q6
-- R1 (discounts in percent points: 0.06 -+ 0.01 is 5 to 7), R3,
-- R2: l_eprice_disc = l_extendedprice * l_discount
select sum(l_eprice_disc) as revenue
from lineitem
where l_shipdate >= date '1994-01-01'
  and l_shipdate < date '1995-01-01'
  and l_discount >= 5
  and l_discount <= 7
  and l_quantity < 24;

-- name: Q10
-- R1, R2, R4, and limit 20 as in the specification
select c_custkey, c_name, sum(l_disc_price) as revenue, c_acctbal, n_name
from customer, orders, lineitem, nation
where c_custkey = o_custkey
  and l_orderkey = o_orderkey
  and o_orderdate >= date '1993-10-01'
  and o_orderdate < date '1994-01-01'
  and l_returnflag = 'R'
  and c_nationkey = n_nationkey
group by c_custkey, c_name, c_acctbal, n_name
order by revenue desc
limit 20;

-- name: Q12
-- R1, R3, R2: o_prio_high and o_prio_low are the two CASE expressions,
--             l_q12ok = 1 if l_shipdate < l_commitdate < l_receiptdate
select l_shipmode, sum(o_prio_high) as high_line_count, sum(o_prio_low) as low_line_count
from orders, lineitem
where o_orderkey = l_orderkey
  and (l_shipmode = 'MAIL' or l_shipmode = 'SHIP')
  and l_q12ok = 1
  and l_receiptdate >= date '1994-01-01'
  and l_receiptdate < date '1995-01-01'
group by l_shipmode
order by l_shipmode;
