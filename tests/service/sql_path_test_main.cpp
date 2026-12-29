// privdex_sql_path_test
//
// SQL path test, end to end. Requires MPI (mpirun -np 3). Covers:
//   - Gateway SQL path: bind -> IR -> lowering -> lowered-plan runtime
//   - COUNT(*) and filtered COUNT(*) results
//   - SUM(<col>) with and without filter
//   - Plain column projection
//   - Structured errors for unsupported SQL shapes
//   - single-table OR / NOT WHERE answers (outer, and inner WHERE of a
//     scalar subquery under a single-table and a join outer), explicit errors
//     for AVG / MIN / MAX / projections with such a WHERE
//   - inner scalar subqueries whose WHERE matches two or more rows or none
//     (DuckDB-checked), explicit errors for inner MIN / MAX, inner divisors
//     and inner IRs that cannot be built
//
// Run with:
//   mpirun -np 3 ./build/privdex_sql_path_test

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "comm/Comm.h"
#include "conf/Conf.h"
#include "utils/System.h"

#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"
#include "privdex/planner/physical_plan.h"
#include "privdex/service/gateway.h"
#include "privdex/service/query_protocol.h"
#include "privdex/service/server.h"

namespace
{

using json = nlohmann::json;

int g_failures = 0;

#define REQUIRE(cond, label)                                                   \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ << ":"     \
                      << __LINE__ << ": " #cond "\n";                          \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

/// Every LoweredStep field that changes server-side execution crosses the plan
/// wire; checked here for orqgroup_input_presorted.
void test_plan_wire_carries_presorted_flag()
{
    privdex::LoweredPlan plan;
    privdex::LoweredStep g;
    g.op = privdex::PhysicalOp::kOrqGroupAggregate;
    g.output = "grel_v_0";
    g.orqgroup_input_presorted = true;
    plan.steps.push_back(std::move(g));
    const auto j = privdex::encode_lowered_plan_for_servers(plan);
    REQUIRE(j["steps"][0].value("orqgroup_input_presorted", false),
            "wire.orqgroup_input_presorted");
}

void set_working_directory(const char* argv0)
{
    const char* base_dir = std::getenv("PRIVDEX_BASEDIR");
    if (base_dir && base_dir[0] != '\0')
    {
        std::error_code ec;
        std::filesystem::current_path(base_dir, ec);
        return;
    }

    std::filesystem::path exe_path;
#if defined(__linux__)
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0)
    {
        buf[len] = '\0';
        exe_path = std::filesystem::path(buf);
    }
#endif
    if (exe_path.empty() && argv0 && argv0[0] != '\0')
    {
        std::error_code ec;
        exe_path = std::filesystem::canonical(argv0, ec);
    }

    if (!exe_path.empty())
    {
        auto exe_dir = exe_path.parent_path();
        if (!exe_dir.empty())
        {
            std::error_code ec;
            std::filesystem::current_path(exe_dir.parent_path(), ec);
        }
    }
}

json execute_sql(const std::string& sql)
{
    auto raw = privdex::Gateway::instance().execute(sql);
    auto parsed = json::parse(raw, nullptr, false);
    REQUIRE(!parsed.is_discarded(), "response.json");
    return parsed;
}

void test_count_star()
{
    auto j = execute_sql("SELECT COUNT(*) FROM customers;");
    REQUIRE(j.value("status", "") == "ok", "count_star.status");
    REQUIRE(j["result"]["rows"].size() == 1, "count_star.row_count");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 4, "count_star.value");
}

void test_count_filtered_eq()
{
    auto j = execute_sql(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id = 10;");
    REQUIRE(j.value("status", "") == "ok", "count_eq.status");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 2, "count_eq.value");
}

void test_count_filtered_less()
{
    auto j = execute_sql(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id < 15;");
    REQUIRE(j.value("status", "") == "ok", "count_lt.status");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 2, "count_lt.value");
}

void test_sum()
{
    auto j = execute_sql("SELECT SUM(o_quantity) FROM orders;");
    REQUIRE(j.value("status", "") == "ok", "sum.status");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 26, "sum.value");
}

void test_sum_filtered()
{
    auto j = execute_sql(
        "SELECT SUM(o_quantity) FROM orders WHERE o_custkey = 1;");
    REQUIRE(j.value("status", "") == "ok", "sum_eq.status");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 12, "sum_eq.value");
}

void test_projection()
{
    auto j = execute_sql("SELECT c_custkey, c_nation_id FROM customers;");
    REQUIRE(j.value("status", "") == "ok", "projection.status");
    REQUIRE(j["result"]["columns"].size() == 2, "projection.col_count");
    REQUIRE(j["result"]["columns"][0]["name"].get<std::string>() == "c_custkey",
            "projection.col0");
    REQUIRE(j["result"]["columns"][1]["name"].get<std::string>() == "c_nation_id",
            "projection.col1");
    REQUIRE(j["result"]["rows"].size() == 4, "projection.row_count");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 1, "projection.r0c0");
    REQUIRE(j["result"]["rows"][0][1].get<int64_t>() == 10, "projection.r0c1");
    REQUIRE(j["result"]["rows"][3][0].get<int64_t>() == 4, "projection.r3c0");
    REQUIRE(j["result"]["rows"][3][1].get<int64_t>() == 30, "projection.r3c1");
}

void test_count_filtered_greater_equal()
{
    auto j = execute_sql(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id >= 10;");
    REQUIRE(j.value("status", "") == "ok", "count_ge.status");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 4, "count_ge.value");
}

void test_filtered_projection()
{
    // c_nation_id = {10, 20, 10, 30}; rows with nation 10 are custkey 1 and 3.
    // The server returns masked, full-length columns; the client compacts.
    auto j = execute_sql(
        "SELECT c_custkey FROM customers WHERE c_nation_id = 10;");
    REQUIRE(j.value("status", "") == "ok", "filtered_projection.status");
    REQUIRE(j["result"]["columns"].size() == 1, "filtered_projection.col_count");
    REQUIRE(j["result"]["rows"].size() == 2, "filtered_projection.row_count");
    REQUIRE(j["result"]["rows"][0][0].get<int64_t>() == 1, "filtered_projection.r0");
    REQUIRE(j["result"]["rows"][1][0].get<int64_t>() == 3, "filtered_projection.r1");
}

void test_filtered_projection_range()
{
    // c_nation_id < 15 -> nation 10 rows -> custkey 1 and 3, two columns.
    auto j = execute_sql(
        "SELECT c_custkey, c_nation_id FROM customers WHERE c_nation_id < 15;");
    REQUIRE(j.value("status", "") == "ok", "filtered_projection_range.status");
    REQUIRE(j["result"]["rows"].size() == 2, "filtered_projection_range.row_count");
    REQUIRE(j["result"]["rows"][0][1].get<int64_t>() == 10,
            "filtered_projection_range.r0c1");
}

// -------------------------------------------------------------------
// WHERE contract (build_ir in secure_ir.cpp), end to end: a single-table OR /
// NOT WHERE (outer, or the inner WHERE of an uncorrelated scalar subquery) is
// evaluated as masks over all rows. Fixture rows (mkfixture_main.cpp):
// orders o_custkey = {1, 2, 1, 3, 4}, o_quantity = {5, 3, 7, 2, 9}. Every
// expected value equals DuckDB's answer on the same plaintext rows.
// -------------------------------------------------------------------

void check_scalar(const std::string& sql, int64_t expected, const std::string& label)
{
    auto j = execute_sql(sql);
    const bool ok = j.value("status", "") == "ok";
    REQUIRE(ok, label + ".status: " + j.value("message", ""));
    if (!ok) return;
    const auto& rows = j["result"]["rows"];
    const bool one_int = rows.size() == 1 && rows[0].size() == 1
                         && rows[0][0].is_number_integer();
    REQUIRE(one_int, label + ".shape: " + rows.dump());
    if (!one_int) return;
    const int64_t got = rows[0][0].get<int64_t>();
    REQUIRE(got == expected, label + ".value: got " + std::to_string(got) + ", expected "
                                 + std::to_string(expected));
}

void check_refused(const std::string& sql, const std::string& message_part,
                   const std::string& label)
{
    auto j = execute_sql(sql);
    REQUIRE(j.value("status", "") == "error", label + ".status: " + j.dump());
    REQUIRE(j.value("code", "") == "UNSUPPORTED_QUERY", label + ".code");
    REQUIRE(j.value("message", "").find(message_part) != std::string::npos,
            label + ".message: " + j.value("message", ""));
}

void test_or_not_where_scalar_answers()
{
    check_scalar("SELECT COUNT(*) FROM orders WHERE o_quantity = 3 OR o_quantity = 9;",
                 2, "where.or_count");
    check_scalar("SELECT SUM(o_quantity) FROM orders WHERE o_quantity = 3 OR o_quantity = 9;",
                 12, "where.or_sum");
    check_scalar("SELECT COUNT(o_quantity) FROM orders WHERE o_quantity = 3 OR o_quantity = 9;",
                 2, "where.or_count_col");
    check_scalar("SELECT COUNT(*) FROM orders "
                 "WHERE (o_quantity = 3 OR o_quantity = 9) AND o_custkey < 4;",
                 1, "where.or_and_range_count");
    check_scalar("SELECT SUM(o_quantity) FROM orders "
                 "WHERE (o_quantity = 3 OR o_quantity = 9) AND o_custkey < 4;",
                 3, "where.or_and_range_sum");
    check_scalar("SELECT COUNT(*) FROM orders WHERE NOT (o_quantity = 3 OR o_quantity = 9);",
                 3, "where.not_or_count");
    check_scalar("SELECT SUM(o_quantity) FROM orders "
                 "WHERE NOT (o_quantity = 3 OR o_quantity = 9);",
                 14, "where.not_or_sum");
    check_scalar("SELECT COUNT(*) FROM orders WHERE NOT (o_quantity < 5 AND o_custkey > 2);",
                 4, "where.not_and_count");
    check_scalar("SELECT SUM(o_quantity) FROM orders "
                 "WHERE NOT (o_quantity < 5 AND o_custkey > 2);",
                 24, "where.not_and_sum");
    check_scalar("SELECT SUM(o_quantity) / 2 FROM orders "
                 "WHERE o_quantity = 3 OR o_quantity = 9;",
                 6, "where.or_sum_div");
}

// The inner WHEREs below each match exactly ONE row; they isolate one
// property: the inner WHERE is applied. Inner WHEREs matching two or more
// rows, or none, are in test_inner_subquery_multirow_and_empty below.
void test_or_inner_subquery_single_table_outer()
{
    // Inner SUM over o_custkey in {3, 9} = 2 (one row).
    check_scalar("SELECT COUNT(*) FROM orders WHERE o_quantity > "
                 "(SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 3 OR o_custkey = 9);",
                 4, "where.inner_or_single");
    // Inner SUM over NOT (o_custkey < 4 OR o_custkey = 9) = 9 (one row).
    check_scalar("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                 "(SELECT SUM(o_quantity) FROM orders "
                 "WHERE NOT (o_custkey < 4 OR o_custkey = 9));",
                 4, "where.inner_not_or_single");
    // Inner COUNT over o_custkey in {3, 9} = 1.
    check_scalar("SELECT COUNT(*) FROM orders WHERE o_quantity > "
                 "(SELECT COUNT(*) FROM orders "
                 "WHERE o_custkey = 3 OR o_custkey = 9);",
                 5, "where.inner_or_count_single");
}

void test_or_where_refused_shapes()
{
    const std::string where = " FROM orders WHERE o_quantity = 3 OR o_quantity = 9;";
    check_refused("SELECT AVG(o_quantity)" + where,
                  "supports only SUM / COUNT, not AVG / MIN / MAX", "where.avg_refused");
    check_refused("SELECT MIN(o_quantity)" + where,
                  "supports only SUM / COUNT, not AVG / MIN / MAX", "where.min_refused");
    check_refused("SELECT MAX(o_quantity)" + where,
                  "supports only SUM / COUNT, not AVG / MIN / MAX", "where.max_refused");
    check_refused("SELECT o_orderkey" + where, "is not supported on the orq route",
                  "where.projection_refused");
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity > "
                  "(SELECT AVG(o_quantity) FROM orders "
                  "WHERE o_custkey = 2 OR o_custkey = 3);",
                  "unsupported scalar subquery aggregate", "where.inner_avg_refused");
    check_refused("SELECT o_custkey FROM orders GROUP BY o_custkey;",
                  "GROUP BY needs an aggregate", "group_by_without_aggregate_refused");
}

// Filtered inner aggregates over two or more rows, or over no row. The
// inner value is a 1-row kMaskedSumSecret / kCountSecret; an inner SUM
// over no row is SQL NULL, so its comparison is false on every row. Expected
// values are DuckDB 1.5.4 answers on the fixture rows.
void test_inner_subquery_multirow_and_empty()
{
    // Inner COUNT over o_custkey in {1, 2} = 3 rows -> o_quantity in {5, 7, 9}.
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT COUNT(*) FROM orders "
                 "WHERE o_custkey = 1 OR o_custkey = 2);",
                 3, "mr.or_count");
    // Inner SUM over o_custkey in {2, 3} = 3 + 2 = 5.
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity < (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 2 OR o_custkey = 3);",
                 2, "mr.or_sum_lt");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 2 OR o_custkey = 3);",
                 2, "mr.or_sum_gt");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity < (SELECT SUM(o_quantity) FROM orders "
                 "WHERE NOT (o_custkey = 1 OR o_custkey = 4));",
                 2, "mr.not_or_sum");
    // Same two rows through a flat inner WHERE.
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity < (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey > 1 AND o_custkey < 4);",
                 2, "mr.flat_sum_lt");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey > 1 AND o_custkey < 4);",
                 2, "mr.flat_sum_gt");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT COUNT(*) FROM orders WHERE o_custkey < 3);",
                 3, "mr.flat_count");
    // SUM outer over the multi-row inner COUNT (3): 5 + 7 + 9.
    check_scalar("SELECT SUM(o_quantity) FROM orders WHERE o_quantity > "
                 "(SELECT COUNT(*) FROM orders WHERE o_custkey = 1 OR o_custkey = 3);",
                 21, "mr.sum_outer");
    // NOT (x > S) with S = 5 over two rows: o_quantity in {5, 3, 2}.
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "NOT (o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 2 OR o_custkey = 3));",
                 3, "mr.not_cmp_sum");
    // No inner row: SUM is NULL, `x op NULL` is never true (0 rows), also
    // under NOT; COUNT is 0, not NULL (all 5 quantities are > 0).
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 7 OR o_custkey = 8);",
                 0, "mr.empty_or_sum");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity < (SELECT SUM(o_quantity) FROM orders WHERE o_custkey > 10);",
                 0, "mr.empty_flat_sum");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "NOT (o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 7));",
                 0, "mr.empty_not_sum");
    check_scalar("SELECT COUNT(*) FROM orders WHERE "
                 "o_quantity > (SELECT COUNT(*) FROM orders "
                 "WHERE o_custkey = 7 OR o_custkey = 8);",
                 5, "mr.empty_count");
}

void test_inner_subquery_refused_shapes()
{
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                  "(SELECT MIN(o_quantity) FROM orders WHERE o_custkey = 1 OR o_custkey = 2);",
                  "inner MIN / MAX", "inner.min_or_refused");
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                  "(SELECT MAX(o_quantity) FROM orders WHERE o_custkey < 3);",
                  "inner MIN / MAX", "inner.max_flat_refused");
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                  "(SELECT SUM(o_quantity) / 2 FROM orders "
                  "WHERE o_custkey = 1 OR o_custkey = 2);",
                  "post-aggregate divisor", "inner.sum_div_or_refused");
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                  "(SELECT SUM(o_quantity) / 4 FROM orders);",
                  "post-aggregate divisor", "inner.sum_div_refused");
    // Inner join graph that is not a tree (two edges between the same two
    // tables): the inner IR cannot be built, so the query is refused.
    check_refused("SELECT COUNT(*) FROM orders WHERE o_quantity < "
                  "(SELECT COUNT(*) FROM orders, customers "
                  "WHERE o_custkey = c_custkey AND o_quantity = c_custkey);",
                  "failed to lower scalar-subquery WHERE predicate",
                  "inner.non_tree_join_refused");
    // A scalar subquery under OR (or under NOT over a compound) is refused by
    // the binder before the IR, so the NULL guard never meets those positions.
    check_refused("SELECT COUNT(*) FROM orders WHERE (o_quantity = 3 OR o_quantity = 9) "
                  "OR o_quantity > (SELECT SUM(o_quantity) FROM orders WHERE o_custkey = 7);",
                  "predicate RHS must be a literal", "inner.subquery_under_or_refused");
}

void test_or_inner_subquery_join_outer()
{
    // The fixture manifest declares no primary key, and the orq route plans a
    // join only against a primary-key side. c_custkey is unique ({1, 2, 3, 4},
    // mkfixture_main.cpp), so declare it here; this is the last query run.
    privdex::TableEntry* customers = privdex::Catalog::instance().find_table("customers");
    REQUIRE(customers != nullptr, "where.inner_or_join.customers");
    if (!customers) return;
    for (auto& col : customers->columns)
    {
        if (col.name == "c_custkey") col.is_primary_key = true;
    }
    // Every order joins one customer; inner SUM over o_custkey in {3, 9} = 2
    // (one row, see the note above test_or_inner_subquery_single_table_outer).
    check_scalar("SELECT COUNT(*) FROM orders, customers WHERE o_custkey = c_custkey "
                 "AND o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 3 OR o_custkey = 9);",
                 4, "where.inner_or_join");
    // Multi-row inner under a join outer: inner SUM over o_custkey in {2, 3}
    // = 5 -> joined orders with o_quantity in {7, 9}.
    check_scalar("SELECT COUNT(*) FROM orders, customers WHERE o_custkey = c_custkey "
                 "AND o_quantity > (SELECT SUM(o_quantity) FROM orders "
                 "WHERE o_custkey = 2 OR o_custkey = 3);",
                 2, "mr.inner_or_join_outer");
    // Join INNER with an OR over both tables: rows with c_nation_id = 10 or
    // o_quantity = 3 -> 4 -> o_quantity in {5, 7, 9}.
    check_scalar("SELECT COUNT(*) FROM orders WHERE o_quantity > "
                 "(SELECT COUNT(*) FROM orders, customers WHERE o_custkey = c_custkey "
                 "AND (c_nation_id = 10 OR o_quantity = 3));",
                 3, "mr.join_inner_or_count");
    // Non-tree inner join under a join outer: refused.
    check_refused("SELECT COUNT(*) FROM orders, customers WHERE o_custkey = c_custkey "
                  "AND o_quantity > (SELECT COUNT(*) FROM orders, customers "
                  "WHERE o_custkey = c_custkey AND o_quantity = c_custkey);",
                  "failed to lower scalar-subquery WHERE predicate",
                  "inner.non_tree_join_under_join_refused");
}

} // anonymous namespace

int main(int argc, char** argv)
{
    set_working_directory(argv ? argv[0] : nullptr);
    System::init(argc, argv);

    const std::string snapshot_root = "data/fixtures/minimal";
    std::string error;

    if (Comm::isClient())
    {
        test_plan_wire_carries_presorted_flag();

        bool ok = privdex::Gateway::instance().load_snapshot(snapshot_root, error);
        REQUIRE(ok, "gateway.load_snapshot");

        test_count_star();
        test_count_filtered_eq();
        test_count_filtered_less();
        test_sum();
        test_sum_filtered();
        test_projection();
        test_count_filtered_greater_equal();
        test_filtered_projection();
        test_filtered_projection_range();
        test_or_not_where_scalar_answers();
        test_or_inner_subquery_single_table_outer();
        test_or_where_refused_shapes();
        test_inner_subquery_multirow_and_empty();
        test_inner_subquery_refused_shapes();
        test_or_inner_subquery_join_outer();

        privdex::Gateway::notify_servers_sync(json{{"type", "exit"}}.dump());

        if (g_failures == 0)
        {
            std::cout << "[sql_path_test] PASS\n";
        }
        else
        {
            std::cout << "[sql_path_test] FAIL with " << g_failures
                      << " failure(s)\n";
        }
    }
    else
    {
        privdex::SnapshotManifest manifest;
        bool ok = privdex::load_snapshot_shares(snapshot_root, Comm::rank(),
                                                 manifest, error);
        REQUIRE(ok, "server.load_snapshot");
        privdex::Server::instance().run();
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
