// privdex_bind_test
//
// SQL binding tests. Runs without MPI. Covers:
//   - successful bind of COUNT(*) queries
//   - successful bind of COUNT(*) with WHERE equality predicate
//   - successful bind of COUNT(*) with WHERE less-than predicate
//   - successful bind of SUM(<col>) queries
//   - successful bind of column projection queries
//   - rejection of unknown tables
//   - rejection of unknown columns in predicates and projections
//   - rejection of type mismatches (string column compared to int literal)
//   - rejection of unsupported SQL (SELECT *, DISTINCT, TABLESAMPLE, ROLLUP, etc.)
//   - rejection of non-SELECT statements
//   - the basic single-table query shapes
//
// Exits 0 on success. On any failed assertion prints the case label
// and returns 1.

#include <cstdlib>
#include <iostream>
#include <string>

#include "privdex/frontend/bound_query.h"
#include "privdex/frontend/sql_frontend.h"

using privdex::AggregateKind;
using privdex::BindErrorKind;
using privdex::BoundPredicateExpr;
using privdex::BoundQuery;
using privdex::BoundScalarExpr;
using privdex::CompareOp;
using privdex::OrderDirection;
using privdex::SqlFrontend;

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label)                                              \
    do                                                                    \
    {                                                                     \
        if (!(cond))                                                      \
        {                                                                 \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__       \
                      << ":" << __LINE__ << ": " #cond "\n";              \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

/// Register the two tables that privdex_mkfixture writes, with the same schema,
/// so the frontend can resolve column references.
void register_fixture_tables()
{
    auto& fe = SqlFrontend::instance();

    fe.register_table("customers", {
        {"c_id",        "int32"},
        {"c_nation_id", "int32"},
        {"c_balance",   "int64"},
    });

    fe.register_table("orders", {
        {"o_id",          "int32"},
        {"o_customer_id", "int32"},
        {"o_amount",      "int64"},
        {"o_status",      "string"},
        {"o_orderdate",   "int32"},  // stored as YYYYMMDD
    });

    fe.register_table("regions", {
        {"r_id", "int32"},
        {"r_name", "string"},
    });
}

// -------------------------------------------------------------------
// Test cases
// -------------------------------------------------------------------

void test_count_star()
{
    auto q = SqlFrontend::instance().bind("SELECT COUNT(*) FROM customers;");
    REQUIRE(q.valid, "count_star.valid");
    REQUIRE(q.error_kind == BindErrorKind::kNone, "count_star.error_kind");
    REQUIRE(q.table == "customers", "count_star.table");
    REQUIRE(q.projections.size() == 1, "count_star.proj_count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kCountStar,
            "count_star.agg_kind");
    REQUIRE(q.projections[0].column.empty(), "count_star.col_empty");
    REQUIRE(q.predicates.empty(), "count_star.no_predicates");
}

void test_count_star_where_equal()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id = 10;");
    REQUIRE(q.valid, "count_eq.valid");
    REQUIRE(q.table == "customers", "count_eq.table");
    REQUIRE(q.projections.size() == 1, "count_eq.proj_count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kCountStar,
            "count_eq.agg_kind");
    REQUIRE(q.predicates.size() == 1, "count_eq.pred_count");
    REQUIRE(q.predicates[0].column == "c_nation_id", "count_eq.pred_col");
    REQUIRE(q.predicates[0].op == CompareOp::kEqual, "count_eq.pred_op");
    REQUIRE(q.predicates[0].literal == 10, "count_eq.pred_lit");
    REQUIRE(q.predicates[0].logical_type == "int32", "count_eq.pred_type");
}

void test_count_star_where_less()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_balance < 500;");
    REQUIRE(q.valid, "count_lt.valid");
    REQUIRE(q.predicates.size() == 1, "count_lt.pred_count");
    REQUIRE(q.predicates[0].column == "c_balance", "count_lt.pred_col");
    REQUIRE(q.predicates[0].op == CompareOp::kLess, "count_lt.pred_op");
    REQUIRE(q.predicates[0].literal == 500, "count_lt.pred_lit");
}

void test_where_date_literal()
{
    // Bare `date '...'` folds to a YYYYMMDD integer literal.
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_orderdate >= date '1993-07-01';");
    REQUIRE(q.valid, "date_lit.valid");
    REQUIRE(q.predicates.size() == 1, "date_lit.pred_count");
    REQUIRE(q.predicates[0].column == "o_orderdate", "date_lit.col");
    REQUIRE(q.predicates[0].op == CompareOp::kGreaterEqual, "date_lit.op");
    REQUIRE(q.predicates[0].literal == 19930701, "date_lit.value");
}

void test_where_date_minus_interval_day()
{
    // date '1998-12-01' - interval '90' day == 1998-09-02 (TPC-H Q1 threshold).
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders "
        "WHERE o_orderdate <= date '1998-12-01' - interval '90' day;");
    REQUIRE(q.valid, "date_day.valid");
    REQUIRE(q.predicates.size() == 1, "date_day.pred_count");
    REQUIRE(q.predicates[0].op == CompareOp::kLessEqual, "date_day.op");
    REQUIRE(q.predicates[0].literal == 19980902, "date_day.value");
}

void test_where_date_plus_interval_month_year()
{
    // date '1993-07-01' + interval '3' month == 1993-10-01.
    auto qm = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders "
        "WHERE o_orderdate < date '1993-07-01' + interval '3' month;");
    REQUIRE(qm.valid, "date_month.valid");
    REQUIRE(qm.predicates[0].literal == 19931001, "date_month.value");

    // date '1994-01-01' + interval '1' year == 1995-01-01.
    auto qy = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders "
        "WHERE o_orderdate < date '1994-01-01' + interval '1' year;");
    REQUIRE(qy.valid, "date_year.valid");
    REQUIRE(qy.predicates[0].literal == 19950101, "date_year.value");
}

void test_where_date_range_and_between()
{
    // Date range as a conjunction (TPC-H Q6 shape) folds both bounds.
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders "
        "WHERE o_orderdate >= date '1994-01-01' "
        "AND o_orderdate < date '1994-01-01' + interval '1' year;");
    REQUIRE(q.valid, "date_range.valid");
    REQUIRE(q.predicates.size() == 2, "date_range.pred_count");
    REQUIRE(q.predicates[0].literal == 19940101, "date_range.lo");
    REQUIRE(q.predicates[1].literal == 19950101, "date_range.hi");

    // BETWEEN over folded date bounds.
    auto qb = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_orderdate "
        "BETWEEN date '1995-01-01' AND date '1996-12-31';");
    REQUIRE(qb.valid, "date_between.valid");
}

void test_sum_column()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount) FROM orders;");
    REQUIRE(q.valid, "sum.valid");
    REQUIRE(q.table == "orders", "sum.table");
    REQUIRE(q.projections.size() == 1, "sum.proj_count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kSum, "sum.agg_kind");
    REQUIRE(q.projections[0].column == "o_amount", "sum.col");
    REQUIRE(q.projections[0].logical_type == "int64", "sum.type");
    REQUIRE(q.predicates.empty(), "sum.no_predicates");
}

void test_sum_with_filter()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 1;");
    REQUIRE(q.valid, "sum_filt.valid");
    REQUIRE(q.projections.size() == 1, "sum_filt.proj_count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kSum,
            "sum_filt.agg_kind");
    REQUIRE(q.predicates.size() == 1, "sum_filt.pred_count");
    REQUIRE(q.predicates[0].column == "o_customer_id", "sum_filt.pred_col");
    REQUIRE(q.predicates[0].op == CompareOp::kEqual, "sum_filt.pred_op");
}

void test_count_column()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(o_amount) FROM orders;");
    REQUIRE(q.valid, "count_col.valid");
    REQUIRE(q.projections.size() == 1, "count_col.proj_count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kCount,
            "count_col.agg_kind");
    REQUIRE(q.projections[0].column == "o_amount", "count_col.col");
}

void test_column_projection()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT c_id, c_nation_id FROM customers;");
    REQUIRE(q.valid, "proj.valid");
    REQUIRE(q.table == "customers", "proj.table");
    REQUIRE(q.projections.size() == 2, "proj.count");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kNone, "proj.0.agg");
    REQUIRE(q.projections[0].column == "c_id", "proj.0.col");
    REQUIRE(q.projections[0].logical_type == "int32", "proj.0.type");
    REQUIRE(q.projections[1].column == "c_nation_id", "proj.1.col");
    REQUIRE(q.predicates.empty(), "proj.no_predicates");
}

void test_negative_literal()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_balance = -42;");
    REQUIRE(q.valid, "neg_lit.valid");
    REQUIRE(q.predicates.size() == 1, "neg_lit.pred_count");
    REQUIRE(q.predicates[0].literal == -42, "neg_lit.value");
}

void test_reversed_predicate()
{
    // literal on the left: "5 > c_id" should bind as "c_id < 5"
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE 5 > c_id;");
    REQUIRE(q.valid, "reversed.valid");
    REQUIRE(q.predicates.size() == 1, "reversed.pred_count");
    REQUIRE(q.predicates[0].column == "c_id", "reversed.col");
    REQUIRE(q.predicates[0].op == CompareOp::kLess, "reversed.op");
    REQUIRE(q.predicates[0].literal == 5, "reversed.lit");
}

// -------------------------------------------------------------------
// Error cases
// -------------------------------------------------------------------

void test_unknown_table()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM nonexistent;");
    REQUIRE(!q.valid, "unknown_table.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnknownTable,
            "unknown_table.kind");
}

void test_unknown_column_predicate()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE no_such_col = 1;");
    REQUIRE(!q.valid, "unknown_col_pred.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnknownColumn,
            "unknown_col_pred.kind");
}

void test_unknown_column_projection()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT no_such_col FROM customers;");
    REQUIRE(!q.valid, "unknown_col_proj.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnknownColumn,
            "unknown_col_proj.kind");
}

void test_unknown_column_sum()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(no_such_col) FROM customers;");
    REQUIRE(!q.valid, "unknown_col_sum.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnknownColumn,
            "unknown_col_sum.kind");
}

void test_type_mismatch_predicate()
{
    // o_status is "string"; comparing to an int literal is a type mismatch.
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_status = 1;");
    REQUIRE(!q.valid, "type_mismatch_pred.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kTypeMismatch,
            "type_mismatch_pred.kind");
}

void test_type_mismatch_sum()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_status) FROM orders;");
    REQUIRE(!q.valid, "type_mismatch_sum.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kTypeMismatch,
            "type_mismatch_sum.kind");
}

void test_group_by_accepted()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT c_nation_id, COUNT(*) FROM customers GROUP BY c_nation_id;");
    REQUIRE(q.valid, "group_by.valid");
    REQUIRE(q.group_by.size() == 1, "group_by.count");
    REQUIRE(q.group_by[0] == "c_nation_id", "group_by.col");
    REQUIRE(q.projections.size() == 2, "group_by.proj_count");
}

/// Unsupported clauses are rejected with an error.
void test_unsupported_clauses_rejected()
{
    const char* const statements[] = {
        "SELECT DISTINCT o_customer_id FROM orders;",
        "SELECT DISTINCT ON (o_customer_id) o_customer_id, o_id FROM orders;",
        "SELECT COUNT(DISTINCT o_customer_id) FROM orders;",
        "SELECT o_id FROM orders LIMIT 10%;",
        "SELECT o_id FROM orders USING SAMPLE 10;",
        "SELECT COUNT(*) FROM orders TABLESAMPLE 10%;",
        "SELECT o_id FROM orders QUALIFY row_number() OVER (ORDER BY o_id) = 1;",
        "SELECT o_customer_id, COUNT(*) FROM orders GROUP BY ROLLUP (o_customer_id);",
        "SELECT o_customer_id, COUNT(*) FROM orders GROUP BY CUBE (o_customer_id);",
        "SELECT COUNT(*) FILTER (WHERE o_id < 10) FROM orders;",
        "SELECT COUNT(*) FROM orders WHERE o_customer_id IN (SELECT c_id FROM customers LIMIT 3);",
        "SELECT COUNT(*) FROM customers WHERE EXISTS "
        "(SELECT * FROM orders WHERE o_customer_id = c_id LIMIT 1);",
        "SELECT COUNT(*) FROM customers WHERE EXISTS "
        "(SELECT COUNT(*) FROM orders WHERE o_customer_id = c_id);",
        "SELECT COUNT(*) FROM customers WHERE EXISTS (SELECT o_customer_id FROM orders "
        "WHERE o_customer_id = c_id GROUP BY o_customer_id HAVING SUM(o_amount) > 5);",
        "SELECT COUNT(*) FROM orders LEFT JOIN customers ON o_customer_id = c_id "
        "WHERE c_nation_id = 3;",
        "SELECT COUNT(c_nation_id) FROM orders LEFT JOIN customers ON o_customer_id = c_id;",
        "SELECT AVG(c_balance) FROM orders LEFT JOIN customers ON o_customer_id = c_id;",
        "SELECT c_nation_id, COUNT(*) FROM orders LEFT JOIN customers ON o_customer_id = c_id "
        "GROUP BY c_nation_id;",
        "SELECT SUM(c_nation_id + 1) FROM orders LEFT JOIN customers ON o_customer_id = c_id;",
        "SELECT SUM(c_id) FROM orders LEFT JOIN customers ON o_customer_id = c_id;",
        "SELECT COUNT(*) FROM orders LEFT JOIN customers ON o_customer_id = c_id "
        "JOIN regions ON c_nation_id = r_id;",
        "SELECT COUNT(*) FROM orders LEFT JOIN customers ON o_customer_id = c_id "
        "WHERE c_nation_id IN (SELECT r_id FROM regions);",
        "SELECT COUNT(*) FROM orders TABLESAMPLE 10%, customers WHERE o_customer_id = c_id;",
        "SELECT COUNT(*) FROM customers, (VALUES (1), (2)) t(a);",
        "SELECT SUM(o_id) FILTER (WHERE o_amount < 5) / 2 FROM orders;",
        "SELECT SUM(DISTINCT c_nation_id + 1) FROM customers, orders WHERE o_customer_id = c_id;",
        "SELECT COUNT(*) FROM orders WHERE o_customer_id IN (SELECT c_id FROM customers "
        "QUALIFY row_number() OVER (ORDER BY c_id) = 1);",
        "SELECT COUNT(*) FROM customers WHERE c_id IN (SELECT o_customer_id FROM orders "
        "GROUP BY o_customer_id HAVING SUM(o_amount) FILTER (WHERE o_id < 9) > 5);",
        "SELECT COUNT(*) FROM customers WHERE EXISTS "
        "(SELECT COUNT(*) > 3 FROM orders WHERE o_customer_id = c_id);",
        "SELECT COUNT(*) FROM orders WHERE o_customer_id < "
        "(SELECT COUNT(*) FROM customers WHERE c_nation_id < 3 LIMIT 0);",
        "SELECT COUNT(*) FROM customers WHERE c_nation_id >= "
        "(SELECT COUNT(o_id) FROM orders WHERE o_customer_id = c_id);",
        "SELECT COUNT(*) FROM customers WHERE NOT EXISTS "
        "(SELECT * FROM orders WHERE o_customer_id = c_id AND c_nation_id < 5);",
        "SELECT COUNT(*) FROM customers WHERE c_id NOT IN "
        "(SELECT o_customer_id FROM orders WHERE c_nation_id < 5);",
        "SELECT o_customer_id, SUM(1) FROM orders GROUP BY o_customer_id;",
        "SELECT o_customer_id, SUM(CASE WHEN o_id < 5 THEN 1 ELSE 1 END) FROM orders "
        "GROUP BY o_customer_id;",
        "SELECT COUNT(*) AS o_customer_id FROM orders GROUP BY o_customer_id "
        "ORDER BY o_customer_id;",
    };
    for (const char* sql : statements)
    {
        const auto q = SqlFrontend::instance().bind(sql);
        REQUIRE(!q.valid, std::string("ignored_clause.invalid: ") + sql);
        REQUIRE(!q.error.empty(), std::string("ignored_clause.message: ") + sql);
    }
}

void test_outer_join_filter_on_other_table_accepted()
{
    const auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*), SUM(c_balance) FROM orders LEFT JOIN customers ON o_customer_id = c_id "
        "WHERE o_orderdate < 19950101;");
    REQUIRE(q.valid, "outer_filter.valid");
}

void test_single_table_alias()
{
    const auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o.o_amount) FROM orders o WHERE o.o_id < 10;");
    REQUIRE(q.valid, "single_alias.valid");
    REQUIRE(q.projections.size() == 1 && q.projections[0].table == "orders",
            "single_alias.projection_table");
    REQUIRE(q.where_expression && q.where_expression->atom.table == "orders",
            "single_alias.predicate_table");
}

void test_order_by_plain_alias_normalized()
{
    const auto q = SqlFrontend::instance().bind(
        "SELECT o_id AS id FROM orders WHERE o_amount > 5 ORDER BY id;");
    REQUIRE(q.valid, "plain_alias_order.valid");
    REQUIRE(q.order_by.size() == 1 && q.order_by[0].column == "o_id", "plain_alias_order.column");
}

void test_order_by_aggregate_of_an_expression()
{
    const auto q = SqlFrontend::instance().bind(
        "SELECT c_nation_id, SUM(c_balance + 1) AS a, SUM(c_balance * 2) AS b FROM customers "
        "GROUP BY c_nation_id ORDER BY SUM(c_balance * 2) DESC;");
    REQUIRE(q.valid, "order_by_expression.valid");
    REQUIRE(q.order_by.size() == 1 && q.order_by[0].column == "b", "order_by_expression.column");

    // Both columns are called "total", so the sort key would be ambiguous.
    const auto twice = SqlFrontend::instance().bind(
        "SELECT c_nation_id, SUM(c_balance), SUM(c_id) FROM customers "
        "GROUP BY c_nation_id ORDER BY SUM(c_id);");
    REQUIRE(!twice.valid, "order_by_equal_names.invalid");
}

void test_table_aliases_in_outer_join_and_exists()
{
    const auto outer = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders o LEFT JOIN customers c ON o.o_customer_id = c.c_id;");
    REQUIRE(outer.valid, "alias_outer.valid: " + outer.error);
    const auto exists = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE EXISTS "
        "(SELECT * FROM orders o WHERE o.o_customer_id = c_id AND o.o_amount > 5);");
    REQUIRE(exists.valid, "alias_exists.valid: " + exists.error);

    // The name of the table keeps meaning the instance without an alias.
    const auto twice = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE EXISTS (SELECT * FROM orders o "
        "WHERE o.o_customer_id = orders.o_customer_id AND o.o_amount > 5);");
    REQUIRE(twice.valid, "alias_exists_same_table.valid: " + twice.error);
    const auto listed = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders, orders o WHERE orders.o_customer_id = o.o_id;");
    REQUIRE(listed.valid, "alias_after_same_table.valid: " + listed.error);
}

void test_multi_table_rejected()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers, orders;");
    REQUIRE(!q.valid, "multi_table.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnsupportedSql,
            "multi_table.kind");
}

void test_join_accepted()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers JOIN orders ON c_id = o_customer_id;");
    REQUIRE(q.valid, "join.valid");
    REQUIRE(q.join_edges.size() == 1, "join.edge_count");
    REQUIRE(q.join_edges[0].left.table == "customers"
            || q.join_edges[0].right.table == "customers",
            "join.edge_customers");
}

void test_non_star_join_edges_preserved()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders o "
        "JOIN customers c ON o.o_customer_id = c.c_id "
        "JOIN regions r ON c.c_nation_id = r.r_id;");
    REQUIRE(q.valid, "nonstar.valid");
    // Column references carry the SQL binding identity (alias), not the physical
    // name, so that self-joins stay addressable. Here the aliases are o/c/r.
    REQUIRE(q.table == "o", "nonstar.primary");
    REQUIRE(q.join_edges.size() == 2, "nonstar.edge_count");

    bool saw_oc = false;
    bool saw_cr = false;
    for (const auto& e : q.join_edges)
    {
        const bool oc =
            (e.left.table == "o" && e.left.column == "o_customer_id"
             && e.right.table == "c" && e.right.column == "c_id")
            || (e.right.table == "o" && e.right.column == "o_customer_id"
                && e.left.table == "c" && e.left.column == "c_id");
        const bool cr =
            (e.left.table == "c" && e.left.column == "c_nation_id"
             && e.right.table == "r" && e.right.column == "r_id")
            || (e.right.table == "c" && e.right.column == "c_nation_id"
                && e.left.table == "r" && e.left.column == "r_id");
        saw_oc = saw_oc || oc;
        saw_cr = saw_cr || cr;
    }
    REQUIRE(saw_oc, "nonstar.orders_customers_edge");
    REQUIRE(saw_cr, "nonstar.customers_regions_edge");
}

void test_self_join_accepted()
{
    // The same physical table under two aliases is a self-join. Binding keeps
    // the two arms distinct by their alias (a / b), which is the binding
    // identity carried in every column reference.
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers a JOIN customers b ON a.c_id = b.c_id;");
    REQUIRE(q.valid, "self_join.valid");
    REQUIRE(q.join_edges.size() == 1, "self_join.edge_count");
    const auto& e = q.join_edges[0];
    REQUIRE((e.left.table == "a" && e.right.table == "b")
            || (e.left.table == "b" && e.right.table == "a"),
            "self_join.alias_arms");
    REQUIRE(e.left.column == "c_id" && e.right.column == "c_id",
            "self_join.columns");
}

void test_left_join_accepted()
{
    // customers LEFT JOIN orders: customers is the kept (probe) side and orders
    // is the optional (build) side, so the edge is oriented build=orders,
    // probe=customers with join_type "left_outer".
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers "
        "LEFT JOIN orders ON c_id = o_customer_id;");
    REQUIRE(q.valid, "left_join.valid");
    REQUIRE(q.join_edges.size() == 1, "left_join.edge_count");
    REQUIRE(q.join_edges[0].join_type == "left_outer", "left_join.type");
    REQUIRE(q.join_edges[0].left.table == "orders", "left_join.build_is_orders");
    REQUIRE(q.join_edges[0].right.table == "customers",
            "left_join.probe_is_customers");
}

void test_select_star_rejected()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT * FROM customers;");
    REQUIRE(!q.valid, "star.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnsupportedSql, "star.kind");
}

void test_insert_rejected()
{
    auto q = SqlFrontend::instance().bind(
        "INSERT INTO customers VALUES (1, 2, 3);");
    REQUIRE(!q.valid, "insert.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnsupportedSql, "insert.kind");
}

void test_garbage_sql()
{
    auto q = SqlFrontend::instance().bind("NOT VALID SQL AT ALL");
    REQUIRE(!q.valid, "garbage.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kParseError, "garbage.kind");
}

void test_empty_sql()
{
    auto q = SqlFrontend::instance().bind("");
    REQUIRE(!q.valid, "empty.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kParseError, "empty.kind");
}

void test_compound_where_accepted()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_id = 1 AND c_nation_id = 2;");
    REQUIRE(q.valid, "compound_where.valid");
    REQUIRE(q.predicates.size() == 2, "compound_where.pred_count");
}

void test_ge_compare_accepted()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_amount >= 100;");
    REQUIRE(q.valid, "ge_compare.valid");
    REQUIRE(q.predicates.size() == 1, "ge_compare.pred_count");
    REQUIRE(q.predicates[0].op == CompareOp::kGreaterEqual, "ge_compare.op");
    REQUIRE(q.predicates[0].literal == 100, "ge_compare.lit");
}

void test_filtered_projection_accepted()
{
    // Single-table filtered projection binds: it lowers to a masked,
    // full-length result the client compacts after reconstruction.
    auto q = SqlFrontend::instance().bind(
        "SELECT c_id FROM customers WHERE c_nation_id = 10;");
    REQUIRE(q.valid, "filtered_projection.valid");
    REQUIRE(q.projections.size() == 1, "filtered_projection.proj");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kNone,
            "filtered_projection.not_agg");
    REQUIRE(q.predicates.size() == 1, "filtered_projection.pred");
}

void test_mixed_aggregate_projection_rejected()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT c_id, COUNT(*) FROM customers;");
    REQUIRE(!q.valid, "mixed_projection.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnsupportedSql,
            "mixed_projection.kind");
}

// -------------------------------------------------------------------
// Basic single-table query shapes
// -------------------------------------------------------------------

void test_basic_count_star()
{
    auto q = SqlFrontend::instance().bind("select count(*) from customers;");
    REQUIRE(q.valid, "basic_count.valid");
    REQUIRE(q.projections.size() == 1, "basic_count.proj");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kCountStar,
            "basic_count.agg");
    REQUIRE(q.table == "customers", "basic_count.table");
}

void test_basic_count_eq()
{
    auto q = SqlFrontend::instance().bind(
        "select count(*) from customers where c_nation_id = 10;");
    REQUIRE(q.valid, "basic_eq.valid");
    REQUIRE(q.projections.size() == 1, "basic_eq.proj");
    REQUIRE(q.projections[0].aggregate == AggregateKind::kCountStar,
            "basic_eq.agg");
    REQUIRE(q.predicates.size() == 1, "basic_eq.pred");
    REQUIRE(q.predicates[0].column == "c_nation_id", "basic_eq.col");
    REQUIRE(q.predicates[0].op == CompareOp::kEqual, "basic_eq.op");
    REQUIRE(q.predicates[0].literal == 10, "basic_eq.lit");
}

// -------------------------------------------------------------------
// Richer frontend capabilities
// -------------------------------------------------------------------

void test_string_equality_predicate()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_status = 'PAID';");
    REQUIRE(q.valid, "str_eq.valid");
    // String atoms are excluded from the flat predicates list so
    // downstream int-only consumers stay safe.
    REQUIRE(q.predicates.empty(), "str_eq.flat_empty");
    REQUIRE(q.where_expression != nullptr, "str_eq.tree");
    REQUIRE(q.where_expression->kind == BoundPredicateExpr::Kind::kAtom,
            "str_eq.tree_atom");
    const auto& atom = q.where_expression->atom;
    REQUIRE(atom.column == "o_status", "str_eq.col");
    REQUIRE(atom.op == CompareOp::kEqual, "str_eq.op");
    REQUIRE(atom.logical_type == "string", "str_eq.type");
    REQUIRE(atom.typed_literal.is_string(), "str_eq.typed_str");
    REQUIRE(atom.typed_literal.string_value == "PAID", "str_eq.typed_val");
    REQUIRE(atom.literal == 0, "str_eq.int_literal_zero");
}

void test_string_between_predicate()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM orders WHERE o_status BETWEEN 'A' AND 'Z';");
    REQUIRE(q.valid, "str_between.valid");
    REQUIRE(q.where_expression != nullptr, "str_between.tree");
    REQUIRE(q.where_expression->kind == BoundPredicateExpr::Kind::kAnd,
            "str_between.and");
    REQUIRE(q.where_expression->children.size() == 2, "str_between.child_count");
    const auto& lo = q.where_expression->children[0];
    const auto& hi = q.where_expression->children[1];
    REQUIRE(lo->kind == BoundPredicateExpr::Kind::kAtom, "str_between.lo_atom");
    REQUIRE(lo->atom.op == CompareOp::kGreaterEqual, "str_between.lo_op");
    REQUIRE(lo->atom.typed_literal.string_value == "A", "str_between.lo_val");
    REQUIRE(hi->kind == BoundPredicateExpr::Kind::kAtom, "str_between.hi_atom");
    REQUIRE(hi->atom.op == CompareOp::kLessEqual, "str_between.hi_op");
    REQUIRE(hi->atom.typed_literal.string_value == "Z", "str_between.hi_val");
    // String predicates keep the flat list empty.
    REQUIRE(q.predicates.empty(), "str_between.flat_empty");
}

void test_int_between_predicate()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_balance BETWEEN 10 AND 99;");
    REQUIRE(q.valid, "int_between.valid");
    REQUIRE(q.where_expression != nullptr, "int_between.tree");
    // Integer BETWEEN lowers to AND-of-atoms and fills the flat list.
    REQUIRE(q.predicates.size() == 2, "int_between.flat_count");
    REQUIRE(q.predicates[0].op == CompareOp::kGreaterEqual, "int_between.lo_op");
    REQUIRE(q.predicates[0].literal == 10, "int_between.lo_lit");
    REQUIRE(q.predicates[1].op == CompareOp::kLessEqual, "int_between.hi_op");
    REQUIRE(q.predicates[1].literal == 99, "int_between.hi_lit");
}

void test_or_predicate()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers "
        "WHERE c_nation_id = 1 OR c_nation_id = 2;");
    REQUIRE(q.valid, "or.valid");
    REQUIRE(q.where_expression != nullptr, "or.tree");
    REQUIRE(q.where_expression->kind == BoundPredicateExpr::Kind::kOr, "or.kind");
    REQUIRE(q.where_expression->children.size() == 2, "or.count");
    // OR should NOT populate the flat list (int-only conjunction rule).
    REQUIRE(q.predicates.empty(), "or.flat_empty");
}

void test_not_predicate()
{
    // DuckDB folds single-atom NOT (e.g. NOT (x=1) => x<>1); use a compound
    // operand so NOT survives into the parse tree.
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers "
        "WHERE NOT (c_nation_id = 1 OR c_id = 2);");
    REQUIRE(q.valid, "not.valid");
    REQUIRE(q.where_expression != nullptr, "not.tree");
    REQUIRE(q.where_expression->kind == BoundPredicateExpr::Kind::kNot, "not.kind");
    REQUIRE(q.where_expression->children.size() == 1, "not.count");
    REQUIRE(q.where_expression->children[0]->kind == BoundPredicateExpr::Kind::kOr,
            "not.inner_or");
    REQUIRE(q.predicates.empty(), "not.flat_empty");
}

void test_aggregate_expression()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount - o_customer_id) FROM orders;");
    REQUIRE(q.valid, "agg_expr.valid");
    REQUIRE(q.projections.size() == 1, "agg_expr.proj_count");
    const auto& proj = q.projections[0];
    REQUIRE(proj.aggregate == AggregateKind::kSum, "agg_expr.agg");
    REQUIRE(proj.column.empty(), "agg_expr.no_direct_col");
    REQUIRE(proj.expression != nullptr, "agg_expr.expr");
    REQUIRE(proj.expression->kind == BoundScalarExpr::Kind::kSub, "agg_expr.sub");
    REQUIRE(proj.expression->children.size() == 2, "agg_expr.kids");
    REQUIRE(proj.expression->children[0]->kind == BoundScalarExpr::Kind::kColumn,
            "agg_expr.lhs");
    REQUIRE(proj.expression->children[0]->column == "o_amount", "agg_expr.lhs_col");
    REQUIRE(proj.expression->children[1]->column == "o_customer_id",
            "agg_expr.rhs_col");
    REQUIRE(proj.logical_type == "int64", "agg_expr.type");
}

void test_aggregate_expression_mul_with_literal()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount * 2) FROM orders;");
    REQUIRE(q.valid, "agg_mul.valid");
    REQUIRE(q.projections.size() == 1, "agg_mul.proj_count");
    const auto& proj = q.projections[0];
    REQUIRE(proj.aggregate == AggregateKind::kSum, "agg_mul.agg");
    REQUIRE(proj.expression != nullptr, "agg_mul.expr");
    REQUIRE(proj.expression->kind == BoundScalarExpr::Kind::kMul, "agg_mul.mul");
    REQUIRE(proj.expression->children[1]->kind == BoundScalarExpr::Kind::kLiteral,
            "agg_mul.lit_child");
    REQUIRE(proj.expression->children[1]->literal.is_int(), "agg_mul.lit_int");
    REQUIRE(proj.expression->children[1]->literal.int_value == 2, "agg_mul.lit_val");
}

void test_projection_alias()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount) AS total FROM orders;");
    REQUIRE(q.valid, "alias.valid");
    REQUIRE(q.projections.size() == 1, "alias.proj_count");
    REQUIRE(q.projections[0].alias == "total", "alias.name");
}

void test_order_by_desc_alias()
{
    // ORDER BY references the SELECT-list alias — bind validates the key
    // against the output columns and normalizes it to the output name.
    auto q = SqlFrontend::instance().bind(
        "SELECT SUM(o_amount) AS total FROM orders ORDER BY total DESC;");
    REQUIRE(q.valid, "order.valid");
    REQUIRE(q.order_by.size() == 1, "order.count");
    REQUIRE(q.order_by[0].column == "total", "order.col");
    REQUIRE(q.order_by[0].direction == OrderDirection::kDescending, "order.dir");
}

void test_order_by_unknown_key_rejected()
{
    // A key matching no output column is a bind error.
    auto q = SqlFrontend::instance().bind(
        "SELECT c_nation_id, COUNT(*) FROM customers "
        "GROUP BY c_nation_id ORDER BY c_typo;");
    REQUIRE(!q.valid, "order_unknown.invalid");
    REQUIRE(q.error_kind == BindErrorKind::kUnknownColumn,
            "order_unknown.kind");
    REQUIRE(q.error.find("c_typo") != std::string::npos,
            "order_unknown.mentions_key");
}

void test_order_by_group_key_alias_normalized()
{
    // The grouped executor names key columns from the bare column, so an
    // alias of a group-key projection must normalize to the column name.
    auto q = SqlFrontend::instance().bind(
        "SELECT c_nation_id AS nation, COUNT(*) FROM customers "
        "GROUP BY c_nation_id ORDER BY nation;");
    REQUIRE(q.valid, "order_gk_alias.valid");
    REQUIRE(q.order_by.size() == 1, "order_gk_alias.count");
    REQUIRE(q.order_by[0].column == "c_nation_id", "order_gk_alias.col");
}

void test_order_by_qualified_asc()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT c_nation_id, COUNT(*) FROM customers "
        "GROUP BY c_nation_id ORDER BY c_nation_id ASC;");
    REQUIRE(q.valid, "order_asc.valid");
    REQUIRE(q.order_by.size() == 1, "order_asc.count");
    REQUIRE(q.order_by[0].column == "c_nation_id", "order_asc.col");
    REQUIRE(q.order_by[0].direction == OrderDirection::kAscending, "order_asc.dir");
}

void test_not_equal_accepted()
{
    auto q = SqlFrontend::instance().bind(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id <> 5;");
    REQUIRE(q.valid, "ne.valid");
    REQUIRE(q.predicates.size() == 1, "ne.count");
    REQUIRE(q.predicates[0].op == CompareOp::kNotEqual, "ne.op");
    REQUIRE(q.predicates[0].literal == 5, "ne.lit");
}

} // anonymous namespace

int main()
{
    register_fixture_tables();

    // Positive cases
    test_count_star();
    test_count_star_where_equal();
    test_count_star_where_less();
    test_where_date_literal();
    test_where_date_minus_interval_day();
    test_where_date_plus_interval_month_year();
    test_where_date_range_and_between();
    test_sum_column();
    test_sum_with_filter();
    test_count_column();
    test_column_projection();
    test_negative_literal();
    test_reversed_predicate();

    // Error cases
    test_unknown_table();
    test_unknown_column_predicate();
    test_unknown_column_projection();
    test_unknown_column_sum();
    test_type_mismatch_predicate();
    test_type_mismatch_sum();
    test_group_by_accepted();
    test_unsupported_clauses_rejected();
    test_outer_join_filter_on_other_table_accepted();
    test_single_table_alias();
    test_order_by_plain_alias_normalized();
    test_order_by_aggregate_of_an_expression();
    test_table_aliases_in_outer_join_and_exists();
    test_multi_table_rejected();
    test_join_accepted();
    test_non_star_join_edges_preserved();
    test_self_join_accepted();
    test_left_join_accepted();
    test_select_star_rejected();
    test_insert_rejected();
    test_garbage_sql();
    test_empty_sql();
    test_compound_where_accepted();
    test_ge_compare_accepted();
    test_filtered_projection_accepted();
    test_mixed_aggregate_projection_rejected();

    // Basic single-table shapes
    test_basic_count_star();
    test_basic_count_eq();

    // Typed literals, expr tree, aliases, ORDER BY, synonyms
    test_string_equality_predicate();
    test_string_between_predicate();
    test_int_between_predicate();
    test_or_predicate();
    test_not_predicate();
    test_aggregate_expression();
    test_aggregate_expression_mul_with_literal();
    test_projection_alias();
    test_order_by_desc_alias();
    test_order_by_unknown_key_rejected();
    test_order_by_group_key_alias_normalized();
    test_order_by_qualified_asc();
    test_not_equal_accepted();

    if (g_failures > 0)
    {
        std::cerr << "[bind_test] " << g_failures << " FAILURE(S)\n";
        return 1;
    }
    std::cout << "[bind_test] PASS\n";
    return 0;
}
