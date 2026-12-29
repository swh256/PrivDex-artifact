// privdex_lowering_test
//
// Lowering tests. Runs without MPI. Covers:
//   - Lowering COUNT(*) to kCountStar (manifest, no MPC)
//   - Lowering COUNT(*) WHERE col = lit to Scan + FilterEq + Count
//   - Lowering COUNT(*) WHERE col < lit to Scan + FilterLess + Count
//   - Lowering COUNT(col) to kCountStar (columns hold no NULLs)
//   - Lowering COUNT(col) WHERE col = lit to Scan + FilterEq + Count
//   - Lowering SUM(col) to Scan + Sum
//   - Lowering SUM(col) WHERE col = lit to Scan + FilterEq + Scan + MaskedSum
//   - Lowering SUM(col) WHERE col < lit to Scan + FilterLess + Scan + MaskedSum
//   - Lowering column projection to Scan + Project per column
//   - lowered_plan_dump produces readable output
//   - basic single-table shapes: count_star and count_eq lowerings
//   - Error cases: unsupported compare op
//   - single-table OR / NOT WHERE evaluated as masks for SUM / COUNT
//     (outer and inner of a scalar subquery), explicit errors for AVG / MIN /
//     MAX / projections / the base route, flat plans byte-identical (golden)
//
// Exits 0 on success. On any failed assertion prints the label and returns 1.

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/index/hilbert_curve.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/secure_ir.h"
#include "privdex/frontend/bound_query.h"
#include "privdex/frontend/sql_frontend.h"

using privdex::AggregateKind;
using privdex::AuxEntry;
using privdex::BoundQuery;
using privdex::Catalog;
using privdex::ColumnMeta;
using privdex::CompareOp;
using privdex::DpRangeTreeDescriptor;
using privdex::HilbertDescriptor;
using privdex::LoweredPlan;
using privdex::LoweredStep;
using privdex::PhysicalOp;
using privdex::SecIrNode;
using privdex::SecIrNodePtr;
using privdex::ShareDomain;
using privdex::SpecialIndexDescriptor;
using privdex::SqlFrontend;
using privdex::TableEntry;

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

/// Register fixture tables in both the Catalog and SqlFrontend.
void register_fixture_tables()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("customers", {
        {"c_id",        "int32"},
        {"c_nation_id", "int32"},
        {"c_balance",   "int64"},
    });
    {
        TableEntry te;
        te.name = "customers";
        te.role = "dimension";
        te.row_count = 4;
        te.columns = {
            {"c_id",        "int32", ShareDomain::kBool, 32},
            {"c_nation_id", "int32", ShareDomain::kBool, 32},
            {"c_balance",   "int64", ShareDomain::kBool, 64},
        };
        te.columns[0].is_primary_key = true;  // c_id is the PK
        cat.register_table(std::move(te));
    }

    fe.register_table("orders", {
        {"o_id",          "int32"},
        {"o_customer_id", "int32"},
        {"o_amount",      "int64"},
        {"o_status",      "string"},
    });
    {
        TableEntry te;
        te.name = "orders";
        te.role = "fact";
        te.row_count = 5;
        te.columns = {
            {"o_id",          "int32",  ShareDomain::kBool, 32},
            {"o_customer_id", "int32",  ShareDomain::kBool, 32},
            {"o_amount",      "int64",  ShareDomain::kBool, 64},
            {"o_status",      "string", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }
}

/// Helper: bind SQL, build IR, lower to plan.
LoweredPlan lower_sql(const std::string& sql, std::string& error)
{
    auto bq = SqlFrontend::instance().bind(sql);
    if (!bq.valid)
    {
        error = "bind failed: " + bq.error;
        return {};
    }

    std::string ir_err;
    auto ir = privdex::build_ir(bq, ir_err);
    if (!ir)
    {
        error = "build_ir failed: " + ir_err;
        return {};
    }

    return privdex::lower_ir(*ir, error);
}

/// Helper: bind SQL, build the general-join IR, lower on the orq route.
LoweredPlan lower_sql_orq(const std::string& sql, std::string& error)
{
    auto bq = SqlFrontend::instance().bind(sql);
    if (!bq.valid)
    {
        error = "bind failed: " + bq.error;
        return {};
    }

    std::string ir_err;
    auto ir = privdex::build_ir(bq, &Catalog::instance(), ir_err);
    if (!ir)
    {
        error = "build_ir failed: " + ir_err;
        return {};
    }

    return privdex::lower_ir(*ir, &Catalog::instance(),
                             privdex::ExecutionRoute::kOrq, error);
}

// -------------------------------------------------------------------
// Test: COUNT(*)
// -------------------------------------------------------------------

void test_count_star()
{
    std::string err;
    auto plan = lower_sql("SELECT COUNT(*) FROM customers;", err);
    REQUIRE(err.empty(), "count_star.no_error");
    REQUIRE(plan.is_aggregate, "count_star.is_agg");
    REQUIRE(plan.steps.size() == 1, "count_star.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kCountStar, "count_star.op");
    REQUIRE(plan.steps[0].static_value == 4, "count_star.value");
    REQUIRE(plan.results.size() == 1, "count_star.result_count");
    REQUIRE(plan.results[0].alias == "cnt", "count_star.alias");
    REQUIRE(plan.results[0].step == "count_0", "count_star.result_name");
}

// -------------------------------------------------------------------
// Test: COUNT(*) WHERE col = lit
// -------------------------------------------------------------------

void test_count_eq()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id = 10;", err);
    REQUIRE(err.empty(), "count_eq.no_error");
    REQUIRE(plan.is_aggregate, "count_eq.is_agg");
    REQUIRE(plan.steps.size() == 3, "count_eq.step_count");

    // Step 0: Scan the filter column
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "count_eq.s0_op");
    REQUIRE(plan.steps[0].table == "customers", "count_eq.s0_table");
    REQUIRE(plan.steps[0].column == "c_nation_id", "count_eq.s0_col");
    REQUIRE(plan.steps[0].output == "scan_0", "count_eq.s0_out");

    // Step 1: FilterEq
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "count_eq.s1_op");
    REQUIRE(plan.steps[1].input == "scan_0", "count_eq.s1_in");
    REQUIRE(plan.steps[1].literal == 10, "count_eq.s1_lit");
    REQUIRE(plan.steps[1].bit_width == 32, "count_eq.s1_bw");
    REQUIRE(plan.steps[1].output == "filter_1", "count_eq.s1_out");

    // Step 2: Count
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "count_eq.s2_op");
    REQUIRE(plan.steps[2].input == "filter_1", "count_eq.s2_in");
    REQUIRE(plan.steps[2].output == "count_0", "count_eq.s2_out");

    REQUIRE(plan.results.size() == 1, "count_eq.result_count");
    REQUIRE(plan.results[0].alias == "cnt", "count_eq.alias");
}

// -------------------------------------------------------------------
// Test: COUNT(*) WHERE col < lit
// -------------------------------------------------------------------

void test_count_less()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM customers WHERE c_balance < 500;", err);
    REQUIRE(err.empty(), "count_lt.no_error");
    REQUIRE(plan.steps.size() == 3, "count_lt.step_count");

    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "count_lt.s0_op");
    REQUIRE(plan.steps[0].column == "c_balance", "count_lt.s0_col");

    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterLess, "count_lt.s1_op");
    REQUIRE(plan.steps[1].literal == 500, "count_lt.s1_lit");
    REQUIRE(plan.steps[1].bit_width == 64, "count_lt.s1_bw");

    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "count_lt.s2_op");
}

// -------------------------------------------------------------------
// Test: COUNT(col) -> kCountStar (columns hold no NULLs)
// -------------------------------------------------------------------

void test_count_column()
{
    std::string err;
    auto plan = lower_sql("SELECT COUNT(o_amount) FROM orders;", err);
    REQUIRE(err.empty(), "count_col.no_error");
    REQUIRE(plan.is_aggregate, "count_col.is_agg");
    REQUIRE(plan.steps.size() == 1, "count_col.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kCountStar, "count_col.op");
    REQUIRE(plan.steps[0].static_value == 5, "count_col.value");
    REQUIRE(plan.results[0].alias == "cnt", "count_col.alias");
}

// -------------------------------------------------------------------
// Test: COUNT(col) WHERE col = lit
// -------------------------------------------------------------------

void test_count_column_filtered()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(o_amount) FROM orders WHERE o_customer_id = 1;", err);
    REQUIRE(err.empty(), "count_col_filt.no_error");
    REQUIRE(plan.steps.size() == 3, "count_col_filt.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "count_col_filt.s0_op");
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "count_col_filt.s1_op");
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "count_col_filt.s2_op");
    REQUIRE(plan.results[0].alias == "cnt", "count_col_filt.alias");
}

// -------------------------------------------------------------------
// Test: SUM(col)
// -------------------------------------------------------------------

void test_sum()
{
    std::string err;
    auto plan = lower_sql("SELECT SUM(o_amount) FROM orders;", err);
    REQUIRE(err.empty(), "sum.no_error");
    REQUIRE(plan.is_aggregate, "sum.is_agg");
    REQUIRE(plan.steps.size() == 2, "sum.step_count");

    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "sum.s0_op");
    REQUIRE(plan.steps[0].table == "orders", "sum.s0_table");
    REQUIRE(plan.steps[0].column == "o_amount", "sum.s0_col");

    REQUIRE(plan.steps[1].op == PhysicalOp::kSum, "sum.s1_op");
    REQUIRE(plan.steps[1].input == "scan_0", "sum.s1_in");
    REQUIRE(plan.steps[1].bit_width == 64, "sum.s1_bw");

    REQUIRE(plan.results.size() == 1, "sum.result_count");
    REQUIRE(plan.results[0].alias == "total", "sum.alias");
}

// -------------------------------------------------------------------
// Test: SUM(col) WHERE col = lit
// -------------------------------------------------------------------

void test_sum_filtered_eq()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 1;", err);
    REQUIRE(err.empty(), "sum_eq.no_error");
    REQUIRE(plan.is_aggregate, "sum_eq.is_agg");
    REQUIRE(plan.steps.size() == 4, "sum_eq.step_count");

    // Scan filter column
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "sum_eq.s0_op");
    REQUIRE(plan.steps[0].column == "o_customer_id", "sum_eq.s0_col");

    // FilterEq
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "sum_eq.s1_op");
    REQUIRE(plan.steps[1].literal == 1, "sum_eq.s1_lit");

    // Scan measure column
    REQUIRE(plan.steps[2].op == PhysicalOp::kScan, "sum_eq.s2_op");
    REQUIRE(plan.steps[2].column == "o_amount", "sum_eq.s2_col");

    // MaskedSum
    REQUIRE(plan.steps[3].op == PhysicalOp::kMaskedSum, "sum_eq.s3_op");
    REQUIRE(plan.steps[3].input == "filter_1", "sum_eq.s3_mask");
    REQUIRE(plan.steps[3].input_b == "scan_2", "sum_eq.s3_col");
    REQUIRE(plan.steps[3].bit_width == 64, "sum_eq.s3_bw");

    REQUIRE(plan.results[0].alias == "total", "sum_eq.alias");
}

// -------------------------------------------------------------------
// Test: SUM(col) WHERE col < lit
// -------------------------------------------------------------------

void test_sum_filtered_less()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT SUM(o_amount) FROM orders WHERE o_customer_id < 3;", err);
    REQUIRE(err.empty(), "sum_lt.no_error");
    REQUIRE(plan.steps.size() == 4, "sum_lt.step_count");

    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "sum_lt.s0_op");
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterLess, "sum_lt.s1_op");
    REQUIRE(plan.steps[1].literal == 3, "sum_lt.s1_lit");
    REQUIRE(plan.steps[2].op == PhysicalOp::kScan, "sum_lt.s2_op");
    REQUIRE(plan.steps[3].op == PhysicalOp::kMaskedSum, "sum_lt.s3_op");
}

// -------------------------------------------------------------------
// Test: Column projection
// -------------------------------------------------------------------

void test_projection()
{
    std::string err;
    auto plan = lower_sql("SELECT c_id, c_nation_id FROM customers;", err);
    REQUIRE(err.empty(), "proj.no_error");
    REQUIRE(!plan.is_aggregate, "proj.not_agg");
    REQUIRE(plan.steps.size() == 4, "proj.step_count");

    // Column 0: scan + project
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "proj.s0_op");
    REQUIRE(plan.steps[0].column == "c_id", "proj.s0_col");
    REQUIRE(plan.steps[0].output == "scan_0", "proj.s0_out");

    REQUIRE(plan.steps[1].op == PhysicalOp::kProject, "proj.s1_op");
    REQUIRE(plan.steps[1].input == "scan_0", "proj.s1_in");
    REQUIRE(plan.steps[1].output == "proj_0", "proj.s1_out");

    // Column 1: scan + project
    REQUIRE(plan.steps[2].op == PhysicalOp::kScan, "proj.s2_op");
    REQUIRE(plan.steps[2].column == "c_nation_id", "proj.s2_col");
    REQUIRE(plan.steps[2].output == "scan_1", "proj.s2_out");

    REQUIRE(plan.steps[3].op == PhysicalOp::kProject, "proj.s3_op");
    REQUIRE(plan.steps[3].input == "scan_1", "proj.s3_in");
    REQUIRE(plan.steps[3].output == "proj_1", "proj.s3_out");

    REQUIRE(plan.results.size() == 2, "proj.result_count");
    REQUIRE(plan.results[0].alias == "c_id", "proj.res0_alias");
    REQUIRE(plan.results[0].step == "proj_0", "proj.res0_step");
    REQUIRE(plan.results[1].alias == "c_nation_id", "proj.res1_alias");
    REQUIRE(plan.results[1].step == "proj_1", "proj.res1_step");
}

// -------------------------------------------------------------------
// Test: lowered_plan_dump produces readable output
// -------------------------------------------------------------------

void test_dump()
{
    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM customers WHERE c_nation_id = 10;", err);
    REQUIRE(err.empty(), "dump.no_error");

    auto text = privdex::lowered_plan_dump(plan);
    REQUIRE(!text.empty(), "dump.non_empty");
    REQUIRE(text.find("LoweredPlan") != std::string::npos, "dump.has_header");
    REQUIRE(text.find("Scan") != std::string::npos, "dump.has_scan");
    REQUIRE(text.find("FilterEq") != std::string::npos, "dump.has_filter");
    REQUIRE(text.find("Count") != std::string::npos, "dump.has_count");
    REQUIRE(text.find("c_nation_id") != std::string::npos, "dump.has_col");
}

// -------------------------------------------------------------------
// Single table: COUNT(*) lowering
// -------------------------------------------------------------------

void test_basic_count_star()
{
    std::string err;
    auto plan = lower_sql("select count(*) from customers;", err);
    REQUIRE(err.empty(), "basic_count.no_error");
    REQUIRE(plan.steps.size() == 1, "basic_count.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kCountStar, "basic_count.op");
    REQUIRE(plan.steps[0].static_value == 4, "basic_count.value");
}

// -------------------------------------------------------------------
// Single table: COUNT(*) WHERE col = lit lowering
// -------------------------------------------------------------------

void test_basic_count_eq()
{
    std::string err;
    auto plan = lower_sql(
        "select count(*) from customers where c_nation_id = 10;", err);
    REQUIRE(err.empty(), "basic_eq.no_error");
    REQUIRE(plan.steps.size() == 3, "basic_eq.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "basic_eq.s0_op");
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "basic_eq.s1_op");
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "basic_eq.s2_op");
}

// -------------------------------------------------------------------
// WHERE contract (build_ir in secure_ir.cpp). For a single-table OR / NOT WHERE
// the full WHERE is evaluated as masks over all rows (SUM / COUNT on the orq
// route) or the query is refused with an error.
// -------------------------------------------------------------------

LoweredPlan lower_sql_route(const std::string& sql, privdex::ExecutionRoute route,
                            std::string& error)
{
    auto bq = SqlFrontend::instance().bind(sql);
    if (!bq.valid)
    {
        error = "bind failed: " + bq.error;
        return {};
    }
    std::string ir_err;
    auto ir = privdex::build_ir(bq, &Catalog::instance(), ir_err);
    if (!ir)
    {
        error = "build_ir failed: " + ir_err;
        return {};
    }
    return privdex::lower_ir(*ir, &Catalog::instance(), route, error);
}

const LoweredStep* step_producing(const LoweredPlan& plan, const std::string& output)
{
    for (const auto& s : plan.steps)
    {
        if (s.output == output) return &s;
    }
    return nullptr;
}

int count_ops(const LoweredPlan& plan, PhysicalOp op)
{
    return static_cast<int>(std::count_if(plan.steps.begin(), plan.steps.end(),
                                          [op](const LoweredStep& s) { return s.op == op; }));
}

void test_or_where_scalar_aggregate_masked()
{
    struct Case
    {
        std::string where;
        PhysicalOp top_mask_op;  // op producing the mask the aggregate reads
        bool has_or;
        bool has_not;
    };
    const std::vector<Case> cases = {
        {"o_customer_id = 3 OR o_customer_id = 9", PhysicalOp::kMaskOr, true, false},
        {"(o_customer_id = 3 OR o_customer_id = 9) AND o_amount < 100",
         PhysicalOp::kMaskAnd, true, false},
        {"NOT (o_customer_id = 3 OR o_customer_id = 9)", PhysicalOp::kBoolNot, true, true},
        {"NOT (o_customer_id < 5 AND o_amount > 2)", PhysicalOp::kBoolNot, false, true},
    };
    for (const auto& c : cases)
    {
        for (const bool is_sum : {false, true})
        {
            const std::string sql = std::string("SELECT ")
                + (is_sum ? "SUM(o_amount)" : "COUNT(*)") + " FROM orders WHERE "
                + c.where + ";";
            const std::string label = "or_masked[" + sql + "]";
            std::string err;
            auto plan = lower_sql_orq(sql, err);
            REQUIRE(err.empty(), label + ".no_error: " + err);
            // An empty plan with no error is a failure, never a skip.
            REQUIRE(!plan.steps.empty() && !plan.results.empty(), label + ".non_empty_plan");
            if (!err.empty() || plan.steps.empty() || plan.results.empty()) continue;

            // The aggregate reads the full mask.
            REQUIRE(count_ops(plan, PhysicalOp::kCountStar) == 0, label + ".no_count_star");
            REQUIRE(count_ops(plan, PhysicalOp::kSum) == 0, label + ".no_unmasked_sum");
            if (c.has_or)
            {
                REQUIRE(count_ops(plan, PhysicalOp::kMaskOr) >= 1, label + ".has_mask_or");
            }
            if (c.has_not)
            {
                REQUIRE(count_ops(plan, PhysicalOp::kBoolNot) >= 1, label + ".has_not");
            }

            const LoweredStep& last = plan.steps.back();
            REQUIRE(last.op == (is_sum ? PhysicalOp::kMaskedSum : PhysicalOp::kCount),
                    label + ".final_op");
            REQUIRE(plan.results.size() == 1 && plan.results[0].step == last.output,
                    label + ".result_is_final_step");
            const LoweredStep* mask = step_producing(plan, last.input);
            REQUIRE(mask != nullptr && mask->op == c.top_mask_op,
                    label + ".aggregate_reads_full_where_mask:\n"
                        + privdex::lowered_plan_dump(plan));
        }
    }
}

void test_or_where_unsupported_shapes_error()
{
    // Unsupported shapes are refused by name.
    const std::string where = " FROM orders WHERE o_customer_id = 3 OR o_customer_id = 9;";
    for (const std::string agg : {"AVG(o_amount)", "MIN(o_amount)", "MAX(o_amount)"})
    {
        const std::string label = "or_refused[" + agg + "]";
        // Every lower_ir caller checks `error` before using the plan
        // (sql_pipeline run_sql_query), so the error is the contract here.
        std::string err;
        lower_sql_orq("SELECT " + agg + where, err);
        REQUIRE(err.find("supports only SUM / COUNT, not AVG / MIN / MAX")
                    != std::string::npos,
                label + ".explicit_error: " + err);
    }
    {
        std::string err;
        auto plan = lower_sql_orq("SELECT o_id" + where, err);
        REQUIRE(err.find("single-table projection") != std::string::npos
                    && err.find("is not supported on the orq route")
                           != std::string::npos,
                "or_refused[projection].explicit_error: " + err);
        REQUIRE(plan.steps.empty() && plan.results.empty(), "or_refused[projection].no_plan");
    }
    {
        // The base route has no tree-evaluating scalar path.
        std::string err;
        auto plan = lower_sql_route("SELECT COUNT(*)" + where,
                                    privdex::ExecutionRoute::kBase, err);
        REQUIRE(err.find("not supported on the base route") != std::string::npos,
                "or_refused[base].explicit_error: " + err);
        REQUIRE(plan.steps.empty(), "or_refused[base].no_plan");
    }
    {
        // Catalog-free entry point: the chain collector rejects the tree.
        std::string err;
        auto plan = lower_sql("SELECT COUNT(*)" + where, err);
        REQUIRE(!err.empty(), "or_refused[no_catalog].explicit_error");
        REQUIRE(plan.steps.empty(), "or_refused[no_catalog].no_plan");
    }
}

/// The single step whose output starts with `prefix`, or nullptr (none or 2+).
const LoweredStep* unique_step_with_prefix(const LoweredPlan& plan, const std::string& prefix)
{
    const LoweredStep* found = nullptr;
    for (const auto& s : plan.steps)
    {
        if (s.output.rfind(prefix, 0) != 0) continue;
        if (found) return nullptr;
        found = &s;
    }
    return found;
}

/// Does some step consume `name` as its first or second input?
bool step_reads(const LoweredPlan& plan, PhysicalOp op, const std::string& name)
{
    return std::any_of(plan.steps.begin(), plan.steps.end(), [&](const LoweredStep& s)
                       { return s.op == op && (s.input == name || s.input_b == name); });
}

void test_inner_subquery_or_where_masked()
{
    // The inner WHERE of an uncorrelated scalar subquery is applied, and the inner
    // value is one row, which kBroadcastScalar copies. The inner SUM must be a 1-row
    // kMaskedSumSecret over the inner OR mask, broadcast, and guarded by a kCountSecret
    // over the same mask (SUM of no rows is NULL), in a single-table and in a join
    // outer query.
    const std::string inner =
        "(SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 2 OR o_customer_id = 3)";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"single", "SELECT COUNT(*) FROM orders WHERE o_amount > " + inner + ";"},
        {"join", "SELECT COUNT(*) FROM orders, customers WHERE o_customer_id = c_id "
                 "AND o_amount > " + inner + ";"},
    };
    for (const auto& [name, sql] : cases)
    {
        const std::string label = "inner_or[" + name + "]";
        std::string err;
        auto plan = lower_sql_orq(sql, err);
        REQUIRE(err.empty(), label + ".no_error: " + err);
        REQUIRE(!plan.steps.empty() && !plan.results.empty(), label + ".non_empty_plan");
        if (!err.empty() || plan.steps.empty()) continue;
        const std::string dump = privdex::lowered_plan_dump(plan);
        REQUIRE(count_ops(plan, PhysicalOp::kOrqGroupAggregate) == 0,
                label + ".no_keyless_group_aggregate:\n" + dump);
        REQUIRE(unique_step_with_prefix(plan, "subqsum_") == nullptr,
                label + ".no_unfiltered_inner_sum:\n" + dump);
        const LoweredStep* sum = unique_step_with_prefix(plan, "subqmsum_");
        REQUIRE(sum != nullptr && sum->op == PhysicalOp::kMaskedSumSecret,
                label + ".inner_masked_sum_secret:\n" + dump);
        if (!sum) continue;
        const LoweredStep* mask = step_producing(plan, sum->input);
        REQUIRE(mask != nullptr && mask->op == PhysicalOp::kMaskOr,
                label + ".inner_validity_is_or_mask");
        REQUIRE(step_reads(plan, PhysicalOp::kBroadcastScalar, sum->output),
                label + ".inner_sum_broadcast");
        const LoweredStep* cnt = unique_step_with_prefix(plan, "subqcnt_");
        REQUIRE(cnt != nullptr && cnt->op == PhysicalOp::kCountSecret
                    && cnt->input == sum->input,
                label + ".null_guard_counts_inner_rows:\n" + dump);
        REQUIRE(cnt && step_reads(plan, PhysicalOp::kBroadcastScalar, cnt->output),
                label + ".null_guard_broadcast");
        const LoweredStep* guard = unique_step_with_prefix(plan, "subqne_");
        REQUIRE(guard != nullptr && guard->op == PhysicalOp::kMaskAnd,
                label + ".null_guard_and:\n" + dump);
    }
}

void test_inner_subquery_reductions_and_refusals()
{
    // Inner COUNT with a WHERE: one 1-row kCountSecret over the inner mask;
    // COUNT of no rows is 0, not NULL, so no guard.
    for (const std::string& where : {std::string("o_customer_id = 2 OR o_customer_id = 3"),
                                     std::string("o_customer_id > 1 AND o_customer_id < 4")})
    {
        const std::string sql = "SELECT COUNT(*) FROM orders WHERE o_amount > "
                                "(SELECT COUNT(*) FROM orders WHERE " + where + ");";
        const std::string label = "inner_count[" + where + "]";
        std::string err;
        auto plan = lower_sql_orq(sql, err);
        REQUIRE(err.empty(), label + ".no_error: " + err);
        REQUIRE(!plan.steps.empty() && !plan.results.empty(), label + ".non_empty_plan");
        if (!err.empty() || plan.steps.empty()) continue;
        const std::string dump = privdex::lowered_plan_dump(plan);
        REQUIRE(count_ops(plan, PhysicalOp::kOrqGroupAggregate) == 0,
                label + ".no_keyless_group_aggregate:\n" + dump);
        const LoweredStep* cnt = unique_step_with_prefix(plan, "subqcnt_");
        REQUIRE(cnt != nullptr && cnt->op == PhysicalOp::kCountSecret,
                label + ".inner_count_secret:\n" + dump);
        REQUIRE(cnt && step_reads(plan, PhysicalOp::kBroadcastScalar, cnt->output),
                label + ".inner_count_broadcast");
        REQUIRE(unique_step_with_prefix(plan, "subqne_") == nullptr, label + ".no_guard");
    }
    {
        // NOT over a COUNT subquery or over a SUM without inner WHERE (never
        // NULL) stays supported.
        for (const std::string& sub : {std::string("(SELECT COUNT(*) FROM orders "
                                                   "WHERE o_customer_id = 2)"),
                                       std::string("(SELECT SUM(o_amount) FROM orders)")})
        {
            std::string err;
            auto plan = lower_sql_orq("SELECT COUNT(*) FROM orders WHERE NOT (o_amount > "
                                          + sub + ");",
                                      err);
            REQUIRE(err.empty() && !plan.steps.empty(), "inner_not_ok[" + sub + "]: " + err);
        }
    }
    // Shapes with no exact 1-row inner value must fail by name.
    const std::vector<std::pair<std::string, std::string>> refused = {
        {"(SELECT MIN(o_amount) FROM orders WHERE o_customer_id = 2 OR o_customer_id = 3)",
         "inner MIN / MAX"},
        {"(SELECT MAX(o_amount) FROM orders WHERE o_customer_id > 1 AND o_customer_id < 4)",
         "inner MIN / MAX"},
        {"(SELECT SUM(o_amount) / 2 FROM orders WHERE o_customer_id = 2)",
         "post-aggregate divisor"},
        {"(SELECT SUM(o_amount) / 2 FROM orders WHERE o_customer_id = 2 OR o_customer_id = 3)",
         "post-aggregate divisor"},
        {"(SELECT SUM(o_amount) / 1000 FROM orders)", "post-aggregate divisor"},
        {"(SELECT COUNT(o_amount) / 2 FROM orders WHERE o_customer_id = 2 OR o_customer_id = 3)",
         "post-aggregate divisor"},
    };
    for (const auto& [sub, message] : refused)
    {
        const std::string label = "inner_refused[" + sub + "]";
        std::string err;
        auto plan = lower_sql_orq("SELECT COUNT(*) FROM orders WHERE o_amount < " + sub + ";",
                                  err);
        REQUIRE(err.find(message) != std::string::npos, label + ".explicit_error: " + err);
    }
    {
        // SQL `NOT (x > S)` reaches the IR as the atom `x <= S` (the binder
        // pushes NOT into a single comparison and refuses NOT over a compound
        // with a subquery), so the NULL guard is ANDed after the inverted
        // comparison: still false on every row when no inner row qualifies.
        std::string err;
        auto plan = lower_sql_orq("SELECT COUNT(*) FROM orders WHERE NOT (o_amount > "
                                  "(SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 2));",
                                  err);
        REQUIRE(err.empty(), "inner_not_sum.no_error: " + err);
        const LoweredStep* guard = unique_step_with_prefix(plan, "subqne_");
        REQUIRE(guard != nullptr && plan.steps.back().op == PhysicalOp::kCount
                    && plan.steps.back().input == guard->output,
                "inner_not_sum.guard_is_outermost:\n" + privdex::lowered_plan_dump(plan));
    }
    {
        // A NOT node over such an atom in the IR (the binder produces none) must
        // be refused.
        auto bq = SqlFrontend::instance().bind(
            "SELECT COUNT(*) FROM orders WHERE o_amount > "
            "(SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 2);");
        std::string ir_err;
        auto ir = privdex::build_ir(bq, &Catalog::instance(), ir_err);
        REQUIRE(ir != nullptr, "inner_not_ir.built: " + ir_err);
        auto* agg = ir ? std::get_if<privdex::SecAggregate>(ir.get()) : nullptr;
        auto* ft = agg ? std::get_if<privdex::SecFilterTree>(agg->child.get()) : nullptr;
        REQUIRE(ft != nullptr && ft->predicate && ft->predicate->subquery,
                "inner_not_ir.subquery_atom");
        if (ft && ft->predicate)
        {
            ft->predicate = privdex::SecPredicate::make_not(std::move(ft->predicate));
            std::string err;
            auto plan = privdex::lower_ir(*ir, &Catalog::instance(),
                                          privdex::ExecutionRoute::kOrq, err);
            REQUIRE(err.find("not supported under NOT") != std::string::npos,
                    "inner_not_ir.explicit_error: " + err);
        }
    }
}

void test_flat_single_table_plan_text()
{
    // Golden plans: a flat WHERE keeps the per-atom filter chain. In the last
    // entry a flat inner WHERE of an uncorrelated scalar subquery
    // lowers to 1-row kMaskedSumSecret + kCountSecret with a NULL guard.
    const std::vector<std::pair<std::string, std::string>> golden = {
        {"SELECT COUNT(*) FROM orders WHERE o_customer_id = 3 AND o_amount < 100;",
         "LoweredPlan (6 steps, aggregate)\n"
         "  [0] Scan -> scan_0  table=orders column=o_amount\n"
         "  [1] FilterLess -> filter_1  input=scan_0 literal=100 w=64\n"
         "  [2] Scan -> scan_2  table=orders column=o_customer_id\n"
         "  [3] FilterEq -> filter_3  input=scan_2 literal=3 w=32\n"
         "  [4] MaskAnd -> and_4  a=filter_1 b=filter_3\n"
         "  [5] Count -> count_0  input=and_4\n"
         "  results: cnt=count_0\n"},
        {"SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 3;",
         "LoweredPlan (4 steps, aggregate)\n"
         "  [0] Scan -> scan_0  table=orders column=o_customer_id\n"
         "  [1] FilterEq -> filter_1  input=scan_0 literal=3 w=32\n"
         "  [2] Scan -> scan_2  table=orders column=o_amount\n"
         "  [3] MaskedSum -> msum_0  mask=filter_1 col=scan_2 w=64\n"
         "  results: total=msum_0\n"},
        {"SELECT AVG(o_amount) FROM orders WHERE o_customer_id = 3;",
         "LoweredPlan (6 steps, aggregate)\n"
         "  [0] Scan -> scan_0  table=orders column=o_customer_id\n"
         "  [1] FilterEq -> filter_1  input=scan_0 literal=3 w=32\n"
         "  [2] Scan -> scan_2  table=orders column=o_amount\n"
         "  [3] MaskedSumSecret -> sum_secret_0  mask=filter_1 col=scan_2 w=64\n"
         "  [4] CountSecret -> count_secret_0  input=filter_1\n"
         "  [5] AvgFinalize -> avg_0  sum=sum_secret_0 count=count_secret_0\n"
         "  results: avg=avg_0\n"},
        {"SELECT o_id FROM orders WHERE o_customer_id = 3;",
         "LoweredPlan (4 steps, columnar)\n"
         "  [0] Scan -> scan_0  table=orders column=o_customer_id\n"
         "  [1] FilterEq -> filter_1  input=scan_0 literal=3 w=32\n"
         "  [2] Scan -> scan_2  table=orders column=o_id\n"
         "  [3] ArithMul -> pmask_3  a=filter_1 b=scan_2 w=32\n"
         "  results: o_id=pmask_3\n"},
        {"SELECT COUNT(*) FROM orders WHERE o_amount > "
         "(SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 2);",
         "LoweredPlan (20 steps, aggregate)\n"
         "  [0] Scan -> scan_0  table=orders column=o_id\n"
         "  [1] Scan -> scan_1  table=orders column=o_customer_id\n"
         "  [2] Scan -> scan_2  table=orders column=o_amount\n"
         "  [3] Scan -> scan_3  table=orders column=o_status\n"
         "  [4] Scan -> scan_4  table=orders column=o_id\n"
         "  [5] Scan -> scan_5  table=orders column=o_customer_id\n"
         "  [6] Scan -> scan_6  table=orders column=o_amount\n"
         "  [7] Scan -> scan_7  table=orders column=o_status\n"
         "  [8] FilterEq -> filter_8  input=scan_5 literal=2 w=32\n"
         "  [9] MaskedSumSecret -> subqmsum_9  mask=filter_8 col=scan_6 w=64\n"
         "  [10] CountSecret -> subqcnt_10  input=filter_8\n"
         "  [11] BroadcastScalar -> subqb_11  scalar=subqmsum_9 shape=scan_2\n"
         "  [12] ArithLess -> subqc_12  a=subqb_11 b=scan_2 w=32\n"
         "  [13] ArithToBoolMask -> subqm_13  input=subqc_12\n"
         "  [14] BroadcastScalar -> subqnb_14  scalar=subqcnt_10 shape=scan_2\n"
         "  [15] Scan -> subqz_15  table= column=\n"
         "  [16] ArithLess -> subqc_16  a=subqz_15 b=subqnb_14 w=32\n"
         "  [17] ArithToBoolMask -> subqm_17  input=subqc_16\n"
         "  [18] MaskAnd -> subqne_18  a=subqm_13 b=subqm_17\n"
         "  [19] Count -> cnt_0  input=subqne_18\n"
         "  results: cnt=cnt_0\n"},
    };
    for (const auto& [sql, expected] : golden)
    {
        std::string err;
        auto plan = lower_sql_orq(sql, err);
        const std::string dump = err.empty() ? privdex::lowered_plan_dump(plan) : "ERROR " + err;
        REQUIRE(dump == expected, "flat_plan[" + sql + "]:\n" + dump);
    }
}

// -------------------------------------------------------------------
// Test: dp_range_tree index path
//
// Registers a 4-bin dp_range_tree aux on customers.c_id with hand-built
// (no-noise) trees so the probe arithmetic for `c_id == 2` is easy to
// reason about: prefix_lo over [0, 2) = 2, prefix_hi over [0, 3) = 3,
// window (2, 1). 1 < 4 (row_count) -> the cost gate accepts the index
// path. The lowered plan must:
//   - record an applied auxiliary_rewrites entry tagged "dp_range_tree",
//   - start with kIndexGather of just the filter column,
//   - apply the original predicate against the gathered column, with no
//     other mask (no kMaskAnd in the plan).
// -------------------------------------------------------------------

void register_dp_range_tree_aux_for_customers_c_id()
{
    AuxEntry aux;
    aux.name = "idx_customers_c_id_rt";
    aux.kind = privdex::IndexKind::kDpRangeTree;
    aux.base_table = "customers";
    aux.base_column = "c_id";
    aux.row_count = 4;
    aux.columns = {{"row_id", "int32", ShareDomain::kBool, 32}};

    DpRangeTreeDescriptor rt;
    rt.base_column = "c_id";
    rt.bin_width = 1;
    rt.domain_min = 0;
    rt.num_bins = 4;
    // Heap layout (N = 4, length 8): exact counts [1, 1, 1, 1].
    //   index   1  2  3  4  5  6  7
    //   exact   4  2  2  1  1  1  1
    // No DP noise added so the test asserts deterministic windows.
    rt.tree_lower = {0, 4, 2, 2, 1, 1, 1, 1};
    rt.tree_upper = {0, 4, 2, 2, 1, 1, 1, 1};
    rt.epsilon = 1.0;
    rt.delta = 1e-5;
    aux.descriptor = std::move(rt);

    Catalog::instance().register_auxiliary(std::move(aux));
}

void test_dp_range_tree_index_path()
{
    register_dp_range_tree_aux_for_customers_c_id();

    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM customers WHERE c_id = 2;", err);
    REQUIRE(err.empty(), "rt_idx.no_error");

    REQUIRE(plan.is_aggregate, "rt_idx.is_agg");

    // auxiliary_rewrites: one applied entry tagged "dp_range_tree".
    REQUIRE(plan.auxiliary_rewrites.size() == 1, "rt_idx.rewrites_count");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(rw.applied,                                 "rt_idx.applied");
    REQUIRE(rw.kind == "dp_range_tree",                 "rt_idx.kind");
    REQUIRE(rw.dim_table == "customers",                "rt_idx.dim_table");
    REQUIRE(rw.dim_column == "c_id",                    "rt_idx.dim_column");
    REQUIRE(rw.auxiliary_name == "idx_customers_c_id_rt",
            "rt_idx.aux_name");
    REQUIRE(rw.reason.find("dp_range_tree probe touched") == 0,
            "rt_idx.reason_prefix");

    // Plan shape: kIndexGather -> kFilterEq -> kCount.
    REQUIRE(plan.steps.size() == 3, "rt_idx.step_count");

    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather, "rt_idx.s0_op");
    REQUIRE(plan.steps[0].auxiliary_name == "idx_customers_c_id_rt",
            "rt_idx.s0_aux");
    REQUIRE(plan.steps[0].table == "customers",         "rt_idx.s0_table");
    REQUIRE(plan.steps[0].gather_columns.size() == 1,   "rt_idx.s0_one_col");
    REQUIRE(plan.steps[0].gather_columns[0] == "c_id",  "rt_idx.s0_col_name");
    REQUIRE(plan.steps[0].gather_outputs.size() == 1,   "rt_idx.s0_one_out");
    REQUIRE(plan.steps[0].gather_outputs[0] == "gather_filter_0",
            "rt_idx.s0_out_name");
    REQUIRE(plan.steps[0].windows.size() == 1,          "rt_idx.s0_one_window");
    REQUIRE(plan.steps[0].windows[0].first == 2,        "rt_idx.s0_offset");
    REQUIRE(plan.steps[0].windows[0].second == 1,       "rt_idx.s0_size");

    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq,  "rt_idx.s1_op");
    REQUIRE(plan.steps[1].input == "gather_filter_0",   "rt_idx.s1_in");
    REQUIRE(plan.steps[1].literal == 2,                 "rt_idx.s1_lit");
    REQUIRE(plan.steps[1].output == "filter_0",         "rt_idx.s1_out");

    REQUIRE(plan.steps[2].op == PhysicalOp::kCount,     "rt_idx.s2_op");
    REQUIRE(plan.steps[2].input == "filter_0",          "rt_idx.s2_in");
}

void test_dp_range_tree_partial_predicate_index_path()
{
    register_dp_range_tree_aux_for_customers_c_id();

    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM customers "
        "WHERE c_id = 2 AND c_nation_id = 10;", err);
    REQUIRE(err.empty(), "rt_partial.no_error");
    REQUIRE(plan.is_aggregate, "rt_partial.is_agg");

    REQUIRE(plan.auxiliary_rewrites.size() == 1,
            "rt_partial.rewrites_count");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(rw.applied, "rt_partial.applied");
    REQUIRE(rw.kind == "dp_range_tree", "rt_partial.kind");
    REQUIRE(rw.dim_table == "customers", "rt_partial.dim_table");
    REQUIRE(rw.dim_column == "c_id,c_nation_id", "rt_partial.dim_column");
    REQUIRE(rw.auxiliary_name == "idx_customers_c_id_rt",
            "rt_partial.aux_name");

    // The dp_range_tree only probes c_id. The remaining c_nation_id
    // predicate is gathered from the same index window and applied as a
    // secure post-filter.
    REQUIRE(plan.steps.size() == 5, "rt_partial.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather,
            "rt_partial.s0_op");
    REQUIRE(plan.steps[0].gather_columns.size() == 2,
            "rt_partial.s0_two_cols");
    REQUIRE(plan.steps[0].gather_columns[0] == "c_id",
            "rt_partial.s0_col0");
    REQUIRE(plan.steps[0].gather_columns[1] == "c_nation_id",
            "rt_partial.s0_col1");
    REQUIRE(plan.steps[0].gather_outputs[0] == "gather_filter_0",
            "rt_partial.s0_out0");
    REQUIRE(plan.steps[0].gather_outputs[1] == "gather_filter_1",
            "rt_partial.s0_out1");
    REQUIRE(plan.steps[0].windows.size() == 1,
            "rt_partial.s0_one_window");
    REQUIRE(plan.steps[0].windows[0].first == 2,
            "rt_partial.s0_offset");
    REQUIRE(plan.steps[0].windows[0].second == 1,
            "rt_partial.s0_size");

    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq,
            "rt_partial.s1_op");
    REQUIRE(plan.steps[2].op == PhysicalOp::kFilterEq,
            "rt_partial.s2_op");
    const bool has_c_id_filter =
        (plan.steps[1].input == "gather_filter_0"
         && plan.steps[1].literal == 2)
        || (plan.steps[2].input == "gather_filter_0"
            && plan.steps[2].literal == 2);
    const bool has_c_nation_filter =
        (plan.steps[1].input == "gather_filter_1"
         && plan.steps[1].literal == 10)
        || (plan.steps[2].input == "gather_filter_1"
            && plan.steps[2].literal == 10);
    REQUIRE(has_c_id_filter, "rt_partial.has_c_id_filter");
    REQUIRE(has_c_nation_filter, "rt_partial.has_c_nation_filter");

    REQUIRE(plan.steps[3].op == PhysicalOp::kMaskAnd,
            "rt_partial.s3_op");
    REQUIRE(plan.steps[4].op == PhysicalOp::kCount,
            "rt_partial.s4_op");
    REQUIRE(plan.steps[4].input == plan.steps[3].output,
            "rt_partial.s4_in");
}

void register_dp_range_tree_clip_fixture()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("rt_clip", {
        {"v", "int32"},
    });
    {
        TableEntry te;
        te.name = "rt_clip";
        te.role = "dimension";
        te.row_count = 4;
        te.columns = {
            {"v", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    AuxEntry aux;
    aux.name = "idx_rt_clip_v_rt";
    aux.kind = privdex::IndexKind::kDpRangeTree;
    aux.base_table = "rt_clip";
    aux.base_column = "v";
    aux.row_count = 4;
    aux.columns = {{"row_id", "int32", ShareDomain::kBool, 32}};

    DpRangeTreeDescriptor rt;
    rt.base_column = "v";
    rt.bin_width = 1;
    rt.domain_min = 0;
    rt.num_bins = 4;
    // Exact counts [1, 1, 1, 1], but noisy upper at the root exceeds the
    // payload row_count. The raw probe for v >= 2 is (2, 8); lowering must
    // clamp that to the legal auxiliary payload window (2, 2).
    rt.tree_lower = {0, 4, 2, 2, 1, 1, 1, 1};
    rt.tree_upper = {0, 10, 2, 8, 1, 1, 4, 4};
    rt.epsilon = 1.0;
    rt.delta = 1e-5;
    aux.descriptor = std::move(rt);

    cat.register_auxiliary(std::move(aux));
}

void test_dp_range_tree_window_clipped_to_aux_row_count()
{
    register_dp_range_tree_clip_fixture();

    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM rt_clip WHERE v >= 2;", err);
    REQUIRE(err.empty(), "rt_clip.no_error");
    REQUIRE(plan.auxiliary_rewrites.size() == 1, "rt_clip.rewrites_count");
    REQUIRE(plan.auxiliary_rewrites[0].applied, "rt_clip.applied");
    REQUIRE(plan.steps.size() == 4, "rt_clip.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather, "rt_clip.s0_op");
    REQUIRE(plan.steps[0].windows.size() == 1, "rt_clip.one_window");
    REQUIRE(plan.steps[0].windows[0].first == 2, "rt_clip.offset");
    REQUIRE(plan.steps[0].windows[0].second == 2, "rt_clip.size");
}

// -------------------------------------------------------------------
// Tests: hilbert index path
//
// A 2 x 2 grid over (x: bin_width=100, y: bin_width=10) with the same number
// of rows in every cell and no noise. A predicate on `x = 50` selects the two
// cells with x in bin 0, half of the table.
// -------------------------------------------------------------------

void register_hilbert_grid_fixture(const std::string& table, int64_t rows_per_cell,
                                   bool payload_columns)
{
    const std::vector<ColumnMeta> columns = {
        {"x", "int64", ShareDomain::kBool, 64},
        {"y", "int32", ShareDomain::kBool, 32},
    };
    SqlFrontend::instance().register_table(table, {{"x", "int64"}, {"y", "int32"}});
    TableEntry te;
    te.name = table;
    te.role = "dimension";
    te.row_count = 4 * rows_per_cell;
    te.columns = columns;
    Catalog::instance().register_table(std::move(te));

    AuxEntry aux;
    aux.name = "idx_" + table + "_x__y_hilbert";
    aux.kind = privdex::IndexKind::kHilbert;
    aux.base_table = table;
    aux.row_count = 4 * rows_per_cell;
    if (payload_columns)
    {
        aux.columns = columns;
    }
    else
    {
        aux.columns = {{"row_id", "int32", ShareDomain::kBool, 32}};
    }

    HilbertDescriptor hd;
    hd.ordered_columns = {"x", "y"};
    hd.ordered_bin_widths = {100, 10};
    hd.ordered_domain_min = {0, 0};
    hd.hilbert_bits = 1;
    hd.row_count = 4 * rows_per_cell;
    hd.tree_len = 8;
    const int64_t c = rows_per_cell;
    hd.tree_lower = {0, 4 * c, 2 * c, 2 * c, c, c, c, c};
    hd.tree_upper = hd.tree_lower;
    hd.epsilon = 1.0;
    hd.delta = 1e-5;
    aux.descriptor = std::move(hd);
    Catalog::instance().register_auxiliary(std::move(aux));
}

/// The index path gathers only the filter column and re-applies the predicate.
void test_hilbert_index_path()
{
    register_hilbert_grid_fixture("hb_grid", 8, /*payload_columns=*/true);

    std::string err;
    auto plan = lower_sql("SELECT COUNT(*) FROM hb_grid WHERE x = 50;", err);
    REQUIRE(err.empty(), "hb_idx.no_error");
    REQUIRE(plan.is_aggregate, "hb_idx.is_agg");

    REQUIRE(plan.auxiliary_rewrites.size() == 1, "hb_idx.rewrites_count");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(rw.applied, "hb_idx.applied");
    REQUIRE(rw.kind == "hilbert", "hb_idx.kind");
    REQUIRE(rw.dim_table == "hb_grid", "hb_idx.dim_table");
    REQUIRE(rw.dim_column == "x", "hb_idx.dim_column");
    REQUIRE(rw.auxiliary_name == "idx_hb_grid_x__y_hilbert", "hb_idx.aux_name");
    REQUIRE(rw.reason == "hilbert probe touched 16 of 32 rows", "hb_idx.reason");

    REQUIRE(plan.steps.size() == 3, "hb_idx.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather, "hb_idx.s0_op");
    REQUIRE(plan.steps[0].table == "hb_grid", "hb_idx.s0_table");
    REQUIRE(plan.steps[0].gather_columns == std::vector<std::string>({"x"}),
            "hb_idx.s0_columns");
    using Windows = std::vector<std::pair<int64_t, int64_t>>;
    REQUIRE(plan.steps[0].windows == Windows({{0, 16}}), "hb_idx.s0_windows");

    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "hb_idx.s1_op");
    REQUIRE(plan.steps[1].input == "gather_filter_0", "hb_idx.s1_in");
    REQUIRE(plan.steps[1].literal == 50, "hb_idx.s1_lit");
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "hb_idx.s2_op");

    // The cells with y in bin 0 are the first and the last one on the curve.
    plan = lower_sql("SELECT COUNT(*) FROM hb_grid WHERE y = 5;", err);
    REQUIRE(err.empty(), "hb_idx.y_no_error");
    REQUIRE(plan.steps.size() == 3, "hb_idx.y_step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather, "hb_idx.y_s0_op");
    REQUIRE(plan.steps[0].windows == Windows({{0, 8}, {24, 8}}), "hb_idx.y_s0_windows");
}

/// Without the filter column in the payload, a gather goes through row ids,
/// which is capped at 128 rows: the 500 rows of the probe exceed it, and the
/// query falls back to the plain scan.
void test_hilbert_uncovered_large_window_rejected()
{
    register_hilbert_grid_fixture("hb_big", 250, /*payload_columns=*/false);

    std::string err;
    auto plan = lower_sql("SELECT COUNT(*) FROM hb_big WHERE x = 50;", err);
    REQUIRE(err.empty(), "hb_big.no_error");
    REQUIRE(plan.auxiliary_rewrites.size() == 1, "hb_big.rewrites_count");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(!rw.applied, "hb_big.not_applied");
    REQUIRE(rw.kind == "hilbert", "hb_big.kind");
    REQUIRE(rw.reason.find("row_id gather cap") != std::string::npos, "hb_big.reason");
    REQUIRE(plan.steps.size() == 3, "hb_big.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kScan, "hb_big.s0_scan");
    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "hb_big.s1_filter");
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "hb_big.s2_count");
}

void register_special_index_aux_for_synorders()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("synorders", {
        {"o_custkey",  "int32"},
        {"o_quantity", "int32"},
    });
    {
        TableEntry te;
        te.name = "synorders";
        te.role = "fact";
        te.row_count = 100;
        te.columns = {
            {"o_custkey",  "int32", ShareDomain::kBool, 32},
            {"o_quantity", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    AuxEntry aux;
    aux.name = "idx_synorders_o_custkey_special_index";
    aux.kind = privdex::IndexKind::kSpecialIndex;
    aux.base_table = "synorders";
    aux.base_column = "o_custkey";
    aux.row_count = 12;
    aux.columns = {{"row_id", "int64", ShareDomain::kBool, 64}};

    SpecialIndexDescriptor ss;
    ss.base_column = "o_custkey";
    ss.bin_width = 10;
    ss.domain_min = 0;
    ss.num_bins = 3;
    ss.bucket_offset = {0, 3, 7};
    ss.bucket_size = {4, 2, 5};
    ss.epsilon = 1.0;
    ss.delta = 1e-5;
    aux.descriptor = std::move(ss);

    cat.register_auxiliary(std::move(aux));
}

void test_special_index_index_path()
{
    register_special_index_aux_for_synorders();

    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM synorders WHERE o_custkey = 15;", err);
    REQUIRE(err.empty(), "ss_idx.no_error");
    REQUIRE(plan.is_aggregate, "ss_idx.is_agg");

    REQUIRE(plan.auxiliary_rewrites.size() == 1, "ss_idx.rewrites_count");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(rw.applied, "ss_idx.applied");
    REQUIRE(rw.kind == "special_index", "ss_idx.kind");
    REQUIRE(rw.auxiliary_name == "idx_synorders_o_custkey_special_index",
            "ss_idx.aux_name");

    REQUIRE(plan.steps.size() == 3, "ss_idx.step_count");
    REQUIRE(plan.steps[0].op == PhysicalOp::kIndexGather, "ss_idx.s0_op");
    REQUIRE(plan.steps[0].auxiliary_name
            == "idx_synorders_o_custkey_special_index", "ss_idx.s0_aux");
    REQUIRE(plan.steps[0].gather_columns.size() == 1, "ss_idx.s0_one_col");
    REQUIRE(plan.steps[0].gather_columns[0] == "o_custkey",
            "ss_idx.s0_col");
    REQUIRE(plan.steps[0].windows.size() == 1, "ss_idx.s0_one_window");
    REQUIRE(plan.steps[0].windows[0].first == 3, "ss_idx.s0_offset");
    REQUIRE(plan.steps[0].windows[0].second == 2, "ss_idx.s0_size");

    REQUIRE(plan.steps[1].op == PhysicalOp::kFilterEq, "ss_idx.s1_op");
    REQUIRE(plan.steps[1].input == "gather_filter_0", "ss_idx.s1_in");
    REQUIRE(plan.steps[2].op == PhysicalOp::kCount, "ss_idx.s2_op");
}

} // anonymous namespace

// -------------------------------------------------------------------
// Test: multiple auxiliaries on one table -> smallest window wins
// -------------------------------------------------------------------

void test_multi_aux_min_window_selection()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("mwt", {
        {"k1",  "int32"},
        {"k2",  "int32"},
    });
    {
        TableEntry te;
        te.name = "mwt";
        te.role = "fact";
        te.row_count = 100;
        te.columns = {
            {"k1",  "int32", ShareDomain::kBool, 32},
            {"k2",  "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    // Two 1-D synopses serve the same conjunctive filter. The k1 one sorts
    // FIRST by name but probes a 60-row window; the k2 one probes 5 rows.
    // Lowering must compare the probes and keep the smaller window instead
    // of following name order.
    auto register_synopsis = [&](const std::string& name,
                                 const std::string& column,
                                 int64_t offset, int64_t size)
    {
        AuxEntry aux;
        aux.name = name;
        aux.kind = privdex::IndexKind::kSpecialIndex;
        aux.base_table = "mwt";
        aux.base_column = column;
        aux.row_count = 100;
        aux.columns = {{"row_id", "int64", ShareDomain::kBool, 64}};
        SpecialIndexDescriptor ss;
        ss.base_column = column;
        ss.bin_width = 1;
        ss.domain_min = 0;
        ss.num_bins = 2;
        ss.bucket_offset = {0, offset};
        ss.bucket_size = {0, size};
        ss.epsilon = 1.0;
        ss.delta = 1e-5;
        aux.descriptor = std::move(ss);
        cat.register_auxiliary(std::move(aux));
    };
    register_synopsis("idx_mwt_a_k1", "k1", 0, 60);
    register_synopsis("idx_mwt_b_k2", "k2", 10, 5);

    std::string err;
    auto plan = lower_sql(
        "SELECT COUNT(*) FROM mwt WHERE k1 = 1 AND k2 = 1;", err);
    REQUIRE(err.empty(), "mw.no_error: " + err);

    REQUIRE(plan.auxiliary_rewrites.size() == 1, "mw.one_rewrite");
    const auto& rw = plan.auxiliary_rewrites[0];
    REQUIRE(rw.applied, "mw.applied: " + rw.reason);
    REQUIRE(rw.auxiliary_name == "idx_mwt_b_k2", "mw.min_window_wins");

    bool saw_gather = false;
    for (const auto& s : plan.steps)
    {
        if (s.op != PhysicalOp::kIndexGather) continue;
        saw_gather = true;
        REQUIRE(s.auxiliary_name == "idx_mwt_b_k2", "mw.gather_aux");
        int64_t total = 0;
        for (const auto& w : s.windows) total += w.second;
        REQUIRE(total == 5, "mw.gather_window_rows");
    }
    REQUIRE(saw_gather, "mw.has_gather");
}

// -------------------------------------------------------------------
// Test: general-relation index path (orq route)
// -------------------------------------------------------------------

/// A join on a primary key repeats the rows of that table once per match, so the
/// key is not unique in the result. A second join on it has no unique side and is
/// refused.
void test_second_join_on_a_repeated_key_rejected()
{
    std::string error;
    lower_sql_orq(
        "SELECT COUNT(*) FROM orders a, orders b, customers c "
        "WHERE a.o_customer_id = c.c_id AND b.o_customer_id = c.c_id;", error);
    REQUIRE(error.find("primary-key join side") != std::string::npos,
            "repeated_key.rejected: " + error);

    error.clear();
    lower_sql_orq(
        "SELECT COUNT(*) FROM orders o, customers c, customers d "
        "WHERE o.o_customer_id = c.c_id AND o.o_id = d.c_id;", error);
    REQUIRE(error.empty(), "two_dimensions.accepted: " + error);

    // The same with a table that is read through an index.
    register_dp_range_tree_aux_for_customers_c_id();
    error.clear();
    lower_sql_orq(
        "SELECT COUNT(*) FROM customers a, customers b, customers c "
        "WHERE a.c_nation_id = b.c_id AND c.c_nation_id = b.c_id AND a.c_id <= 1;", error);
    REQUIRE(error.find("primary-key join side") != std::string::npos,
            "repeated_key_index.rejected: " + error);
}

/// A key that the SELECT list leaves out is read as well, and a column name that
/// two tables share does not mix them up.
void test_group_key_outside_the_select_list()
{
    std::string error;
    const auto plan = lower_sql_orq(
        "SELECT COUNT(*) FROM orders, customers WHERE o_customer_id = c_id "
        "GROUP BY c_nation_id;", error);
    REQUIRE(error.empty(), "omitted_key.accepted: " + error);
    const bool has_key = std::any_of(plan.results.begin(), plan.results.end(), [](const auto& r)
                                     { return r.alias == "c_nation_id"; });
    REQUIRE(has_key, "omitted_key.in_the_result");

    const auto twice = lower_sql_orq(
        "SELECT b.c_nation_id, COUNT(*) FROM customers a, customers b "
        "WHERE a.c_nation_id = b.c_id GROUP BY a.c_nation_id, b.c_nation_id;", error);
    REQUIRE(error.empty(), "same_name_keys.accepted: " + error);
    const auto group = std::find_if(twice.steps.begin(), twice.steps.end(), [](const auto& step)
                                    { return step.op == PhysicalOp::kOrqGroupAggregate; });
    REQUIRE(group != twice.steps.end(), "same_name_keys.group_step");
    if (group == twice.steps.end()) return;
    REQUIRE(group->orqgroup_key_inputs.size() == 2
                && group->orqgroup_key_inputs[0] != group->orqgroup_key_inputs[1],
            "same_name_keys.two_columns");
}

void test_general_relation_index_path()
{
    register_dp_range_tree_aux_for_customers_c_id();

    // GROUP BY over a join forces the general-relation path (the fused
    // join-aggregate fast path only handles Aggregate directly over the
    // join). The customers scan+filter chain (c_id <= 1) must ride the
    // dp_range_tree auxiliary: bins [0, 1] prefix to window (0, 2).
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT c_nation_id, SUM(o_amount) FROM orders "
        "JOIN customers ON o_customer_id = c_id "
        "WHERE c_id <= 1 GROUP BY c_nation_id;", err);
    REQUIRE(err.empty(), "grel_idx.no_error: " + err);

    REQUIRE(plan.auxiliary_rewrites.size() == 1, "grel_idx.rewrites_count");
    if (!plan.auxiliary_rewrites.empty())
    {
        const auto& rw = plan.auxiliary_rewrites[0];
        REQUIRE(rw.applied, "grel_idx.applied");
        REQUIRE(rw.kind == "dp_range_tree", "grel_idx.kind");
        REQUIRE(rw.auxiliary_name == "idx_customers_c_id_rt",
                "grel_idx.aux_name");
    }

    const LoweredStep* gather = nullptr;
    bool saw_orq_join = false;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kIndexGather) gather = &s;
        if (s.op == PhysicalOp::kOrqJoin) saw_orq_join = true;
    }
    REQUIRE(gather != nullptr, "grel_idx.has_gather");
    REQUIRE(saw_orq_join, "grel_idx.has_orq_join");
    if (gather)
    {
        REQUIRE(gather->auxiliary_name == "idx_customers_c_id_rt",
                "grel_idx.gather_aux");
        REQUIRE(gather->windows.size() == 1, "grel_idx.one_window");
        REQUIRE(!gather->windows.empty() && gather->windows[0].first == 0
                    && gather->windows[0].second == 2,
                "grel_idx.window_bounds");
        // Live customers columns (join key + group key) ride the gather.
        bool has_c_id = false;
        bool has_c_nation = false;
        for (const auto& c : gather->gather_columns)
        {
            has_c_id |= (c == "c_id");
            has_c_nation |= (c == "c_nation_id");
        }
        REQUIRE(has_c_id && has_c_nation, "grel_idx.gather_columns");
    }
}

// -------------------------------------------------------------------
// Test: 64-bit group key demoted to a per-group MIN carry (orq route)
// -------------------------------------------------------------------

void test_single_table_group_wide_key_demoted()
{
    // c_balance is 64-bit, above the 62-bit oblivious sort key limit. c_id
    // -- the customers primary key -- is also a group key, so c_balance is
    // functionally dependent (constant within each group) and demoted to a
    // per-group MIN, which just carries the value.
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT c_id, c_balance, COUNT(*) AS cnt FROM customers "
        "GROUP BY c_id, c_balance;", err);
    REQUIRE(err.empty(), "gdem.no_error: " + err);

    const LoweredStep* g = nullptr;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kOrqGroupAggregate) g = &s;
    }
    REQUIRE(g != nullptr, "gdem.has_group");
    if (g)
    {
        REQUIRE(g->orqgroup_key_inputs.size() == 1, "gdem.one_sort_key");
        bool saw_min = false;
        bool saw_count = false;
        for (auto k : g->orqgroup_aggregate_kinds)
        {
            saw_min |= (k == privdex::PhysicalAggregateKind::kMin);
            saw_count |= (k == privdex::PhysicalAggregateKind::kCount);
        }
        REQUIRE(saw_min, "gdem.min_carry");
        REQUIRE(saw_count, "gdem.count");
    }
    REQUIRE(plan.results.size() == 3, "gdem.results");

    // Without a covering same-table primary key the wide key is rejected at
    // lowering.
    std::string err2;
    auto plan2 = lower_sql_orq(
        "SELECT c_balance, COUNT(*) FROM customers GROUP BY c_balance;",
        err2);
    REQUIRE(!err2.empty() && err2.find("62") != std::string::npos,
            "gdem.uncovered_rejected");
}

// -------------------------------------------------------------------
// Test: index-bucketed join (orq route)
// -------------------------------------------------------------------

void register_bucket_join_fixture()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("bj_dim", {
        {"d_id",  "int32"},
        {"d_cat", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj_dim";
        te.role = "dimension";
        te.row_count = 8;
        te.columns = {
            {"d_id",  "int32", ShareDomain::kBool, 32},
            {"d_cat", "int32", ShareDomain::kBool, 32},
        };
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
    }

    fe.register_table("bj_fact", {
        {"f_did", "int32"},
        {"f_val", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj_fact";
        te.role = "fact";
        te.row_count = 16;
        te.columns = {
            {"f_did", "int32", ShareDomain::kBool, 32},
            {"f_val", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    // Exact (zero-noise) one-sided trees over 8 unit bins; full base-column
    // payload so lowering's coverage rule admits window gathers.
    auto exact_tree = [](const std::vector<int64_t>& leaves)
    {
        const size_t n = leaves.size();
        std::vector<int64_t> tree(2 * n, 0);
        for (size_t i = 0; i < n; ++i) tree[n + i] = leaves[i];
        for (size_t v = n - 1; v >= 1; --v)
        {
            tree[v] = tree[2 * v] + tree[2 * v + 1];
        }
        return tree;
    };

    {
        AuxEntry aux;
        aux.name = "idx_bj_dim_d_id_rt";
        aux.kind = privdex::IndexKind::kDpRangeTree;
        aux.base_table = "bj_dim";
        aux.base_column = "d_id";
        aux.row_count = 8;
        aux.columns = {
            {"d_id",  "int32", ShareDomain::kBool, 32},
            {"d_cat", "int32", ShareDomain::kBool, 32},
        };
        DpRangeTreeDescriptor d;
        d.base_column = "d_id";
        d.bin_width = 1;
        d.domain_min = 0;
        d.num_bins = 8;
        d.tree_lower = exact_tree({1, 1, 1, 1, 1, 1, 1, 1});
        d.tree_upper = d.tree_lower;
        d.epsilon = 1.0;
        d.delta = 1e-5;
        aux.descriptor = std::move(d);
        cat.register_auxiliary(std::move(aux));
    }
    {
        AuxEntry aux;
        aux.name = "idx_bj_fact_f_did_rt";
        aux.kind = privdex::IndexKind::kDpRangeTree;
        aux.base_table = "bj_fact";
        aux.base_column = "f_did";
        aux.row_count = 16;
        aux.columns = {
            {"f_did", "int32", ShareDomain::kBool, 32},
            {"f_val", "int32", ShareDomain::kBool, 32},
        };
        DpRangeTreeDescriptor d;
        d.base_column = "f_did";
        d.bin_width = 1;
        d.domain_min = 0;
        d.num_bins = 8;
        d.tree_lower = exact_tree({2, 2, 2, 2, 2, 2, 2, 2});
        d.tree_upper = d.tree_lower;
        d.epsilon = 1.0;
        d.delta = 1e-5;
        aux.descriptor = std::move(d);
        cat.register_auxiliary(std::move(aux));
    }
}

void test_bucketed_join_lowering()
{
    register_bucket_join_fixture();

    std::string err;
    auto plan = lower_sql_orq(
        "SELECT d_cat, SUM(f_val) FROM bj_fact "
        "JOIN bj_dim ON f_did = d_id GROUP BY d_cat;", err);
    REQUIRE(err.empty(), "bjoin.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    REQUIRE(rw != nullptr, "bjoin.has_rewrite");
    if (rw)
    {
        REQUIRE(rw->applied, "bjoin.applied: " + rw->reason);
    }

    // With exact unit-bin trees the K sweep bottoms out at 8 singleton
    // buckets: 8 gathers per side, one kOrqJoin per bucket, and one concat
    // per surviving column (validity + shared key + d_cat + f_val).
    int gathers = 0;
    int joins = 0;
    int concats = 0;
    int64_t join_bound_total = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kIndexGather) ++gathers;
        if (s.op == PhysicalOp::kOrqJoin)
        {
            ++joins;
            join_bound_total += s.orqjoin_row_bound;
        }
        if (s.op == PhysicalOp::kConcatBool) ++concats;
    }
    REQUIRE(gathers == 16, "bjoin.gathers");
    REQUIRE(joins == 8, "bjoin.joins");
    REQUIRE(concats == 4, "bjoin.concats");
    REQUIRE(join_bound_total == 16, "bjoin.total_bound");

    // Every bucket join carries the PK-side bucket-range mask as its left
    // validity (windows can overlap; the mask pins each pair to one bucket).
    for (const auto& s : plan.steps)
    {
        if (s.op != PhysicalOp::kOrqJoin) continue;
        REQUIRE(!s.orqjoin_left_validity_input.empty(),
                "bjoin.pk_side_masked");
    }

    // Every gather / mask / join step carries the index of its bucket, the
    // concatenations none, and the 8 buckets yield 8 contiguous ids.
    int max_bucket = -1;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kOrqJoin || s.op == PhysicalOp::kIndexGather)
        {
            REQUIRE(s.bucket >= 0, "bjoin.bucket_steps_stamped");
        }
        if (s.op == PhysicalOp::kConcatBool)
        {
            REQUIRE(s.bucket == -1, "bjoin.concat_has_no_bucket");
        }
        max_bucket = std::max(max_bucket, s.bucket);
    }
    REQUIRE(max_bucket == 7, "bjoin.eight_distinct_buckets");
}

// -------------------------------------------------------------------
// Test: index-bucketed join over a lex_composite FK side (IDX3)
// -------------------------------------------------------------------

void register_lex_bucket_join_fixture()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("bj2_dim", {
        {"d2_id",  "int32"},
        {"d2_cat", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj2_dim";
        te.role = "dimension";
        te.row_count = 8;
        te.columns = {
            {"d2_id",  "int32", ShareDomain::kBool, 32},
            {"d2_cat", "int32", ShareDomain::kBool, 32},
        };
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
    }

    fe.register_table("bj2_fact", {
        {"f2_did", "int32"},
        {"f2_val", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj2_fact";
        te.role = "fact";
        te.row_count = 16;
        te.columns = {
            {"f2_did", "int32", ShareDomain::kBool, 32},
            {"f2_val", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    auto exact_tree = [](const std::vector<int64_t>& leaves)
    {
        const size_t n = leaves.size();
        std::vector<int64_t> tree(2 * n, 0);
        for (size_t i = 0; i < n; ++i) tree[n + i] = leaves[i];
        for (size_t v = n - 1; v >= 1; --v)
        {
            tree[v] = tree[2 * v] + tree[2 * v + 1];
        }
        return tree;
    };

    // PK side: plain dp_range_tree on d2_id, one row per unit bin.
    {
        AuxEntry aux;
        aux.name = "idx_bj2_dim_d2_id_rt";
        aux.kind = privdex::IndexKind::kDpRangeTree;
        aux.base_table = "bj2_dim";
        aux.base_column = "d2_id";
        aux.row_count = 8;
        aux.columns = {
            {"d2_id",  "int32", ShareDomain::kBool, 32},
            {"d2_cat", "int32", ShareDomain::kBool, 32},
        };
        DpRangeTreeDescriptor d;
        d.base_column = "d2_id";
        d.bin_width = 1;
        d.domain_min = 0;
        d.num_bins = 8;
        d.tree_lower = exact_tree({1, 1, 1, 1, 1, 1, 1, 1});
        d.tree_upper = d.tree_lower;
        d.epsilon = 1.0;
        d.delta = 1e-5;
        aux.descriptor = std::move(d);
        cat.register_auxiliary(std::move(aux));
    }

    // FK side: lex_composite leading on the join key f2_did (8 unit bins),
    // trailing f2_val (4 unit bins, padded to 8 on the power-of-two grid).
    // 16 rows in lex payload order: did k carries vals k % 4 and (k + 1) % 4,
    // so leaf(k * 8 + v) = 1 for exactly those two cells per k. Zero-noise
    // trees keep every window exact.
    {
        AuxEntry aux;
        aux.name = "idx_bj2_fact_f2_did__f2_val_lex_composite";
        aux.kind = privdex::IndexKind::kLexComposite;
        aux.base_table = "bj2_fact";
        // base_column intentionally empty: columns live in the descriptor.
        aux.row_count = 16;
        aux.columns = {
            {"f2_did", "int32", ShareDomain::kBool, 32},
            {"f2_val", "int32", ShareDomain::kBool, 32},
        };
        std::vector<int64_t> leaves(64, 0);
        for (int64_t k = 0; k < 8; ++k)
        {
            leaves[static_cast<size_t>(k * 8 + (k % 4))] += 1;
            leaves[static_cast<size_t>(k * 8 + ((k + 1) % 4))] += 1;
        }
        privdex::HilbertDescriptor h;
        h.ordered_columns = {"f2_did", "f2_val"};
        h.ordered_bin_widths = {1, 1};
        h.ordered_domain_min = {0, 0};
        h.hilbert_bits = 3;                    // 8 bins/dim, cells = 64
        h.linearization = privdex::HilbertLinearization::kLex;
        h.row_count = 16;
        h.tree_len = 128;
        h.tree_lower = exact_tree(leaves);
        h.tree_upper = h.tree_lower;
        h.epsilon = 1.0;
        h.delta = 1e-5;
        aux.descriptor = std::move(h);
        cat.register_auxiliary(std::move(aux));
    }
}

void test_lex_bucketed_join_lowering()
{
    register_lex_bucket_join_fixture();

    std::string err;
    auto plan = lower_sql_orq(
        "SELECT d2_cat, SUM(f2_val) FROM bj2_fact "
        "JOIN bj2_dim ON f2_did = d2_id GROUP BY d2_cat;", err);
    REQUIRE(err.empty(), "lexbj.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    REQUIRE(rw != nullptr, "lexbj.has_rewrite");
    if (rw)
    {
        REQUIRE(rw->applied, "lexbj.applied: " + rw->reason);
        REQUIRE(rw->auxiliary_name.find("lex_composite") != std::string::npos,
                "lexbj.uses_lex_aux: " + rw->auxiliary_name);
    }

    // Exact unit-bin trees on both sides: the K sweep bottoms out at 8
    // singleton buckets, each one contiguous lex window on the FK side.
    int gathers = 0;
    int joins = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kIndexGather) ++gathers;
        if (s.op == PhysicalOp::kOrqJoin) ++joins;
    }
    REQUIRE(gathers == 16, "lexbj.gathers");
    REQUIRE(joins == 8, "lexbj.joins");
    for (const auto& s : plan.steps)
    {
        if (s.op != PhysicalOp::kOrqJoin) continue;
        REQUIRE(!s.orqjoin_left_validity_input.empty(),
                "lexbj.pk_side_masked");
    }
}

// A trailing-column filter on the FK side tightens each bucket's lex window
// (the K x F sub-box): f2_val = 0 leaves one row for did in {0, 3, 4, 7} and
// none elsewhere, so only those four buckets survive.
void test_lex_bucketed_join_trailing_filter()
{
    // Fixture registered by test_lex_bucketed_join_lowering.
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT d2_cat, SUM(f2_val) FROM bj2_fact "
        "JOIN bj2_dim ON f2_did = d2_id WHERE f2_val = 0 "
        "GROUP BY d2_cat;", err);
    REQUIRE(err.empty(), "lexbjf.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    REQUIRE(rw != nullptr, "lexbjf.has_rewrite");
    if (rw)
    {
        REQUIRE(rw->applied, "lexbjf.applied: " + rw->reason);
    }

    int joins = 0;
    int gathers = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kOrqJoin) ++joins;
        if (s.op == PhysicalOp::kIndexGather) ++gathers;
    }
    REQUIRE(joins == 4, "lexbjf.only_surviving_buckets");
    REQUIRE(gathers == 8, "lexbjf.gathers");
}

// Test: index-bucketed join over a hilbert FK side (IDX2). Same shape and rows
// as the lex fixture; only the linearization differs. The property under test:
// a hilbert FK side reaches the bucket-join planner and the cost gate.
void register_hilbert_bucket_join_fixture()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("bj3_dim", {
        {"d3_id",  "int32"},
        {"d3_cat", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj3_dim";
        te.role = "dimension";
        te.row_count = 8;
        te.columns = {
            {"d3_id",  "int32", ShareDomain::kBool, 32},
            {"d3_cat", "int32", ShareDomain::kBool, 32},
        };
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
    }

    fe.register_table("bj3_fact", {
        {"f3_did", "int32"},
        {"f3_val", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj3_fact";
        te.role = "fact";
        te.row_count = 16;
        te.columns = {
            {"f3_did", "int32", ShareDomain::kBool, 32},
            {"f3_val", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    auto exact_tree = [](const std::vector<int64_t>& leaves)
    {
        const size_t n = leaves.size();
        std::vector<int64_t> tree(2 * n, 0);
        for (size_t i = 0; i < n; ++i) tree[n + i] = leaves[i];
        for (size_t v = n - 1; v >= 1; --v)
        {
            tree[v] = tree[2 * v] + tree[2 * v + 1];
        }
        return tree;
    };

    // PK side: plain dp_range_tree on d3_id, one row per unit bin.
    {
        AuxEntry aux;
        aux.name = "idx_bj3_dim_d3_id_rt";
        aux.kind = privdex::IndexKind::kDpRangeTree;
        aux.base_table = "bj3_dim";
        aux.base_column = "d3_id";
        aux.row_count = 8;
        aux.columns = {
            {"d3_id",  "int32", ShareDomain::kBool, 32},
            {"d3_cat", "int32", ShareDomain::kBool, 32},
        };
        DpRangeTreeDescriptor d;
        d.base_column = "d3_id";
        d.bin_width = 1;
        d.domain_min = 0;
        d.num_bins = 8;
        d.tree_lower = exact_tree({1, 1, 1, 1, 1, 1, 1, 1});
        d.tree_upper = d.tree_lower;
        d.epsilon = 1.0;
        d.delta = 1e-5;
        aux.descriptor = std::move(d);
        cat.register_auxiliary(std::move(aux));
    }

    // FK side: hilbert over the join key f3_did (dim 0) x f3_val. Same 16 rows
    // as the lex fixture (did k carries vals k % 4 and (k + 1) % 4) but each row
    // sits at the Hilbert rank of (k, v), not the lex rank k * 8 + v -- so a
    // K-bucket is scattered instead of contiguous.
    {
        AuxEntry aux;
        aux.name = "idx_bj3_fact_f3_did__f3_val_hilbert";
        aux.kind = privdex::IndexKind::kHilbert;
        aux.base_table = "bj3_fact";
        aux.row_count = 16;
        aux.columns = {
            {"f3_did", "int32", ShareDomain::kBool, 32},
            {"f3_val", "int32", ShareDomain::kBool, 32},
        };
        std::vector<int64_t> leaves(64, 0);
        for (int64_t k = 0; k < 8; ++k)
        {
            const std::vector<uint64_t> c0 = {
                static_cast<uint64_t>(k), static_cast<uint64_t>(k % 4)};
            const std::vector<uint64_t> c1 = {
                static_cast<uint64_t>(k), static_cast<uint64_t>((k + 1) % 4)};
            leaves[privdex::hilbert_encode(3, c0)] += 1;
            leaves[privdex::hilbert_encode(3, c1)] += 1;
        }
        privdex::HilbertDescriptor h;
        h.ordered_columns = {"f3_did", "f3_val"};
        h.ordered_bin_widths = {1, 1};
        h.ordered_domain_min = {0, 0};
        h.hilbert_bits = 3;                    // 8 bins/dim, cells = 64
        h.linearization = privdex::HilbertLinearization::kHilbert;
        h.row_count = 16;
        h.tree_len = 128;
        h.tree_lower = exact_tree(leaves);
        h.tree_upper = h.tree_lower;
        h.epsilon = 1.0;
        h.delta = 1e-5;
        aux.descriptor = std::move(h);
        cat.register_auxiliary(std::move(aux));
    }
}

void test_hilbert_bucketed_join_reaches_planner()
{
    register_hilbert_bucket_join_fixture();

    std::string err;
    auto plan = lower_sql_orq(
        "SELECT d3_cat, SUM(f3_val) FROM bj3_fact "
        "JOIN bj3_dim ON f3_did = d3_id GROUP BY d3_cat;", err);
    REQUIRE(err.empty(), "hilbj.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    // Contract under test: a hilbert FK side produces a bucket_join rewrite
    // entry (reaches resolve_bucket_join_side and the cost gate). The gate
    // decides by price, so the test checks the entry and its index, not the
    // decision.
    REQUIRE(rw != nullptr, "hilbj.reaches_planner");
    if (rw)
    {
        REQUIRE(rw->auxiliary_name.find("hilbert") != std::string::npos,
                "hilbj.uses_hilbert_aux: " + rw->auxiliary_name);
    }
}

// An OR unit lowers as a SecFilterTree. It must not reject the bucketed
// rewrite: it rides along as a residual mask: no window contraction, replayed obliviously
// after each per-bucket gather (Q12's `l_shipmode IN (...)` shape).
void test_bucketed_join_or_residual_mask()
{
    // Fixture registered by test_bucketed_join_lowering.
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT d_cat, SUM(f_val) FROM bj_fact "
        "JOIN bj_dim ON f_did = d_id "
        "WHERE (f_val = 1 OR f_val = 3) GROUP BY d_cat;", err);
    REQUIRE(err.empty(), "bjor.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    REQUIRE(rw != nullptr, "bjor.has_rewrite");
    if (rw)
    {
        REQUIRE(rw->applied, "bjor.applied: " + rw->reason);
    }

    // The OR replays once per bucket on the FK side: exactly one kMaskOr
    // combine per bucket join, regardless of the K the sweep picks.
    int joins = 0;
    int or_masks = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kOrqJoin) ++joins;
        if (s.op == PhysicalOp::kMaskOr) ++or_masks;
    }
    REQUIRE(joins >= 1, "bjor.bucketed");
    REQUIRE(or_masks == joins, "bjor.residual_or_per_bucket");
}

// Grouped-IN build side (Q18's shape) over a table with a join-key-sorted
// auxiliary: the subquery grouping reads the FULL auxiliary payload window
// (publicly sorted by the group key) and skips the group's oblivious sort.
void test_grouped_in_reads_sorted_aux()
{
    // Fixture registered by test_bucketed_join_lowering: bj_fact carries
    // idx_bj_fact_f_did_rt (dp_range_tree on f_did, payload f_did + f_val).
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT COUNT(*) FROM bj_dim WHERE d_id IN "
        "(SELECT f_did FROM bj_fact GROUP BY f_did HAVING SUM(f_val) > 1);",
        err);
    REQUIRE(err.empty(), "sga.no_error: " + err);

    const privdex::LoweredStep* gather = nullptr;
    const privdex::LoweredStep* group = nullptr;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kIndexGather
            && s.auxiliary_name == "idx_bj_fact_f_did_rt")
        {
            gather = &s;
        }
        if (s.op == PhysicalOp::kOrqGroupAggregate && group == nullptr)
        {
            group = &s;
        }
    }
    REQUIRE(gather != nullptr, "sga.reads_aux_payload");
    if (gather)
    {
        REQUIRE(gather->windows.size() == 1
                    && gather->windows[0].first == 0
                    && gather->windows[0].second == 16,
                "sga.full_window");
    }
    REQUIRE(group != nullptr, "sga.has_group");
    if (group)
    {
        REQUIRE(group->orqgroup_input_presorted, "sga.presorted");
        REQUIRE(group->orqgroup_validity_input.empty(), "sga.no_validity");
    }
}

// With three tables the chain is left-deep and the bucket join is its first join.
// The IR builder roots the chain at the edge whose endpoints both
// carry join-key-sorted auxiliaries (Q3's shape: the un-indexed table joins
// above the bucketable pair, not below it).
void test_multiway_join_roots_at_bucketable_edge()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();
    fe.register_table("bj_ext", {
        {"e_id",  "int32"},
        {"e_tag", "int32"},
    });
    {
        TableEntry te;
        te.name = "bj_ext";
        te.role = "dimension";
        te.row_count = 4;
        te.columns = {
            {"e_id",  "int32", ShareDomain::kBool, 32},
            {"e_tag", "int32", ShareDomain::kBool, 32},
        };
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
    }

    // FROM order puts the un-indexed bj_ext edge first. build_ir roots the chain at
    // the indexed edge only when that join order is no more expensive on public
    // row bounds, f(n) = n log2 n: here natural f(4+8) + f(8+16) = 153.1 <
    // rooted f(16+8) + f(16+4) = 196.5, so the natural order is kept and no
    // bucket site exists.
    // test_flat_multiway_reroot_parity covers the shape where the guard admits
    // the reroot (fact rows <= dim rows) and the bucket join fires.
    std::string err;
    auto plan = lower_sql_orq(
        "SELECT e_tag, SUM(f_val) FROM bj_ext, bj_dim, bj_fact "
        "WHERE d_cat = e_id AND f_did = d_id GROUP BY e_tag;", err);
    REQUIRE(err.empty(), "bj3.no_error: " + err);

    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") rw = &e;
    }
    REQUIRE(rw == nullptr, "bj3.guard_keeps_natural_order_no_bucket_site");

    int joins = 0;
    int gathers = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == PhysicalOp::kOrqJoin) ++joins;
        if (s.op == PhysicalOp::kIndexGather) ++gathers;
    }
    REQUIRE(joins == 2 && gathers == 0, "bj3.two_plain_orq_joins");
}

// -------------------------------------------------------------------
// A flat (special_index) index on the join key is a bucket-join side
// -------------------------------------------------------------------

/// Two tables `<prefix>_dim` (PK k, 8 rows, one per key 0..7, plus cat) and
/// `<prefix>_fact` (fk, 16 rows, two per key, plus val), each with a
/// full-payload index on its join key of kind `dim_kind` / `fact_kind`:
/// dp_range_tree (exact unit-bin trees) or special_index (exact per-bin
/// windows), bin width `fact_bin` on the fact side. Deployed-style
/// descriptors (no expectation mode).
void register_kind_bucket_fixture(const std::string& p, privdex::IndexKind dim_kind,
                                  privdex::IndexKind fact_kind, int64_t fact_bin = 1,
                                  int64_t fact_per_key = 2)
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();
    const std::string dim = p + "_dim";
    const std::string fact = p + "_fact";
    fe.register_table(dim, {{p + "_k", "int32"}, {p + "_cat", "int32"}});
    fe.register_table(fact, {{p + "_fk", "int32"}, {p + "_val", "int32"}});
    {
        TableEntry te;
        te.name = dim;
        te.role = "dimension";
        te.row_count = 8;
        te.columns = {{p + "_k", "int32", ShareDomain::kBool, 32},
                      {p + "_cat", "int32", ShareDomain::kBool, 32}};
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
    }
    {
        TableEntry te;
        te.name = fact;
        te.role = "fact";
        te.row_count = 8 * fact_per_key;
        te.columns = {{p + "_fk", "int32", ShareDomain::kBool, 32},
                      {p + "_val", "int32", ShareDomain::kBool, 32}};
        cat.register_table(std::move(te));
    }
    auto exact_tree = [](const std::vector<int64_t>& leaves)
    {
        const size_t n = leaves.size();
        std::vector<int64_t> tree(2 * n, 0);
        for (size_t i = 0; i < n; ++i) tree[n + i] = leaves[i];
        for (size_t v = n - 1; v >= 1; --v) tree[v] = tree[2 * v] + tree[2 * v + 1];
        return tree;
    };
    auto add = [&](const std::string& table, const std::string& col, const std::string& other,
                   privdex::IndexKind kind, int64_t rows, int64_t per_key, int64_t bin)
    {
        AuxEntry aux;
        aux.name = "idx_" + table + "_" + col;
        aux.kind = kind;
        aux.base_table = table;
        aux.base_column = col;
        aux.row_count = rows;
        aux.columns = {{col, "int32", ShareDomain::kBool, 32},
                       {other, "int32", ShareDomain::kBool, 32}};
        if (kind == privdex::IndexKind::kDpRangeTree)
        {
            DpRangeTreeDescriptor d;
            d.base_column = col;
            d.bin_width = 1;
            d.domain_min = 0;
            d.num_bins = 8;
            d.tree_lower = exact_tree(std::vector<int64_t>(8, per_key));
            d.tree_upper = d.tree_lower;
            d.epsilon = 1.0;
            d.delta = 1e-5;
            aux.descriptor = std::move(d);
        }
        else
        {
            SpecialIndexDescriptor d;
            d.base_column = col;
            d.bin_width = bin;
            d.domain_min = 0;
            d.num_bins = 8 / bin;
            for (int64_t i = 0; i < d.num_bins; ++i)
            {
                d.bucket_offset.push_back(i * per_key * bin);
                d.bucket_size.push_back(per_key * bin);
            }
            d.epsilon = 1.0;
            d.delta = 1e-5;
            aux.descriptor = std::move(d);
        }
        cat.register_auxiliary(std::move(aux));
    };
    add(dim, p + "_k", p + "_cat", dim_kind, 8, 1, 1);
    add(fact, p + "_fk", p + "_val", fact_kind, 8 * fact_per_key, fact_per_key, fact_bin);
}

struct BucketShape
{
    const privdex::AuxiliaryRewriteEntry* rw = nullptr;
    int joins = 0;
    int gathers = 0;
    int masked_joins = 0;
    int max_bucket = -1;
};

BucketShape bucket_shape(const LoweredPlan& plan)
{
    BucketShape s;
    for (const auto& e : plan.auxiliary_rewrites)
    {
        if (e.kind == "bucket_join") s.rw = &e;
    }
    for (const auto& st : plan.steps)
    {
        if (st.op == PhysicalOp::kOrqJoin)
        {
            ++s.joins;
            if (!st.orqjoin_left_validity_input.empty()) ++s.masked_joins;
        }
        if (st.op == PhysicalOp::kIndexGather) ++s.gathers;
        s.max_bucket = std::max(s.max_bucket, st.bucket);
    }
    return s;
}

std::string kind_bucket_sql(const std::string& p)
{
    return "SELECT " + p + "_cat, SUM(" + p + "_val) FROM " + p + "_fact JOIN " + p + "_dim ON "
           + p + "_fk = " + p + "_k GROUP BY " + p + "_cat;";
}

void test_flat_bucketed_join_lowering()
{
    using privdex::IndexKind;
    // flat + flat, flat PK + dp_range_tree FK, dp_range_tree PK + flat FK:
    // each must bucket exactly like the dp_range_tree pair (8 singleton
    // buckets on these exact unit-bin windows), PK side masked.
    const std::vector<std::tuple<std::string, IndexKind, IndexKind>> kinds = {
        {"fbja", IndexKind::kSpecialIndex, IndexKind::kSpecialIndex},
        {"fbjb", IndexKind::kSpecialIndex, IndexKind::kDpRangeTree},
        {"fbjc", IndexKind::kDpRangeTree, IndexKind::kSpecialIndex},
        {"fbjd", IndexKind::kDpRangeTree, IndexKind::kDpRangeTree},
    };
    for (const auto& [p, dk, fkk] : kinds)
    {
        register_kind_bucket_fixture(p, dk, fkk);
        std::string err;
        const auto plan = lower_sql_orq(kind_bucket_sql(p), err);
        REQUIRE(err.empty(), p + ".no_error: " + err);
        const BucketShape s = bucket_shape(plan);
        REQUIRE(s.rw != nullptr && s.rw->applied,
                p + ".flat side bucket-joins: " + (s.rw ? s.rw->reason : std::string("no entry")));
        REQUIRE(s.joins == 8 && s.gathers == 16 && s.masked_joins == 8 && s.max_bucket == 7,
                p + ".8 singleton buckets, PK side masked, contiguous bucket ids");
    }
}

// A flat leading bin coarser than the bucket width makes the member
// infeasible, exactly as a dp_range_tree bin does.
void test_flat_leading_bin_restriction()
{
    using privdex::IndexKind;
    register_kind_bucket_fixture("fbje", IndexKind::kDpRangeTree, IndexKind::kSpecialIndex, 4);
    std::string err;
    {
        privdex::BucketFamilyMemberScope k4({4});
        const auto plan = lower_sql_orq(kind_bucket_sql("fbje"), err);
        const BucketShape s = bucket_shape(plan);
        REQUIRE(!privdex::last_bucket_family_lowering().member_runnable,
                "fbje.K4 (bucket width 2) is finer than the flat bin (4)");
        REQUIRE(s.rw != nullptr && s.rw->reason.find("finer than a leading bin") != std::string::npos,
                "fbje.K4 reason names the leading-bin rule");
    }
    {
        privdex::BucketFamilyMemberScope k2({2});
        const auto plan = lower_sql_orq(kind_bucket_sql("fbje"), err);
        const BucketShape s = bucket_shape(plan);
        REQUIRE(privdex::last_bucket_family_lowering().member_runnable && s.rw != nullptr
                    && s.rw->applied && s.joins == 2,
                "fbje.K2 (bucket width 4) runs with 2 buckets");
    }
}

// A flat index on a filter column opens no bucket-join site; a bucket join needs
// indexes led by the join key.
void test_flat_filter_column_is_no_bucket_side()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();
    fe.register_table("fbjg_dim", {{"g_k", "int32"}, {"g_cat", "int32"}});
    fe.register_table("fbjg_fact", {{"g_fk", "int32"}, {"g_val", "int32"}});
    for (const auto& [name, k, o, rows] :
         std::vector<std::tuple<std::string, std::string, std::string, int64_t>>{
             {"fbjg_dim", "g_k", "g_cat", 8}, {"fbjg_fact", "g_fk", "g_val", 16}})
    {
        TableEntry te;
        te.name = name;
        te.role = rows == 8 ? "dimension" : "fact";
        te.row_count = rows;
        te.columns = {{k, "int32", ShareDomain::kBool, 32}, {o, "int32", ShareDomain::kBool, 32}};
        te.columns[0].is_primary_key = rows == 8;
        cat.register_table(std::move(te));
    }
    {
        // Full-payload join-key index on the PK side: the pair is bucketable
        // except for the fact side, whose only index is on a FILTER column.
        AuxEntry pk;
        pk.name = "idx_fbjg_dim_g_k_rt";
        pk.kind = privdex::IndexKind::kDpRangeTree;
        pk.base_table = "fbjg_dim";
        pk.base_column = "g_k";
        pk.row_count = 8;
        pk.columns = {{"g_k", "int32", ShareDomain::kBool, 32}, {"g_cat", "int32", ShareDomain::kBool, 32}};
        DpRangeTreeDescriptor d;
        d.base_column = "g_k";
        d.bin_width = 1;
        d.domain_min = 0;
        d.num_bins = 8;
        d.tree_lower = std::vector<int64_t>(16, 0);
        for (size_t i = 8; i < 16; ++i) d.tree_lower[i] = 1;
        for (size_t v = 7; v >= 1; --v) d.tree_lower[v] = d.tree_lower[2 * v] + d.tree_lower[2 * v + 1];
        d.tree_upper = d.tree_lower;
        d.epsilon = 1.0;
        d.delta = 1e-5;
        pk.descriptor = std::move(d);
        cat.register_auxiliary(std::move(pk));
    }
    AuxEntry aux;
    aux.name = "idx_fbjg_fact_g_val_special";
    aux.kind = privdex::IndexKind::kSpecialIndex;
    aux.base_table = "fbjg_fact";
    aux.base_column = "g_val";
    aux.row_count = 16;
    aux.columns = {{"g_fk", "int32", ShareDomain::kBool, 32}, {"g_val", "int32", ShareDomain::kBool, 32}};
    SpecialIndexDescriptor d;
    d.base_column = "g_val";
    d.bin_width = 1;
    d.domain_min = 0;
    d.num_bins = 8;
    for (int64_t i = 0; i < 8; ++i)
    {
        d.bucket_offset.push_back(2 * i);
        d.bucket_size.push_back(2);
    }
    d.epsilon = 1.0;
    d.delta = 1e-5;
    aux.descriptor = std::move(d);
    cat.register_auxiliary(std::move(aux));

    std::string err;
    const auto plan = lower_sql_orq(
        "SELECT g_cat, SUM(g_val) FROM fbjg_fact JOIN fbjg_dim ON g_fk = g_k "
        "WHERE g_val < 3 GROUP BY g_cat;", err);
    REQUIRE(err.empty(), "fbjg.no_error: " + err);
    REQUIRE(bucket_shape(plan).rw == nullptr && privdex::last_bucket_family_lowering().sites == 0,
            "fbjg.a filter-column flat opens no bucket-join site");
}

// Multi-way rerooting treats a flat join-key index like a dp_range_tree one.
// FROM puts the un-indexed ext table first, so the fact-dim pair buckets only
// if build_ir reroots at its edge; with fact rows <= dim rows the reroot cost
// guard admits that (bj3's 16-row fact does not), so with either kind the
// plan must be 8 bucket joins (pinned K=8) plus the top join to ext.
void test_flat_multiway_reroot_parity()
{
    using privdex::IndexKind;
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();
    std::vector<BucketShape> shapes;
    for (const auto& [p, kind] : std::vector<std::pair<std::string, IndexKind>>{
             {"fbjh", IndexKind::kDpRangeTree}, {"fbji", IndexKind::kSpecialIndex}})
    {
        register_kind_bucket_fixture(p, kind, kind, 1, 1);
        fe.register_table(p + "_ext", {{p + "_e", "int32"}, {p + "_tag", "int32"}});
        TableEntry te;
        te.name = p + "_ext";
        te.role = "dimension";
        te.row_count = 4;
        te.columns = {{p + "_e", "int32", ShareDomain::kBool, 32},
                      {p + "_tag", "int32", ShareDomain::kBool, 32}};
        te.columns[0].is_primary_key = true;
        cat.register_table(std::move(te));
        std::string err;
        privdex::BucketFamilyMemberScope k8({8});
        const auto plan = lower_sql_orq(
            "SELECT " + p + "_tag, SUM(" + p + "_val) FROM " + p + "_ext, " + p + "_dim, " + p
                + "_fact WHERE " + p + "_cat = " + p + "_e AND " + p + "_fk = " + p + "_k GROUP BY "
                + p + "_tag;", err);
        REQUIRE(err.empty(), p + ".multiway no_error: " + err);
        const BucketShape s = bucket_shape(plan);
        REQUIRE(s.rw != nullptr && s.rw->applied && s.joins == 9 && s.gathers == 16,
                p + ".multiway reroots at the indexed edge: 8 bucket joins + the top join");
        shapes.push_back(s);
    }
    REQUIRE(shapes[0].joins == shapes[1].joins && shapes[0].gathers == shapes[1].gathers,
            "multiway: flat and dp_range_tree join-key indexes reroot and lower alike");
}

// -------------------------------------------------------------------
// Test: the degree-compaction gate is a price comparison
// -------------------------------------------------------------------

int count_steps(const LoweredPlan& plan, PhysicalOp op)
{
    int n = 0;
    for (const auto& s : plan.steps)
    {
        if (s.op == op) ++n;
    }
    return n;
}

/// FK-FK SUM fixture: neither join key is a primary key, so the query takes
/// the degree-pushdown route and the counts side (dc_s) is a candidate for
/// bounded compaction to its key's declared domain width (4).
void register_degree_compact_fixture()
{
    auto& fe = SqlFrontend::instance();
    auto& cat = Catalog::instance();

    fe.register_table("dc_m", {
        {"m_key", "int32"},
        {"m_val", "int32"},
    });
    {
        TableEntry te;
        te.name = "dc_m";
        te.role = "fact";
        te.row_count = 10;
        te.columns = {
            {"m_key", "int32", ShareDomain::kBool, 32, 0, 3},
            {"m_val", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }

    fe.register_table("dc_s", {
        {"s_key",  "int32"},
        {"s_flag", "int32"},
    });
    {
        TableEntry te;
        te.name = "dc_s";
        te.role = "fact";
        te.row_count = 100;
        te.columns = {
            {"s_key",  "int32", ShareDomain::kBool, 32, 0, 3},
            {"s_flag", "int32", ShareDomain::kBool, 32, 0, 7},
        };
        cat.register_table(std::move(te));
    }

    // Third star member (no filter, 100 rows): makes the query a >= 3-leaf
    // shared-key FK-FK star, which takes the multi-sibling route.
    fe.register_table("dc_t", {
        {"t_key", "int32"},
        {"t_val", "int32"},
    });
    {
        TableEntry te;
        te.name = "dc_t";
        te.role = "fact";
        te.row_count = 100;
        te.columns = {
            {"t_key", "int32", ShareDomain::kBool, 32, 0, 3},
            {"t_val", "int32", ShareDomain::kBool, 32},
        };
        cat.register_table(std::move(te));
    }
}

/// (Re)register the dc_s filter index with every probe pinned to `rows`
/// rows, the hook the sensitivity computation uses; here it
/// stands in for "the filter matched `rows` rows".
void set_degree_compact_window(int64_t rows)
{
    auto& cat = Catalog::instance();
    const std::string name = "idx_dc_s_s_flag_rt";
    cat.unregister_auxiliary(name);

    auto exact_tree = [](const std::vector<int64_t>& leaves)
    {
        const size_t n = leaves.size();
        std::vector<int64_t> tree(2 * n, 0);
        for (size_t i = 0; i < n; ++i) tree[n + i] = leaves[i];
        for (size_t v = n - 1; v >= 1; --v)
        {
            tree[v] = tree[2 * v] + tree[2 * v + 1];
        }
        return tree;
    };

    AuxEntry aux;
    aux.name = name;
    aux.kind = privdex::IndexKind::kDpRangeTree;
    aux.base_table = "dc_s";
    aux.base_column = "s_flag";
    aux.row_count = 100;
    aux.columns = {
        {"s_key",  "int32", ShareDomain::kBool, 32},
        {"s_flag", "int32", ShareDomain::kBool, 32},
    };
    DpRangeTreeDescriptor d;
    d.base_column = "s_flag";
    d.bin_width = 1;
    d.domain_min = 0;
    d.num_bins = 8;
    d.tree_lower = exact_tree({12, 12, 12, 12, 13, 13, 13, 13});
    d.tree_upper = d.tree_lower;
    d.epsilon = 1.0;
    d.delta = 1e-5;
    d.forced_window_rows = rows;
    aux.descriptor = std::move(d);
    cat.register_auxiliary(std::move(aux));
}

void test_degree_compact_gate_is_price_comparison()
{
    register_degree_compact_fixture();
    // Unit constants so the two shapes price as keep = sort(w + 10) and
    // compact = w + sort(4 + 10) = w + 53.30 (sort(n) = n log2 n).
    privdex::set_bucket_join_sort_cost_ratio(1.0);
    privdex::set_degree_compact_cost_ratio(1.0);
    const std::string sql =
        "SELECT SUM(m_val) FROM dc_m JOIN dc_s ON m_key = s_key "
        "WHERE s_flag < 5;";

    // w = 4: keep 53.30 < compact 57.30 -> no compaction.
    set_degree_compact_window(4);
    std::string err;
    auto plan = lower_sql_orq(sql, err);
    REQUIRE(err.empty(), "dcg.no_error_w4: " + err);
    REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 0, "dcg.w4_keeps");

    // w = 6: keep 64.00 > compact 59.30 -> compaction. The price gate compacts
    // as soon as the compacted shape is cheaper.
    set_degree_compact_window(6);
    plan = lower_sql_orq(sql, err);
    REQUIRE(err.empty(), "dcg.no_error_w6: " + err);
    REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 1,
            "dcg.w6_compacts");
    for (const auto& s : plan.steps)
    {
        if (s.op != PhysicalOp::kOrqCompact) continue;
        REQUIRE(s.orqcompact_limit == 4, "dcg.limit_is_domain_width");
    }
    REQUIRE(privdex::lowered_plan_dump(plan).find("] OrqCompact -> degcompact_v_")
                != std::string::npos,
            "dcg.dump_names_the_step");

    // The sensitivity helper prices the un-compacted branch by holding the
    // gate on it.
    {
        privdex::PlannerForceScope no_compact(
            privdex::PlannerForceScope::Flag::kSuppressDegreeCompact, true);
        plan = lower_sql_orq(sql, err);
        REQUIRE(err.empty(), "dcg.no_error_suppressed: " + err);
        REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 0,
                "dcg.suppressed_branch_keeps");
    }
    plan = lower_sql_orq(sql, err);
    REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 1,
            "dcg.scope_restores_gate");

    // Multi-sibling route (3-leaf star): each sibling is gated on its own.
    // dc_t has no filter, so its side is the full 100 rows against the
    // 10-row running measure: keep = sort(110) = 745.9 > compact = 100 +
    // sort(14) = 153.3 -> compacts regardless of dc_s's window; dc_s follows
    // the same keep/compact split as above.
    const std::string sql3 =
        "SELECT SUM(m_val) FROM dc_m JOIN dc_s ON m_key = s_key "
        "JOIN dc_t ON s_key = t_key WHERE s_flag < 5;";
    set_degree_compact_window(4);
    plan = lower_sql_orq(sql3, err);
    REQUIRE(err.empty(), "dcg.ms_no_error_w4: " + err);
    REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 1,
            "dcg.ms_w4_only_dc_t_compacts");
    set_degree_compact_window(6);
    plan = lower_sql_orq(sql3, err);
    REQUIRE(err.empty(), "dcg.ms_no_error_w6: " + err);
    REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 2,
            "dcg.ms_w6_both_compact");
    {
        privdex::PlannerForceScope no_compact(
            privdex::PlannerForceScope::Flag::kSuppressDegreeCompact, true);
        plan = lower_sql_orq(sql3, err);
        REQUIRE(err.empty(), "dcg.ms_no_error_suppressed: " + err);
        REQUIRE(count_steps(plan, PhysicalOp::kOrqCompact) == 0,
                "dcg.ms_suppressed");
    }

    // Restore the compiled defaults (lowering.cpp kDefaultSortCostRatio /
    // kDefaultCompactCostRatio) so later tests price with them.
    privdex::set_bucket_join_sort_cost_ratio(4.3);
    privdex::set_degree_compact_cost_ratio(41.0);
}

int main()
{
    register_fixture_tables();

    test_count_star();
    test_count_eq();
    test_count_less();
    test_count_column();
    test_count_column_filtered();
    test_sum();
    test_sum_filtered_eq();
    test_sum_filtered_less();
    test_projection();
    test_dump();
    test_basic_count_star();
    test_basic_count_eq();
    // WHERE contract (before any auxiliary is registered on customers / orders).
    test_or_where_scalar_aggregate_masked();
    test_or_where_unsupported_shapes_error();
    test_inner_subquery_or_where_masked();
    test_inner_subquery_reductions_and_refusals();
    test_flat_single_table_plan_text();
    test_dp_range_tree_index_path();
    test_dp_range_tree_partial_predicate_index_path();
    test_dp_range_tree_window_clipped_to_aux_row_count();
    test_hilbert_index_path();
    test_hilbert_uncovered_large_window_rejected();
    test_special_index_index_path();
    test_multi_aux_min_window_selection();
    test_second_join_on_a_repeated_key_rejected();
    test_group_key_outside_the_select_list();
    test_general_relation_index_path();
    test_single_table_group_wide_key_demoted();
    test_bucketed_join_lowering();
    test_lex_bucketed_join_lowering();
    test_lex_bucketed_join_trailing_filter();
    test_hilbert_bucketed_join_reaches_planner();
    test_bucketed_join_or_residual_mask();
    test_grouped_in_reads_sorted_aux();
    test_multiway_join_roots_at_bucketable_edge();
    test_flat_bucketed_join_lowering();
    test_flat_leading_bin_restriction();
    test_flat_filter_column_is_no_bucket_side();
    test_flat_multiway_reroot_parity();
    test_degree_compact_gate_is_price_comparison();

    if (g_failures > 0)
    {
        std::cerr << "[lowering_test] " << g_failures << " FAILURES\n";
        return 1;
    }
    std::cout << "[lowering_test] PASS\n";
    return 0;
}
