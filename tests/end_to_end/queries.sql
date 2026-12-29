-- Each query runs as written both in SQLite (plaintext reference) and in the
-- PrivDex service. `-- name:` starts a query; the expected answer is SQLite's.

-- name: count_all
SELECT COUNT(*) FROM sales;

-- name: range_sum
SELECT SUM(s_amount) FROM sales WHERE s_day >= 100 AND s_day < 130;

-- name: table_alias
SELECT SUM(s.s_amount) FROM sales s WHERE s.s_day >= 100 AND s.s_day < 130;

-- name: two_column_range
SELECT SUM(s_amount) FROM sales
WHERE s_day >= 100 AND s_day < 160 AND s_quantity >= 3 AND s_quantity <= 5;

-- name: disjunction
SELECT COUNT(*) FROM sales WHERE s_quantity = 2 OR s_quantity = 7;

-- name: projection
SELECT c_id, c_region FROM customer WHERE c_tier = 2 ORDER BY c_id;

-- name: group_by_single_table
SELECT s_quantity, SUM(s_amount) FROM sales
WHERE s_day < 50 GROUP BY s_quantity ORDER BY s_quantity;

-- name: join_sum
SELECT SUM(s_amount) FROM sales, customer
WHERE s_customer = c_id AND c_region = 'EAST' AND s_day >= 100 AND s_day < 160;

-- name: join_group_by
SELECT c_region, SUM(s_amount), COUNT(*) FROM sales, customer
WHERE s_customer = c_id AND s_day >= 200 AND s_day < 260
GROUP BY c_region ORDER BY c_region;

-- name: three_table_join
SELECT i_kind, SUM(s_amount) FROM sales, customer, item
WHERE s_customer = c_id AND s_item = i_id AND c_tier = 1 AND s_day < 80
GROUP BY i_kind ORDER BY i_kind;

-- name: top_k
SELECT s_customer, SUM(s_amount) AS total FROM sales
WHERE s_day >= 300 GROUP BY s_customer ORDER BY total DESC, s_customer LIMIT 5;

-- name: exists_subquery
SELECT c_region, COUNT(*) FROM customer
WHERE EXISTS (SELECT * FROM sales WHERE s_customer = c_id AND s_day < 20)
GROUP BY c_region ORDER BY c_region;

-- name: smallest_without_match
SELECT MIN(c_id) FROM customer
WHERE c_id NOT IN (SELECT s_customer FROM sales WHERE s_day < 5 OR s_customer < 9);

-- name: largest_of_outer_join
SELECT MAX(s_id) FROM sales LEFT JOIN customer ON s_id = c_id;

-- name: distinct_count_above_a_scalar_subquery
SELECT COUNT(DISTINCT s_customer) FROM sales, customer
WHERE s_customer = c_id AND s_customer > (SELECT SUM(c_id) FROM customer WHERE c_id < 5);

-- name: distinct_count_of_no_rows
SELECT COUNT(DISTINCT s_customer) FROM sales, customer
WHERE s_customer = c_id AND s_day > 5 AND s_day < 3;

-- name: join_with_table_aliases
SELECT c.c_region, COUNT(*) FROM sales s, customer c
WHERE s.s_customer = c.c_id GROUP BY c.c_region ORDER BY c.c_region DESC;

-- name: group_by_a_name_of_two_tables
SELECT b.c_region, COUNT(*) FROM customer a, customer b
WHERE a.c_tier = b.c_id AND a.c_region <> 'EAST' GROUP BY b.c_region ORDER BY b.c_region;

-- name: average
-- The average of these rows is an integer; PrivDex would round another one down.
SELECT AVG(s_amount) FROM sales WHERE s_day >= 310 AND s_day < 380;

-- name: correlated_average
-- The form of TPC-H Q17, on the two small tables. The sum is not a multiple of 5, so the
-- division has to round down.
SELECT SUM(c_id) / 5 FROM customer, item
WHERE c_tier = i_id AND i_kind = 'BOOK' AND i_id < 3
  AND c_id < (SELECT 0.75 * AVG(c_id) FROM customer WHERE c_tier = i_id);

-- name: count_distinct_after_filter
SELECT s_quantity, COUNT(DISTINCT s_customer) FROM sales
WHERE s_day < 100 GROUP BY s_quantity ORDER BY s_quantity;

-- name: arithmetic_on_no_rows
-- An index scan of this range reads no row.
SELECT s_quantity, SUM(s_amount * s_item), SUM(s_amount / 3), AVG(s_amount) FROM sales
WHERE s_day > 383 GROUP BY s_quantity ORDER BY s_quantity;
