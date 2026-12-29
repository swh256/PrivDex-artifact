// privdex_ir_test
//
// Logical IR tests. Runs without MPI. Covers:
//   - IR construction from bound COUNT(*) query
//   - IR construction from bound COUNT(*) WHERE <col> = <int>
//   - IR construction from bound COUNT(*) WHERE <col> < <int>
//   - IR construction from bound SUM(<col>) query
//   - IR construction from bound SUM(<col>) WHERE <pred>
//   - IR construction from column projection
//   - IR output column schema correctness
//   - Rejection when catalog table is missing
//   - an OR / NOT WHERE (outer, or inner of a scalar subquery) is built
//     as one SecFilterTree carrying the full WHERE; a flat AND stays a chain;
//     an inner subquery whose IR cannot be built fails the outer build
//
// Exits 0 on success. On any failed assertion prints the case label
// and returns 1.

#include <cstdlib>
#include <iostream>
#include <string>

#include "privdex/catalog/catalog.h"
#include "privdex/planner/secure_ir.h"
#include "privdex/frontend/bound_query.h"
#include "privdex/frontend/sql_frontend.h"

using privdex::AggregateKind;
using privdex::BoundQuery;
using privdex::Catalog;
using privdex::ColumnMeta;
using privdex::CompareOp;
using privdex::IrColumn;
using privdex::SecAggregate;
using privdex::SecFilter;
using privdex::SecFilterTree;
using privdex::SecIrNode;
using privdex::SecIrNodePtr;
using privdex::SecPredKind;
using privdex::SecProject;
using privdex::SecScan;
using privdex::ShareDomain;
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

    // customers table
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
        cat.register_table(std::move(te));
    }

    // orders table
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
        // o_status is dictionary-encoded: "OPEN" -> surrogate 1, "CLOSED" -> 2.
        // The planner must resolve string-equality literals through this map.
        auto& status = te.columns[3];
        status.encoding_kind = privdex::ColumnEncodingKind::kDictFirstSeen;
        status.dictionary.entries = {"OPEN", "CLOSED"};
        cat.register_table(std::move(te));
    }
}

/// Helper: bind SQL via the frontend.
BoundQuery bind(const std::string& sql)
{
    return SqlFrontend::instance().bind(sql);
}

// -------------------------------------------------------------------
// Test: COUNT(*)
// -------------------------------------------------------------------

void test_count_star()
{
    auto bq = bind("SELECT COUNT(*) FROM customers;");
    REQUIRE(bq.valid, "count_star.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "count_star.ir_built");
    REQUIRE(err.empty(), "count_star.no_error");

    // Root should be Aggregate
    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "count_star.root_is_agg");
    REQUIRE(agg->kind == AggregateKind::kCountStar, "count_star.agg_kind");
    REQUIRE(agg->column.empty(), "count_star.agg_col_empty");
    REQUIRE(agg->result_alias == "cnt", "count_star.alias");

    // Child should be Scan
    REQUIRE(agg->child != nullptr, "count_star.has_child");
    auto* scan = std::get_if<SecScan>(agg->child.get());
    REQUIRE(scan != nullptr, "count_star.child_is_scan");
    REQUIRE(scan->table == "customers", "count_star.scan_table");
    REQUIRE(scan->row_count == 4, "count_star.scan_rows");
    REQUIRE(scan->columns.size() == 3, "count_star.scan_cols");

    // Output columns
    auto out = privdex::ir_output_columns(*ir);
    REQUIRE(out.size() == 1, "count_star.out_count");
    REQUIRE(out[0].name == "cnt", "count_star.out_name");
    REQUIRE(out[0].domain == ShareDomain::kArith, "count_star.out_domain");
}

// -------------------------------------------------------------------
// Test: COUNT(*) WHERE <col> = <int>
// -------------------------------------------------------------------

void test_count_star_where_equal()
{
    auto bq = bind("SELECT COUNT(*) FROM customers WHERE c_nation_id = 10;");
    REQUIRE(bq.valid, "count_eq.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "count_eq.ir_built");

    // Root: Aggregate
    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "count_eq.root_is_agg");
    REQUIRE(agg->kind == AggregateKind::kCountStar, "count_eq.agg_kind");

    // Child: Filter
    REQUIRE(agg->child != nullptr, "count_eq.has_filter");
    auto* filt = std::get_if<SecFilter>(agg->child.get());
    REQUIRE(filt != nullptr, "count_eq.child_is_filter");
    REQUIRE(filt->column == "c_nation_id", "count_eq.filt_col");
    REQUIRE(filt->op == CompareOp::kEqual, "count_eq.filt_op");
    REQUIRE(filt->literal == 10, "count_eq.filt_lit");

    // Grandchild: Scan
    REQUIRE(filt->child != nullptr, "count_eq.has_scan");
    auto* scan = std::get_if<SecScan>(filt->child.get());
    REQUIRE(scan != nullptr, "count_eq.gc_is_scan");
    REQUIRE(scan->table == "customers", "count_eq.scan_table");
}

// -------------------------------------------------------------------
// Test: string-equality predicate resolves to its dictionary surrogate
// -------------------------------------------------------------------

void test_string_predicate_resolved()
{
    // o_status = 'OPEN' must lower to an integer equality on surrogate 1.
    // String literals are carried in where_expression (not the flat int-only
    // predicate list), so this also exercises that path.
    auto bq = bind("SELECT o_id FROM orders WHERE o_status = 'OPEN';");
    REQUIRE(bq.valid, "str_pred.bind");
    REQUIRE(bq.predicates.empty(), "str_pred.flat_list_empty");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "str_pred.ir_built");
    REQUIRE(err.empty(), "str_pred.no_error");

    // Root: Project -> Filter -> Scan.
    auto* proj = std::get_if<SecProject>(ir.get());
    REQUIRE(proj != nullptr, "str_pred.root_is_project");
    auto* filt = std::get_if<SecFilter>(proj->child.get());
    REQUIRE(filt != nullptr, "str_pred.child_is_filter");
    REQUIRE(filt->column == "o_status", "str_pred.filt_col");
    REQUIRE(filt->op == CompareOp::kEqual, "str_pred.filt_op");
    REQUIRE(filt->literal == 1, "str_pred.resolved_surrogate");

    auto* scan = std::get_if<SecScan>(filt->child.get());
    REQUIRE(scan != nullptr, "str_pred.gc_is_scan");
    REQUIRE(scan->table == "orders", "str_pred.scan_table");
}

// -------------------------------------------------------------------
// Test: COUNT(*) WHERE <col> < <int>
// -------------------------------------------------------------------

void test_count_star_where_less()
{
    auto bq = bind("SELECT COUNT(*) FROM customers WHERE c_balance < 500;");
    REQUIRE(bq.valid, "count_lt.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "count_lt.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "count_lt.root_is_agg");

    auto* filt = std::get_if<SecFilter>(agg->child.get());
    REQUIRE(filt != nullptr, "count_lt.child_is_filter");
    REQUIRE(filt->column == "c_balance", "count_lt.filt_col");
    REQUIRE(filt->op == CompareOp::kLess, "count_lt.filt_op");
    REQUIRE(filt->literal == 500, "count_lt.filt_lit");
}

// -------------------------------------------------------------------
// Test: SUM(<col>)
// -------------------------------------------------------------------

void test_sum()
{
    auto bq = bind("SELECT SUM(o_amount) FROM orders;");
    REQUIRE(bq.valid, "sum.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "sum.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "sum.root_is_agg");
    REQUIRE(agg->kind == AggregateKind::kSum, "sum.agg_kind");
    REQUIRE(agg->column == "o_amount", "sum.agg_col");
    REQUIRE(agg->result_alias == "total", "sum.alias");

    auto* scan = std::get_if<SecScan>(agg->child.get());
    REQUIRE(scan != nullptr, "sum.child_is_scan");
}

// -------------------------------------------------------------------
// Test: SUM(<col>) WHERE <pred>
// -------------------------------------------------------------------

void test_sum_with_filter()
{
    auto bq = bind("SELECT SUM(o_amount) FROM orders WHERE o_customer_id = 1;");
    REQUIRE(bq.valid, "sum_filt.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "sum_filt.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "sum_filt.root_is_agg");
    REQUIRE(agg->kind == AggregateKind::kSum, "sum_filt.agg_kind");

    auto* filt = std::get_if<SecFilter>(agg->child.get());
    REQUIRE(filt != nullptr, "sum_filt.child_is_filter");
    REQUIRE(filt->column == "o_customer_id", "sum_filt.filt_col");
    REQUIRE(filt->op == CompareOp::kEqual, "sum_filt.filt_op");
    REQUIRE(filt->literal == 1, "sum_filt.filt_lit");

    auto* scan = std::get_if<SecScan>(filt->child.get());
    REQUIRE(scan != nullptr, "sum_filt.gc_is_scan");
}

// -------------------------------------------------------------------
// Test: COUNT(<col>)
// -------------------------------------------------------------------

void test_count_column()
{
    auto bq = bind("SELECT COUNT(o_amount) FROM orders;");
    REQUIRE(bq.valid, "count_col.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "count_col.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "count_col.root_is_agg");
    REQUIRE(agg->kind == AggregateKind::kCount, "count_col.agg_kind");
    REQUIRE(agg->column == "o_amount", "count_col.agg_col");
    REQUIRE(agg->result_alias == "cnt", "count_col.alias");
}

// -------------------------------------------------------------------
// Test: Column projection
// -------------------------------------------------------------------

void test_projection()
{
    auto bq = bind("SELECT c_id, c_nation_id FROM customers;");
    REQUIRE(bq.valid, "proj.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "proj.ir_built");

    auto* proj = std::get_if<SecProject>(ir.get());
    REQUIRE(proj != nullptr, "proj.root_is_project");
    REQUIRE(proj->columns.size() == 2, "proj.col_count");
    REQUIRE(proj->columns[0] == "c_id", "proj.col0");
    REQUIRE(proj->columns[1] == "c_nation_id", "proj.col1");

    auto* scan = std::get_if<SecScan>(proj->child.get());
    REQUIRE(scan != nullptr, "proj.child_is_scan");

    // Output columns from Project should match projected set.
    auto out = privdex::ir_output_columns(*ir);
    REQUIRE(out.size() == 2, "proj.out_count");
    REQUIRE(out[0].name == "c_id", "proj.out0_name");
    REQUIRE(out[0].logical_type == "int32", "proj.out0_type");
    REQUIRE(out[1].name == "c_nation_id", "proj.out1_name");
}

// -------------------------------------------------------------------
// Test: Scan output columns
// -------------------------------------------------------------------

void test_scan_output_columns()
{
    auto bq = bind("SELECT COUNT(*) FROM customers;");
    REQUIRE(bq.valid, "scan_cols.bind");

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "scan_cols.ir_built");

    // Navigate to the Scan node.
    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "scan_cols.root_agg");
    auto* scan = std::get_if<SecScan>(agg->child.get());
    REQUIRE(scan != nullptr, "scan_cols.scan");

    auto cols = privdex::ir_output_columns(*agg->child);
    REQUIRE(cols.size() == 3, "scan_cols.count");
    REQUIRE(cols[0].name == "c_id", "scan_cols.col0");
    REQUIRE(cols[0].domain == ShareDomain::kBool, "scan_cols.col0_domain");
    REQUIRE(cols[0].bit_width == 32, "scan_cols.col0_bw");
    REQUIRE(cols[2].name == "c_balance", "scan_cols.col2");
    REQUIRE(cols[2].bit_width == 64, "scan_cols.col2_bw");
}

// -------------------------------------------------------------------
// Test: Missing catalog table rejects IR build
// -------------------------------------------------------------------

void test_missing_catalog_table()
{
    // Build a BoundQuery by hand for a table not in the Catalog.
    BoundQuery bq;
    bq.valid = true;
    bq.table = "nonexistent_table";
    privdex::BoundProjection proj;
    proj.aggregate = AggregateKind::kCountStar;
    bq.projections.push_back(std::move(proj));

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir == nullptr, "missing_table.null_ir");
    REQUIRE(!err.empty(), "missing_table.has_error");
    REQUIRE(err.find("nonexistent_table") != std::string::npos,
            "missing_table.mentions_table");
}

// -------------------------------------------------------------------
// Test: Invalid BoundQuery rejects IR build
// -------------------------------------------------------------------

void test_invalid_bound_query()
{
    BoundQuery bq;
    bq.valid = false;
    bq.error = "test error";

    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir == nullptr, "invalid_bq.null_ir");
    REQUIRE(!err.empty(), "invalid_bq.has_error");
}

// -------------------------------------------------------------------
// Basic single-table shapes
// -------------------------------------------------------------------

void test_basic_count_star()
{
    auto bq = bind("select count(*) from customers;");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "basic_count.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "basic_count.is_agg");
    REQUIRE(agg->kind == AggregateKind::kCountStar, "basic_count.kind");

    auto* scan = std::get_if<SecScan>(agg->child.get());
    REQUIRE(scan != nullptr, "basic_count.child_scan");
}

void test_basic_count_eq()
{
    auto bq = bind("select count(*) from customers where c_nation_id = 10;");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "basic_eq.ir_built");

    auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "basic_eq.is_agg");
    auto* filt = std::get_if<SecFilter>(agg->child.get());
    REQUIRE(filt != nullptr, "basic_eq.is_filter");
    REQUIRE(filt->column == "c_nation_id", "basic_eq.col");
    REQUIRE(filt->op == CompareOp::kEqual, "basic_eq.op");
    REQUIRE(filt->literal == 10, "basic_eq.lit");
}

// -------------------------------------------------------------------
// WHERE contract: an OR / NOT WHERE on the single-table builder becomes
// ONE SecFilterTree carrying the FULL WHERE.
// -------------------------------------------------------------------

/// Child of a single-table root (aggregate or projection) as a SecFilterTree.
const SecFilterTree* root_filter_tree(const SecIrNode& root)
{
    if (const auto* agg = std::get_if<SecAggregate>(&root))
    {
        return std::get_if<SecFilterTree>(agg->child.get());
    }
    if (const auto* proj = std::get_if<SecProject>(&root))
    {
        return std::get_if<SecFilterTree>(proj->child.get());
    }
    return nullptr;
}

void test_or_where_builds_full_filter_tree()
{
    // OR AND range: both conjuncts must be in the tree, not only the OR.
    auto bq = bind("SELECT COUNT(*) FROM customers "
                   "WHERE (c_nation_id = 3 OR c_nation_id = 9) AND c_balance < 100;");
    REQUIRE(bq.valid, "or_tree.bind");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "or_tree.ir_built: " + err);
    if (!ir) return;
    const SecFilterTree* ft = root_filter_tree(*ir);
    REQUIRE(ft != nullptr, "or_tree.agg_over_filter_tree");
    if (!ft) return;
    REQUIRE(std::get_if<SecScan>(ft->child.get()) != nullptr, "or_tree.tree_over_scan");
    REQUIRE(ft->predicate && ft->predicate->kind == SecPredKind::kAnd, "or_tree.top_and");
    if (!ft->predicate || ft->predicate->children.size() != 2) return;
    const auto& lhs = *ft->predicate->children[0];
    const auto& rhs = *ft->predicate->children[1];
    REQUIRE(lhs.kind == SecPredKind::kOr && lhs.children.size() == 2, "or_tree.or_unit");
    REQUIRE(rhs.kind == SecPredKind::kAtom && rhs.column == "c_balance"
                && rhs.op == CompareOp::kLess && rhs.literal == 100,
            "or_tree.range_conjunct_kept");
}

void test_not_where_builds_filter_tree()
{
    auto bq = bind("SELECT SUM(c_balance) FROM customers "
                   "WHERE NOT (c_nation_id < 5 AND c_balance > 2);");
    REQUIRE(bq.valid, "not_tree.bind");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "not_tree.ir_built: " + err);
    if (!ir) return;
    const SecFilterTree* ft = root_filter_tree(*ir);
    REQUIRE(ft != nullptr, "not_tree.agg_over_filter_tree");
    if (!ft) return;
    REQUIRE(ft->predicate && ft->predicate->kind == SecPredKind::kNot, "not_tree.top_not");
    REQUIRE(ft->predicate && ft->predicate->children.size() == 1
                && ft->predicate->children[0]->kind == SecPredKind::kAnd,
            "not_tree.inner_and");
}

void test_or_where_projection_keeps_tree()
{
    // The IR keeps the WHERE for a projection too; lowering refuses the shape
    // (lowering_test).
    auto bq = bind("SELECT c_id FROM customers WHERE c_nation_id = 3 OR c_nation_id = 9;");
    REQUIRE(bq.valid, "or_proj.bind");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "or_proj.ir_built: " + err);
    if (!ir) return;
    REQUIRE(std::get_if<SecProject>(ir.get()) != nullptr, "or_proj.is_project");
    const SecFilterTree* ft = root_filter_tree(*ir);
    REQUIRE(ft != nullptr && ft->predicate && ft->predicate->kind == SecPredKind::kOr,
            "or_proj.project_over_or_tree");
}

void test_inner_subquery_or_where_kept()
{
    // The inner query of an uncorrelated scalar subquery is built by the same
    // single-table builder (via the catalog dispatcher); its OR WHERE must
    // survive inside the subquery subplan.
    auto bq = bind("SELECT COUNT(*) FROM customers WHERE c_balance > "
                   "(SELECT SUM(c_balance) FROM customers "
                   "WHERE c_nation_id = 3 OR c_nation_id = 9);");
    REQUIRE(bq.valid, "inner_or.bind: " + bq.error);
    std::string err;
    auto ir = privdex::build_ir(bq, &Catalog::instance(), err);
    REQUIRE(ir != nullptr, "inner_or.ir_built: " + err);
    if (!ir) return;
    const SecFilterTree* outer = root_filter_tree(*ir);
    REQUIRE(outer != nullptr && outer->predicate
                && outer->predicate->kind == SecPredKind::kAtom
                && outer->predicate->subquery,
            "inner_or.outer_subquery_atom");
    if (!outer || !outer->predicate || !outer->predicate->subquery) return;
    const SecFilterTree* inner = root_filter_tree(*outer->predicate->subquery);
    REQUIRE(inner != nullptr, "inner_or.inner_agg_over_filter_tree");
    REQUIRE(inner && inner->predicate && inner->predicate->kind == SecPredKind::kOr,
            "inner_or.inner_or_kept");
}

void test_flat_where_still_filter_chain()
{
    // Control: a flat AND keeps the SecFilter chain (no tree).
    auto bq = bind("SELECT COUNT(*) FROM customers "
                   "WHERE c_nation_id = 3 AND c_balance < 100;");
    std::string err;
    auto ir = privdex::build_ir(bq, err);
    REQUIRE(ir != nullptr, "flat_chain.ir_built: " + err);
    if (!ir) return;
    const auto* agg = std::get_if<SecAggregate>(ir.get());
    REQUIRE(agg != nullptr, "flat_chain.is_agg");
    if (!agg) return;
    const auto* f1 = std::get_if<SecFilter>(agg->child.get());
    REQUIRE(f1 != nullptr, "flat_chain.filter1");
    if (!f1) return;
    const auto* f2 = std::get_if<SecFilter>(f1->child.get());
    REQUIRE(f2 != nullptr, "flat_chain.filter2");
    REQUIRE(f2 && std::get_if<SecScan>(f2->child.get()) != nullptr, "flat_chain.scan");
}

void test_failing_inner_subquery_is_an_error()
{
    // An inner query whose IR cannot be built (two join edges between the
    // same two tables: not a join tree) must fail the IR build by name,
    // whatever the outer shape.
    const std::string failing_inner =
        "(SELECT COUNT(*) FROM orders, customers "
        "WHERE o_customer_id = c_id AND o_id = c_nation_id)";
    {
        // The inner alone is not buildable (precondition of this test).
        auto inner = bind(failing_inner.substr(1, failing_inner.size() - 2) + ";");
        REQUIRE(inner.valid, "failing_inner.inner_binds: " + inner.error);
        std::string err;
        auto ir = privdex::build_ir(inner, &Catalog::instance(), err);
        REQUIRE(ir == nullptr && err.find("join trees only") != std::string::npos,
                "failing_inner.inner_not_buildable: " + err);
    }
    const std::vector<std::pair<std::string, std::string>> outers = {
        {"single", "SELECT COUNT(*) FROM customers WHERE c_balance > " + failing_inner + ";"},
        {"single_sum", "SELECT SUM(c_balance) FROM customers WHERE c_balance < "
                           + failing_inner + ";"},
        {"single_or_and", "SELECT COUNT(*) FROM customers "
                          "WHERE (c_nation_id = 3 OR c_nation_id = 9) AND c_balance > "
                              + failing_inner + ";"},
        {"join", "SELECT COUNT(*) FROM orders, customers WHERE o_customer_id = c_id "
                 "AND o_amount > " + failing_inner + ";"},
    };
    for (const auto& [name, sql] : outers)
    {
        const std::string label = "failing_inner[" + name + "]";
        auto bq = bind(sql);
        REQUIRE(bq.valid, label + ".bind: " + bq.error);
        if (!bq.valid) continue;
        std::string err;
        auto ir = privdex::build_ir(bq, &Catalog::instance(), err);
        REQUIRE(ir == nullptr, label + ".no_ir");
        REQUIRE(err.find("failed to lower scalar-subquery WHERE predicate") != std::string::npos,
                label + ".explicit_error: " + err);
    }
}

} // anonymous namespace

int main()
{
    register_fixture_tables();

    // Positive cases
    test_count_star();
    test_count_star_where_equal();
    test_string_predicate_resolved();
    test_count_star_where_less();
    test_sum();
    test_sum_with_filter();
    test_count_column();
    test_projection();
    test_scan_output_columns();

    // Error cases
    test_missing_catalog_table();
    test_invalid_bound_query();

    // Basic single-table shapes
    test_basic_count_star();
    test_basic_count_eq();

    // OR / NOT WHERE kept as a full SecFilterTree
    test_or_where_builds_full_filter_tree();
    test_not_where_builds_filter_tree();
    test_or_where_projection_keeps_tree();
    test_inner_subquery_or_where_kept();
    test_flat_where_still_filter_chain();
    test_failing_inner_subquery_is_an_error();

    if (g_failures > 0)
    {
        std::cerr << "[ir_test] " << g_failures << " FAILURE(S)\n";
        return 1;
    }
    std::cout << "[ir_test] PASS\n";
    return 0;
}
