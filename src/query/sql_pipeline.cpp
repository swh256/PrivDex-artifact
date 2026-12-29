#include "privdex/query/sql_pipeline.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <utility>
#include <vector>

#include "privdex/frontend/sql_frontend.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/planner_config.h"
#include "privdex/planner/secure_ir.h"

namespace privdex
{

namespace
{

QueryResult make_error_result(std::string code, std::string message)
{
    QueryResult r;
    r.ok = false;
    r.error_code = std::move(code);
    r.error = std::move(message);
    return r;
}

std::string bind_error_code(BindErrorKind kind)
{
    switch (kind)
    {
    case BindErrorKind::kParseError:
        return "PARSE_ERROR";
    case BindErrorKind::kUnknownTable:
        return "UNKNOWN_TABLE";
    case BindErrorKind::kUnknownColumn:
        return "UNKNOWN_COLUMN";
    case BindErrorKind::kTypeMismatch:
        return "TYPE_MISMATCH";
    case BindErrorKind::kUnsupportedSql:
        return "UNSUPPORTED_QUERY";
    case BindErrorKind::kNone:
        return "EXEC_ERROR";
    }
    return "EXEC_ERROR";
}

/// Find a ColumnMeta by table and column name in the catalog.
const ColumnMeta* find_catalog_column(const Catalog& catalog,
                                      const std::string& table,
                                      const std::string& column)
{
    const auto* te = catalog.find_table(table);
    if (!te) return nullptr;
    for (const auto& c : te->columns)
    {
        if (c.name == column) return &c;
    }
    return nullptr;
}

/// The table of a binding name of the query.
std::string physical_table(const std::vector<BoundTableRef>& tables, const std::string& alias)
{
    for (const auto& t : tables)
    {
        if (t.alias == alias) return t.table;
    }
    return alias;
}

/// Decode encoded string surrogates in the result using catalog dictionaries.
/// Called on the gateway after execution, before the result is returned to
/// the caller.
void decode_typed_results(QueryResult& result,
                          const LoweredPlan& plan,
                          const Catalog& catalog,
                          const std::vector<BoundTableRef>& tables)
{
    // Decode projected result columns (aggregates have empty source_table).
    for (size_t ri = 0; ri < plan.results.size(); ++ri)
    {
        const auto& res = plan.results[ri];
        if (res.source_table.empty()) continue;

        // The plan names a column by its table's alias, the catalog by the table.
        const auto* meta = find_catalog_column(
            catalog, physical_table(tables, res.source_table), res.source_column);
        if (!meta || !meta->is_encoded_string()) continue;

        if (ri >= result.columns.size()) break;
        result.columns[ri].type = "string";
        for (auto& row : result.rows)
        {
            if (ri >= row.size()) continue;
            auto* iv = std::get_if<int64_t>(&row[ri]);
            if (!iv) continue;
            auto decoded = meta->dictionary.decode(*iv);
            row[ri] = decoded ? std::move(*decoded)
                              : ("<id:" + std::to_string(*iv) + ">");
        }
    }
}

/// Resolve ORDER BY keys to column indices and sort the plaintext result rows.
/// Called on the gateway after decode, on the final plaintext relation.
void sort_result(QueryResult& result,
                 const std::vector<BoundOrderKey>& order_by)
{
    if (order_by.empty() || result.rows.empty()) return;

    // Resolve each ORDER BY key to a column index in the result.
    struct SortKey
    {
        size_t col_idx;
        bool descending;
    };
    std::vector<SortKey> keys;
    keys.reserve(order_by.size());

    for (const auto& ok : order_by)
    {
        bool found = false;
        for (size_t i = 0; i < result.columns.size(); ++i)
        {
            if (result.columns[i].name == ok.column)
            {
                keys.push_back({i, ok.direction == OrderDirection::kDescending});
                found = true;
                break;
            }
        }
        if (!found)
        {
            // The binder has checked that every ORDER BY key names an output column.
            return;
        }
    }

    std::stable_sort(result.rows.begin(), result.rows.end(),
                     [&keys](const std::vector<ResultCell>& a,
                             const std::vector<ResultCell>& b)
                     {
                         for (const auto& k : keys)
                         {
                             const auto& ca = a[k.col_idx];
                             const auto& cb = b[k.col_idx];

                             // Compare by type: int64 < string in the variant
                             // index, but in practice all values in a column
                             // share the same type.
                             bool less = false;
                             bool greater = false;

                             auto* ia = std::get_if<int64_t>(&ca);
                             auto* ib = std::get_if<int64_t>(&cb);
                             if (ia && ib)
                             {
                                 less = *ia < *ib;
                                 greater = *ia > *ib;
                             }
                             else
                             {
                                 auto* sa = std::get_if<std::string>(&ca);
                                 auto* sb = std::get_if<std::string>(&cb);
                                 if (sa && sb)
                                 {
                                     less = *sa < *sb;
                                     greater = *sa > *sb;
                                 }
                             }

                             if (k.descending)
                             {
                                 if (greater) return true;
                                 if (less) return false;
                             }
                             else
                             {
                                 if (less) return true;
                                 if (greater) return false;
                             }
                         }
                         return false;
                     });
}

} // anonymous namespace

void register_snapshot_tables_with_frontend(const SnapshotManifest& manifest)
{
    for (const auto& t : manifest.tables)
    {
        std::vector<std::pair<std::string, std::string>> cols;
        cols.reserve(t.columns.size());
        for (const auto& c : t.columns)
        {
            cols.emplace_back(c.name, c.logical_type);
        }
        SqlFrontend::instance().register_table(t.name, cols, t.role);
    }
}

QueryResult run_sql_query(const std::string& sql,
                          const Catalog* catalog,
                          LoweredPlanRunner run_plan,
                          const PlannerConfig& config)
{
    auto bound = SqlFrontend::instance().bind(sql);
    if (!bound.valid)
    {
        return make_error_result(bind_error_code(bound.error_kind), bound.error);
    }

    // A join compares the codes of two string columns, which are only comparable
    // when both columns have the same dictionary.
    for (const auto& edge : bound.join_edges)
    {
        if (!catalog || edge.left.logical_type != "string") continue;
        const auto* l = find_catalog_column(
            *catalog, physical_table(bound.tables, edge.left.table), edge.left.column);
        const auto* r = find_catalog_column(
            *catalog, physical_table(bound.tables, edge.right.table), edge.right.column);
        if (l && r && l != r && l->dictionary.entries != r->dictionary.entries)
        {
            return make_error_result(
                "UNSUPPORTED_QUERY",
                "the string columns " + edge.left.column + " and " + edge.right.column
                    + " have different dictionaries and cannot be joined");
        }
    }

    const auto route_hint = parse_execution_route_hint(sql);
    const auto route = resolve_execution_route(route_hint, config);

    std::string ir_error;
    // Multi-table queries always build the general SecJoin tree, which both the
    // base and ORQ routes consume.
    auto ir = build_ir(bound, catalog, ir_error);
    if (!ir)
    {
        return make_error_result("UNSUPPORTED_QUERY", ir_error);
    }

    std::string lower_error;
    auto plan = lower_ir(*ir, catalog, route, lower_error);
    if (!lower_error.empty())
    {
        return make_error_result("UNSUPPORTED_QUERY", lower_error);
    }

    // Which auxiliary the query uses, or why one was rejected.
    for (const auto& rw : plan.auxiliary_rewrites)
    {
        std::cerr << "[planner] auxiliary " << rw.kind << " on "
                  << rw.dim_table << "." << rw.dim_column
                  << (rw.applied ? " APPLIED: " : " rejected: ")
                  << rw.reason << "\n";
    }

    // The per-step geometry of the plan -- above all IndexGather's `windows=`
    // (how many disjoint index windows a probe decomposed into) and `rows=`
    // (how many rows they cover in total) -- is only rendered by
    // lowered_plan_dump. It is verbose and per-query, hence opt-in through
    // PRIVDEX_DUMP_PLAN. The experiment harness compares its hash with the plan
    // that privdex_plan_dump predicted.
    static const bool dump_plan = std::getenv("PRIVDEX_DUMP_PLAN") != nullptr;
    if (dump_plan)
    {
        std::cerr << "[planner] lowered plan:\n" << lowered_plan_dump(plan);
    }

    auto result = run_plan(plan);
    if (result.ok && catalog)
    {
        decode_typed_results(result, plan, *catalog, bound.tables);
    }
    if (result.ok)
    {
        sort_result(result, bound.order_by);
        if (bound.limit >= 0
            && result.rows.size() > static_cast<size_t>(bound.limit))
        {
            result.rows.resize(static_cast<size_t>(bound.limit));
        }
    }
    return result;
}

} // namespace privdex
